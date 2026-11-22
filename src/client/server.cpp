// Streaming server (DESIGN 1.7): see server.hpp for the thread/connection model and
// streamer.hpp for history, live passes and recovery.
#include "server.hpp"

#include "core.hpp"
#include "discovery.hpp"
#include "fsutil.hpp"
#include "net.hpp"
#include "platform.hpp"
#include "save.hpp"
#include "server_hook.hpp"
#include "streamer.hpp"

#include <svkt/protocol.hpp>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace svkt::detail {

namespace fs = std::filesystem;

namespace {

std::mutex g_hooks_mu;
ServerTestHooks g_hooks;

constexpr size_t kLowWater = 512u * 1024u;  // generate more output when less than this is pending
constexpr size_t kHighWater = 4u << 20;     // ... up to about this much per pump
// Consumer -> producer messages are buffered up to this size (covers every known request; the largest is a
// SaveRequest with a 65535-byte tag). Larger ones (up to the 16 MiB framing limit) are skipped without being
// buffered, like unknown message types (PROTOCOL 3.2).
constexpr size_t kMaxInbound = 128u * 1024u;
// Output a connection may queue beyond what the socket accepted. Streaming data is produced only below
// kLowWater (backpressure); periodic messages (ClockSync, OpenZone sets, TrackDef/TrackEnd) and control replies
// (Pong, Response) are only queued while the backlog is below this bound, so a consumer that keeps sending but
// stops reading (stalled UI, or a hostile peer flooding Pings) cannot grow producer memory without limit.
constexpr size_t kMaxBacklog = 8u << 20;
constexpr uint64_t kAcceptBackoffNs = 100000000ull;  // accept() out of descriptors: retry after 100 ms
constexpr uint64_t kAcceptRetryNs = 10000000ull;     // other accept() failures: 10 ms
constexpr size_t kMaxReadPerIteration = 1u << 20;
constexpr int kSendBuffer = 4 << 20;
constexpr size_t kMaxLingering = 16;
constexpr uint64_t kLingerNs = 2000000000ull;
// ClockSync cadence on a connection (PROTOCOL 2.2 asks for >= 1/s). Consumers map ticks newer than the latest
// sample by extrapolating the last segment, so the mapping jumps by (slope change x interval) when the next sample
// arrives. CLOCK_MONOTONIC is slewed by NTP (<= 500 ppm; WSL2 was measured slewing ~0.1 %/s against the TSC), which
// made 1 s intervals jump by up to ~1.3 ms and reorder causally related events across processes. At 10 Hz the
// jumps stay in the 10 us range; the cost is 32 bytes per sample.
constexpr uint64_t kClockSyncIntervalNs = 100000000ull;

constexpr uint64_t ms_to_ns(uint64_t v) { return v * 1000000ull; }
uint64_t mono() { return clk::monotonic_ns(); }

std::vector<uint8_t> error_reply(proto::ErrorCode code, std::string_view msg) {
    std::vector<uint8_t> out;
    proto::write_stream_header(out, proto::Role::Producer);
    proto::Writer w(out);
    size_t tok = w.begin_message(proto::Msg::Error);
    w.u32(static_cast<uint32_t>(code));
    w.str(msg, proto::kMaxTextBytes);
    w.end_message(tok);
    return out;
}

struct Conn {
    net::Socket s;
    net::Addr4 peer;
    uint64_t id = 0;
    bool streaming = false;  // handshake completed, Streamer active
    uint64_t t_last_rx = 0;
    uint64_t t_last_progress = 0;
    size_t sent = 0;  // bytes of the Streamer's out() already sent
    size_t skip = 0;  // bytes of an oversized inbound message still to be discarded
    std::vector<uint8_t> in;
};

struct Lingering {
    net::Socket s;
    std::vector<uint8_t> out;
    size_t sent = 0;
    uint64_t deadline = 0;
    bool shut = false;
};

struct SaveJob {
    uint64_t conn_id = 0;
    uint32_t request_id = 0;
    uint8_t format = 0;
    std::string tag;
};
struct SaveDone {
    uint64_t conn_id = 0;
    uint32_t request_id = 0;
    proto::ResponseStatus status = proto::ResponseStatus::Failed;
    std::string message;
};

class Server {
public:
    bool start(Global& g);
    void stop();
    // stop() timed out and a thread of this instance is still busy (a long save or snapshot).
    bool exiting() const { return !running_.load() && (thread_running_.load() || saver_running_.load()); }
    // Safe to delete: stopped, and both threads joined or past their last access to this object (the running
    // flags are their final stores). A thread that was never joined nor detached would std::terminate().
    bool releasable() const {
        return !running_.load(std::memory_order_acquire) && !thread_running_.load(std::memory_order_acquire) &&
               !saver_running_.load(std::memory_order_acquire) && !thread_.joinable() && !saver_.joinable();
    }
    Server* retired_next = nullptr;  // list of replaced instances (see g_server_retired); g_server_mu
    ServerStatus status() const {
        ServerStatus s;
        s.running = running_.load(std::memory_order_acquire);
        s.client_connected = connected_.load(std::memory_order_relaxed);
        s.port = port_pub_.load(std::memory_order_relaxed);
        s.events_streamed = streamed_.load(std::memory_order_relaxed);
        s.events_dropped_stream = lost_.load(std::memory_order_relaxed);
        return s;
    }
    ServerDetails details() {
        std::lock_guard<std::mutex> lk(details_mu_);
        ServerDetails d = details_;
        d.running = running_.load();
        d.port = port_pub_.load();
        return d;
    }

private:
    void run();
    void iterate(std::vector<uint8_t>& rbuf);
    void on_exception() noexcept;
    void drop_conn() noexcept;
    bool room_for_reply();
    void reply(uint32_t request_id, proto::ResponseStatus status, std::string_view msg);
    void save_main();
    SaveDone execute_save(const SaveJob& job);

    void accept_all(uint64_t now);
    void service_conn(uint64_t now, std::vector<uint8_t>& rbuf);
    void handshake(uint64_t now);
    void parse_messages(uint64_t now);
    void handle_message(uint8_t type, proto::Reader& r, uint64_t now);
    void handle_save(uint32_t request_id, uint8_t format, std::string_view tag, uint64_t now);
    void flush_conn(uint64_t now);
    void close_conn();
    void reject_conn(proto::ErrorCode code, std::string_view msg);
    void linger(net::Socket&& s, std::vector<uint8_t> out, uint64_t now);
    void service_lingering(uint64_t now, std::vector<uint8_t>& rbuf);
    void deliver_save_results();
    void publish();
    void goodbye_and_close();

    Global* g_ = nullptr;
    std::unique_ptr<Streamer> streamer_;
    net::Socket listen_;
    uint16_t port_ = 0;
    uint64_t caps_ = 0;
    std::optional<Conn> conn_;
    std::deque<Lingering> lingering_;
    uint64_t next_conn_id_ = 1;
    uint64_t accept_pause_until_ = 0;
    size_t out_peak_ = 0;
    Discovery disc_;
    ServerTestHooks hooks_;

    // periodic schedule of the current connection
    uint64_t next_pass_ = 0, next_clock_ = 0, next_open_ = 0, next_tracks_ = 0;
    uint64_t interval_ns_ = 2000000;

    std::thread thread_, saver_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> thread_running_{false}, saver_running_{false};

    // save worker
    std::mutex save_mu_;
    std::condition_variable save_cv_;
    std::optional<SaveJob> job_;
    std::vector<SaveDone> done_;
    bool save_busy_ = false;
    bool save_stop_ = false;
    uint64_t last_save_start_ = 0;  // server thread only

    // status (read by stats() from any thread)
    std::atomic<bool> running_{false}, connected_{false};
    std::atomic<uint16_t> port_pub_{0};
    std::atomic<uint64_t> streamed_{0}, lost_{0};
    std::mutex details_mu_;
    ServerDetails details_;
};

// ---------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------
bool Server::start(Global& g) {
    if (running_.load()) return true;
    if (thread_running_.load() || saver_running_.load()) return false;  // a previous instance is still exiting
    g_ = &g;
    hooks_ = server_test_hooks();
    std::string err;
    uint16_t port = 0;
    net::Socket l;
    if (!net::listen_tcp(g.cfg.bind_address, g.cfg.port, g.cfg.port_range, l, &port, &err)) {
        std::fprintf(stderr, "svkt: streaming server not started: %s\n", err.c_str());
        return false;
    }
    if (thread_.joinable()) thread_.join();
    if (saver_.joinable()) saver_.join();
    listen_ = std::move(l);
    port_ = port;
    if (!streamer_) streamer_ = std::make_unique<Streamer>(g);
    caps_ = proto::caps::OpenZones | proto::caps::PingPong | proto::caps::SetStreamLevel;
    if (g.cfg.allow_remote_save || g.cfg.allow_remote_save_from_network) caps_ |= proto::caps::SaveRequest;
    interval_ns_ = ms_to_ns(std::clamp<uint32_t>(g.cfg.stream_interval_ms, 1u, 100u));
    if (g.cfg.enable_discovery) {
        AnnounceInfo a;
        a.tcp_port = port_;
        a.pid = os::process_id();
        a.instance_id = g.instance_id;
        a.busy = false;
        a.process_name = g.process_name;
        a.host_name = g.host_name;
        a.clock_domain = g.clock_domain;
        try {
            // The registry file always; multicast only on request, and then only where the server listens
            // (PROTOCOL 7.1): a loopback bind stays off the network.
            disc_.start(a, g.cfg.discovery_multicast, announce_interface_for_bind(g.cfg.bind_address));
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lk(details_mu_);
        details_.registry_path = disc_.running() ? disc_.registry_path() : std::string();
    }
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(save_mu_);
        save_stop_ = false;
        save_busy_ = false;
        job_.reset();
        done_.clear();
    }
    try {
        thread_running_.store(true);
        thread_ = std::thread(&Server::run, this);
        saver_running_.store(true);
        saver_ = std::thread(&Server::save_main, this);
    } catch (...) {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        thread_running_.store(false);
        saver_running_.store(false);
        disc_.stop();
        listen_.close();
        return false;
    }
    port_pub_.store(port_);
    running_.store(true, std::memory_order_release);
    return true;
}

// True if thread `t` no longer exists although it may not have finished its work. Windows: when the library lives
// in a DLL, the CRT runs its atexit handlers in DLL_PROCESS_DETACH, after ExitProcess has terminated every other
// thread (their handles are signalled by then): waiting for them to clear their running flags is pointless, and a
// lock they held stays locked forever. (POSIX: atexit handlers run while the other threads still exist.)
bool thread_gone(std::thread& t) {
#if defined(_WIN32)
    return t.joinable() && WaitForSingleObject(static_cast<HANDLE>(t.native_handle()), 0) == WAIT_OBJECT_0;
#else
    (void)t;
    return false;
#endif
}

// Bounded join: shutdown()/atexit must never hang on a stuck thread.
void bounded_join(std::thread& t, std::atomic<bool>& running, uint64_t timeout_ns) {
    if (!t.joinable()) return;
    const uint64_t deadline = mono() + timeout_ns;
    bool gone = false;
    while (running.load(std::memory_order_acquire) && mono() < deadline) {
        gone = thread_gone(t);
        if (gone) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (gone || !running.load(std::memory_order_acquire)) t.join();
    else t.detach();  // the Server object is never destroyed, so the thread stays safe
}

void Server::stop() {
    if (!running_.load()) return;
    stop_.store(true);
    if (!thread_gone(saver_)) {  // (a terminated saver may have held save_mu_)
        {
            std::lock_guard<std::mutex> lk(save_mu_);
            save_stop_ = true;
        }
        save_cv_.notify_all();
    }
    const bool exiting = g_process_exiting.load(std::memory_order_acquire);
    bounded_join(thread_, thread_running_, exiting ? 1000000000ull : 3000000000ull);
    bounded_join(saver_, saver_running_, exiting ? 200000000ull : 3000000000ull);
    running_.store(false, std::memory_order_release);
    connected_.store(false);
    port_pub_.store(0);
}

// ---------------------------------------------------------------------------------------
// Server thread
// ---------------------------------------------------------------------------------------
void Server::run() {
    os::set_current_thread_name("svkt-server");
    std::vector<uint8_t> rbuf;
    // An exception on this thread (std::bad_alloc while snapshotting a large pool, ...) must never reach
    // std::terminate: it costs the current connection only.
    while (!stop_.load(std::memory_order_acquire)) {
        try {
            iterate(rbuf);
        } catch (...) {
            on_exception();
        }
    }
    try {
        goodbye_and_close();
    } catch (...) {
        drop_conn();
    }
    lingering_.clear();
    try {
        disc_.stop();
    } catch (...) {
    }
    listen_.close();
    try {
        publish();
    } catch (...) {
    }
    connected_.store(false);
    thread_running_.store(false, std::memory_order_release);
}

void Server::iterate(std::vector<uint8_t>& rbuf) {
    if (rbuf.empty()) rbuf.resize(64u * 1024u);
    net::PollItem items[32];
    size_t n = 0;
    const uint64_t t_poll = mono();
    // While accept() is out of descriptors the pending connection keeps the listener readable: leave it out of
    // the poll set (otherwise this thread would spin) until the back-off ends.
    const bool listening = t_poll >= accept_pause_until_;
    if (listening) {
        items[n].fd = listen_.get();
        items[n].want_read = true;
        ++n;
    }
    bool pump_now = false;
    if (conn_) {
        items[n].fd = conn_->s.get();
        items[n].want_read = true;
        items[n].want_write = conn_->streaming && streamer_->out().size() > conn_->sent;
        // history: keep generating as soon as the socket drains
        pump_now = conn_->streaming && streamer_->in_history() && streamer_->out().size() - conn_->sent < kLowWater;
        ++n;
    }
    for (auto& l : lingering_) {
        if (n >= 32) break;
        items[n].fd = l.s.get();
        items[n].want_read = true;
        items[n].want_write = l.sent < l.out.size();
        ++n;
    }
    // stream interval while a consumer is connected; otherwise only accept/discovery work
    int timeout_ms = pump_now ? 0 : (conn_ ? static_cast<int>(interval_ns_ / 1000000ull) : 50);
    if (!listening) {
        const int pause_ms = static_cast<int>((accept_pause_until_ - t_poll) / 1000000ull) + 1;
        timeout_ms = std::min(timeout_ms, pause_ms);
    }
    if (net::poll_items(items, n, timeout_ms) < 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));

    hooks_ = server_test_hooks();  // after the wait: changes apply to everything handled below
    const uint64_t now = mono();
    accept_all(now);
    if (conn_) service_conn(now, rbuf);
    service_lingering(now, rbuf);
    deliver_save_results();
    if (disc_.running() && !stop_.load(std::memory_order_relaxed)) {
        disc_.set_busy(conn_.has_value() && conn_->streaming);
        disc_.tick(now);
    }
    publish();
    std::lock_guard<std::mutex> lk(details_mu_);
    ++details_.loop_iterations;
}

void Server::on_exception() noexcept {
    try {
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.exceptions;
    } catch (...) {
    }
    drop_conn();
    lingering_.clear();
    // A persistent failure (memory exhausted) must not turn this thread into a busy loop.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void Server::drop_conn() noexcept {
    if (!conn_) return;
    try {
        close_conn();
    } catch (...) {
        conn_.reset();  // closes the socket
        connected_.store(false, std::memory_order_relaxed);
    }
}

void Server::publish() {
    const StreamCounters& c = streamer_->counters();
    streamed_.store(c.records_sent, std::memory_order_relaxed);
    lost_.store(c.records_lost, std::memory_order_relaxed);
    connected_.store(conn_.has_value() && conn_->streaming, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(details_mu_);
    details_.records_sent = c.records_sent;
    details_.records_lost = c.records_lost;
    details_.records_recovered = c.records_recovered;
    details_.recovery_scans = c.recovery_scans;
    details_.out_buffer_peak = out_peak_;
}

void Server::goodbye_and_close() {
    if (!conn_) return;
    if (conn_->streaming) {
        // Best effort: Goodbye after what is pending, bounded wait (shutdown must not hang).
        streamer_->goodbye();
        const uint64_t deadline = mono() + (g_process_exiting.load() ? ms_to_ns(100) : ms_to_ns(500));
        while (conn_ && conn_->sent < streamer_->out().size() && mono() < deadline) {
            net::PollItem it;
            it.fd = conn_->s.get();
            it.want_write = true;
            net::poll_items(&it, 1, 10);
            const long r = net::send_some(conn_->s.get(), streamer_->out().data() + conn_->sent,
                                          streamer_->out().size() - conn_->sent);
            if (r < 0) break;
            conn_->sent += static_cast<size_t>(r);
        }
        if (conn_) net::shutdown_send(conn_->s.get());
    }
    close_conn();
}

void Server::accept_all(uint64_t now) {
    if (now < accept_pause_until_) return;
    for (int i = 0; i < 16; ++i) {
        net::Socket s;
        net::Addr4 peer;
        const net::AcceptResult ar = net::accept_conn(listen_, s, &peer);
        if (ar == net::AcceptResult::None) return;
        if (ar != net::AcceptResult::Accepted) {
            {
                std::lock_guard<std::mutex> lk(details_mu_);
                ++details_.accept_errors;
            }
            // EMFILE & co. leave the connection pending: back off instead of retrying in a tight loop.
            accept_pause_until_ = now + (ar == net::AcceptResult::Exhausted ? kAcceptBackoffNs : kAcceptRetryNs);
            return;
        }
        net::tune_stream(s.get(), kSendBuffer);
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            ++details_.connections_accepted;
        }
        if (conn_) {
            if (now - conn_->t_last_rx <= ms_to_ns(hooks_.replace_silence_ms)) {
                // PROTOCOL 3: one consumer at a time
                {
                    std::lock_guard<std::mutex> lk(details_mu_);
                    ++details_.connections_rejected_busy;
                }
                linger(std::move(s), error_reply(proto::ErrorCode::Busy, "another consumer is connected"), now);
                continue;
            }
            // the current consumer has been silent too long: the new connection replaces it
            {
                std::lock_guard<std::mutex> lk(details_mu_);
                ++details_.connections_replaced;
            }
            close_conn();
        }
        conn_.emplace();
        conn_->s = std::move(s);
        conn_->peer = peer;
        conn_->id = next_conn_id_++;
        conn_->t_last_rx = now;
        conn_->t_last_progress = now;
    }
}

void Server::close_conn() {
    if (!conn_) return;
    if (conn_->streaming) streamer_->stop();
    conn_.reset();
    connected_.store(false, std::memory_order_relaxed);
}

void Server::reject_conn(proto::ErrorCode code, std::string_view msg) {
    if (!conn_) return;
    std::vector<uint8_t> out;
    if (conn_->streaming) {
        // Our stream header went out already: the unsent rest of the stream (complete messages,
        // possibly the tail of a partially sent one), then the Error.
        const std::vector<uint8_t>& pending = streamer_->out();
        out.assign(pending.begin() + static_cast<ptrdiff_t>(conn_->sent), pending.end());
        proto::Writer w(out);
        size_t tok = w.begin_message(proto::Msg::Error);
        w.u32(static_cast<uint32_t>(code));
        w.str(msg, proto::kMaxTextBytes);
        w.end_message(tok);
    } else {
        out = error_reply(code, msg);  // stream header + Error
    }
    net::Socket s = std::move(conn_->s);
    const uint64_t now = mono();
    close_conn();
    linger(std::move(s), std::move(out), now);
}

void Server::linger(net::Socket&& s, std::vector<uint8_t> out, uint64_t now) {
    if (lingering_.size() >= kMaxLingering) lingering_.pop_front();  // closes the oldest
    Lingering l;
    l.s = std::move(s);
    l.out = std::move(out);
    l.deadline = now + kLingerNs;
    lingering_.push_back(std::move(l));
}

void Server::service_lingering(uint64_t now, std::vector<uint8_t>& rbuf) {
    for (auto it = lingering_.begin(); it != lingering_.end();) {
        Lingering& l = *it;
        bool done = now >= l.deadline;
        while (!done && l.sent < l.out.size()) {
            const long r = net::send_some(l.s.get(), l.out.data() + l.sent, l.out.size() - l.sent);
            if (r < 0) done = true;
            if (r <= 0) break;
            l.sent += static_cast<size_t>(r);
        }
        if (!done && l.sent == l.out.size() && !l.shut) {
            net::shutdown_send(l.s.get());  // FIN after the reply; wait for the peer to close
            l.shut = true;
        }
        if (!done) {
            // discard whatever the peer sends; its close (or the deadline) ends the linger
            for (int i = 0; i < 8; ++i) {
                const long r = net::recv_some(l.s.get(), rbuf.data(), rbuf.size());
                if (r < 0) done = true;
                if (r <= 0) break;
            }
        }
        if (done) it = lingering_.erase(it);
        else ++it;
    }
}

void Server::service_conn(uint64_t now, std::vector<uint8_t>& rbuf) {
    // ---- receive ----
    size_t read_total = 0;
    while (read_total < kMaxReadPerIteration) {
        const long r = net::recv_some(conn_->s.get(), rbuf.data(), rbuf.size());
        if (r == 0) break;
        if (r < 0) {
            close_conn();  // peer closed or connection error
            return;
        }
        conn_->in.insert(conn_->in.end(), rbuf.data(), rbuf.data() + r);
        conn_->t_last_rx = now;
        read_total += static_cast<size_t>(r);
    }
    if (!conn_->streaming && conn_->in.size() >= proto::kStreamHeaderSize) handshake(now);
    if (!conn_) return;
    if (conn_->streaming) parse_messages(now);
    if (!conn_) return;

    // ---- liveness ----
    if (now - conn_->t_last_rx > ms_to_ns(hooks_.heartbeat_timeout_ms)) {
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            ++details_.heartbeat_timeouts;
        }
        close_conn();
        return;
    }
    if (!conn_->streaming) return;

    // ---- produce ----
    Streamer& st = *streamer_;
    std::vector<uint8_t>& out = st.out();
    // Periodic messages wait (their timers stay due) while the consumer is not reading.
    const bool room = out.size() - conn_->sent < kMaxBacklog;
    if (room && now >= next_clock_) {
        st.clock_sync();
        next_clock_ = now + kClockSyncIntervalNs;
    }
    if (room && !st.in_history()) {
        if (now >= next_open_) {
            st.open_zones();  // before the pass: zones that closed meanwhile follow as Zone records
            st.system_info_if_changed();
            next_open_ = now + 100000000ull;
        }
        if (now >= next_tracks_) {
            st.track_maintenance();
            next_tracks_ = now + 1000000000ull;
        }
    }
    if (out.size() - conn_->sent < kLowWater && (st.in_history() || now >= next_pass_)) {
        if (conn_->sent > 0) {
            out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(conn_->sent));
            conn_->sent = 0;
        }
        const bool was_history = st.in_history();
        st.pump(kHighWater);
        if (!was_history) next_pass_ = now + interval_ns_;
    }
    out_peak_ = std::max(out_peak_, out.size());
    flush_conn(now);
}

void Server::flush_conn(uint64_t now) {
    std::vector<uint8_t>& out = streamer_->out();
    while (conn_->sent < out.size()) {
        const long r = net::send_some(conn_->s.get(), out.data() + conn_->sent, out.size() - conn_->sent);
        if (r == 0) break;
        if (r < 0) {
            close_conn();
            return;
        }
        conn_->sent += static_cast<size_t>(r);
        conn_->t_last_progress = now;
    }
    if (conn_->sent == out.size()) {
        out.clear();
        conn_->sent = 0;
        conn_->t_last_progress = now;
    } else if (conn_->sent >= kLowWater && conn_->sent >= out.size() - conn_->sent) {
        // Drop the sent prefix here too (not only before a pump): a peer that reads slowly but keeps the backlog
        // full with requests would otherwise grow the buffer by everything it ever read. Moves at most as many
        // bytes as were sent since the last erase.
        out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(conn_->sent));
        conn_->sent = 0;
    } else if (now - conn_->t_last_progress > ms_to_ns(hooks_.send_deadline_ms) &&
               now - conn_->t_last_rx > ms_to_ns(hooks_.send_deadline_ms)) {
        // No bytes accepted for the deadline AND nothing heard from the consumer either: the peer is gone without
        // RST. (A consumer that still pings but stopped reading - backpressure from a full queue, a stalled UI - is
        // kept: the streamer stops producing meanwhile, chunks lap and the loss is reported as Dropped. The
        // heartbeat timeout covers a consumer that stops both.) Sends are non-blocking, so nothing ever waits.
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            ++details_.send_timeouts;
        }
        close_conn();
    }
}

void Server::handshake(uint64_t now) {
    const uint8_t* h = conn_->in.data();
    if (std::memcmp(h, proto::kStreamMagic, 4) != 0) {
        close_conn();  // not an SVKT consumer
        return;
    }
    uint16_t version, role;
    std::memcpy(&version, h + 4, 2);
    std::memcpy(&role, h + 6, 2);
    conn_->in.erase(conn_->in.begin(), conn_->in.begin() + static_cast<ptrdiff_t>(proto::kStreamHeaderSize));
    if (version != proto::kVersion) {
        reject_conn(proto::ErrorCode::VersionMismatch, "unsupported protocol version");
        return;
    }
    if (role != static_cast<uint16_t>(proto::Role::Consumer)) {
        reject_conn(proto::ErrorCode::Protocol, "expected the consumer role");
        return;
    }
    conn_->streaming = true;
    out_peak_ = 0;
    streamer_->start(caps_);  // snapshot + Hello, clock log, HistoryBegin, TierCoverage
    if (hooks_.throw_in_handshake) throw std::bad_alloc();
    std::vector<uint8_t> hdr;
    proto::write_stream_header(hdr, proto::Role::Producer);
    std::vector<uint8_t>& out = streamer_->out();
    out.insert(out.begin(), hdr.begin(), hdr.end());
    conn_->sent = 0;
    conn_->t_last_progress = now;
    next_pass_ = 0;
    next_clock_ = now + kClockSyncIntervalNs;
    next_open_ = 0;
    next_tracks_ = now + 1000000000ull;
    connected_.store(true, std::memory_order_relaxed);
}

void Server::parse_messages(uint64_t now) {
    std::vector<uint8_t>& in = conn_->in;
    size_t off = 0;
    for (;;) {
        if (conn_->skip) {
            const size_t n = std::min(conn_->skip, in.size() - off);
            off += n;
            conn_->skip -= n;
            if (conn_->skip) break;  // the rest arrives later
            continue;
        }
        if (in.size() - off < 4) break;
        uint32_t size;
        std::memcpy(&size, in.data() + off, 4);
        if (size == 0 || size > proto::kMaxMessageSize) {
            // framing violated: the stream cannot be resynchronised
            reject_conn(proto::ErrorCode::Protocol, "invalid message size");
            return;
        }
        if (size > kMaxInbound) {
            // Larger than any request this producer knows (a newer message type, or unknown trailing fields):
            // skipped without being buffered (PROTOCOL 3.2).
            off += 4;
            conn_->skip = size;
            continue;
        }
        if (in.size() - off - 4 < size) break;
        const uint8_t type = in[off + 4];
        proto::Reader r(in.data() + off + 5, size - 1);
        off += 4 + size;
        handle_message(type, r, now);
        if (!conn_) return;
    }
    in.erase(in.begin(), in.begin() + static_cast<ptrdiff_t>(off));
}

bool Server::room_for_reply() {
    if (streamer_->out().size() - conn_->sent < kMaxBacklog) return true;
    std::lock_guard<std::mutex> lk(details_mu_);
    ++details_.control_replies_dropped;
    return false;
}

void Server::reply(uint32_t request_id, proto::ResponseStatus status, std::string_view msg) {
    if (room_for_reply()) streamer_->response(request_id, static_cast<uint8_t>(status), msg);
}

void Server::handle_message(uint8_t type, proto::Reader& r, uint64_t now) {
    switch (static_cast<proto::Msg>(type)) {
        case proto::Msg::Ping: {
            const uint64_t token = r.u64();
            const uint64_t cns = r.u64();
            // A peer that floods Pings without reading gets no more Pongs once the backlog is full.
            if (r.ok() && room_for_reply()) streamer_->pong(token, cns);
            break;
        }
        case proto::Msg::SaveRequest: {
            const uint32_t id = r.u32();
            const uint8_t fmt = r.u8();
            const std::string_view tag = r.str();
            if (r.ok()) handle_save(id, fmt, tag, now);
            break;
        }
        case proto::Msg::SetStreamLevel: {
            const uint8_t level = r.u8();
            if (r.ok()) streamer_->set_min_level(level);
            break;
        }
        case proto::Msg::Bye: close_conn(); break;
        default: break;  // unknown types are skipped (PROTOCOL 3.2)
    }
}

void Server::handle_save(uint32_t request_id, uint8_t format, std::string_view tag, uint64_t now) {
    auto refuse = [&](const char* msg) {
        reply(request_id, proto::ResponseStatus::Refused, msg);
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.saves_refused;
    };
    const Config& cfg = g_->cfg;
    const bool loopback = !hooks_.force_remote_peer && net::is_loopback(conn_->peer.ip);
    if (loopback && !cfg.allow_remote_save) return refuse("remote save requests are disabled");
    if (!loopback && !cfg.allow_remote_save_from_network)
        return refuse("save requests from non-loopback peers are not allowed");
    if (format > static_cast<uint8_t>(proto::SaveFormat::ChromeJson)) return refuse("unknown save format");
    {
        std::lock_guard<std::mutex> lk(save_mu_);
        if (save_busy_) return refuse("another save is in progress");
        if (last_save_start_ != 0 && now - last_save_start_ < ms_to_ns(hooks_.save_min_interval_ms)) {
            char msg[96];
            std::snprintf(msg, sizeof msg, "rate limited: at most one save every %u ms", hooks_.save_min_interval_ms);
            reply(request_id, proto::ResponseStatus::Refused, msg);
            std::lock_guard<std::mutex> lk2(details_mu_);
            ++details_.saves_refused;
            return;
        }
        save_busy_ = true;
        last_save_start_ = now;
        SaveJob j;
        j.conn_id = conn_->id;
        j.request_id = request_id;
        j.format = format;
        j.tag = std::string(tag);
        job_ = std::move(j);
    }
    save_cv_.notify_one();
}

void Server::deliver_save_results() {
    std::vector<SaveDone> done;
    {
        std::lock_guard<std::mutex> lk(save_mu_);
        if (done_.empty()) return;
        done.swap(done_);
    }
    for (const SaveDone& d : done) {
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            if (d.status == proto::ResponseStatus::Ok) ++details_.saves_ok;
            else if (d.status == proto::ResponseStatus::Refused) ++details_.saves_refused;
            else ++details_.saves_failed;
        }
        // The response belongs to the connection that asked (a new consumer has new request ids).
        if (conn_ && conn_->streaming && conn_->id == d.conn_id) reply(d.request_id, d.status, d.message);
    }
}

// ---------------------------------------------------------------------------------------
// Save worker
// ---------------------------------------------------------------------------------------
void Server::save_main() {
    os::set_current_thread_name("svkt-save");
    for (;;) {
        SaveJob job;
        {
            std::unique_lock<std::mutex> lk(save_mu_);
            save_cv_.wait(lk, [&] { return job_.has_value() || save_stop_; });
            if (save_stop_) break;
            job = std::move(*job_);
            job_.reset();
        }
        SaveDone d;
        try {
            d = execute_save(job);
        } catch (...) {
            d.status = proto::ResponseStatus::Failed;
            d.message = "save failed (exception)";
        }
        d.conn_id = job.conn_id;
        d.request_id = job.request_id;
        std::lock_guard<std::mutex> lk(save_mu_);
        try {
            done_.push_back(std::move(d));
        } catch (...) {
            // out of memory: this result is lost (no Response), the worker carries on
        }
        save_busy_ = false;
    }
    saver_running_.store(false, std::memory_order_release);
}

SaveDone Server::execute_save(const SaveJob& job) {
    SaveDone d;
    if (const uint32_t delay = server_test_hooks().save_delay_ms)
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    const Config& cfg = g_->cfg;
    const bool default_dir = cfg.save_directory.empty();
    const std::string dir_s = default_dir ? default_save_directory() : cfg.save_directory;
    const fs::path dir = fsu::from_utf8(dir_s);
    std::error_code ec;
    std::string dir_err;
    if (!prepare_save_directory(dir_s, default_dir, &dir_err)) {
        d.status = proto::ResponseStatus::Failed;
        d.message = dir_err;
        return d;
    }
    const SaveDirUsage use = save_directory_usage(dir_s);
    if (use.files >= cfg.save_max_files || use.bytes >= cfg.save_max_bytes) {
        char msg[160];
        std::snprintf(msg, sizeof msg,
                      "save quota exceeded (%u files, %" PRIu64 " bytes; limits %u files, %" PRIu64 " bytes)",
                      use.files, use.bytes, cfg.save_max_files, cfg.save_max_bytes);
        d.status = proto::ResponseStatus::Refused;
        d.message = msg;
        return d;
    }
    const std::string name =
        make_save_file_name(g_->process_name, os::process_id(), clk::realtime_ns(), job.tag, job.format);
    fs::path path = dir / fsu::from_utf8(name);
    fs::path abs = fs::absolute(path, ec);
    if (!ec) path = abs;
    const std::string p = fsu::to_utf8(path);
    bool created = false;
    const bool ok = job.format == static_cast<uint8_t>(proto::SaveFormat::ChromeJson)
                        ? save_chrome_json(p.c_str(), true, &created)
                        : save_native(p.c_str(), true, &created);
    if (!ok) {
        if (created) fs::remove(path, ec);  // never leave a partial file behind
        d.status = proto::ResponseStatus::Failed;
        d.message = created ? "writing " + p + " failed" : "cannot create " + p + " (exists or not writable)";
        return d;
    }
    d.status = proto::ResponseStatus::Ok;
    d.message = p;
    return d;
}

// The current instance; never destroyed while the library is loaded (its threads may outlive a timed-out stop;
// server_release() frees it at the unload of a Windows DLL). Read without a lock by
// server_status() / server_details(): those run on application threads (svkt::stats()) and also in a fork()ed
// child, which must never block on a mutex some parent thread held at the moment of fork().
std::atomic<Server*> g_server{nullptr};
// Serialises server_start() / server_stop() (init(), shutdown(), the atexit handler) and nothing else. A child
// may inherit it locked (fork() during one of those), but never takes it: init() fails in a fork()ed child and
// the core clears server_started there, so neither function runs in it (both also check g_server_forked).
std::mutex g_server_mu;
// Set in a fork()ed child: it has no server thread, the parent's Server object (copied with fork) describes the
// parent's server and its mutexes may have been held by threads that do not exist in the child.
std::atomic<bool> g_server_forked{false};
// Instances replaced by server_start() after a timed-out stop(). They are never freed (their detached threads
// may still use them, and server_status() may still read one it loaded just before the swap), but stay
// reachable from here: one bounded object per timed-out stop, not an untracked leak. Guarded by g_server_mu.
Server* g_server_retired = nullptr;

#if !defined(_WIN32)
void server_atfork_child() noexcept { g_server_forked.store(true, std::memory_order_relaxed); }
#endif

}  // namespace

// ---------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------
void server_set_test_hooks(const ServerTestHooks& h) {
    std::lock_guard<std::mutex> lk(g_hooks_mu);
    g_hooks = h;
}

ServerTestHooks server_test_hooks() {
    std::lock_guard<std::mutex> lk(g_hooks_mu);
    return g_hooks;
}

std::string sanitize_save_tag(std::string_view tag) {
    std::string out;
    for (char ch : tag) {
        if (out.size() >= 48) break;
        const bool ok =
            (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        out.push_back(ok ? ch : '_');
    }
    return out;
}

std::string sanitize_process_name(std::string_view name) {
    std::string out;
    for (char ch : name) {
        if (out.size() >= 64) break;
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' ||
                        ch == '-' || ch == '.';
        out.push_back(ok ? ch : '_');
    }
    // no leading dots (hidden files, "." / "..")
    for (char& ch : out) {
        if (ch != '.') break;
        ch = '_';
    }
    if (out.empty()) out = "process";
    return out;
}

std::string make_save_file_name(std::string_view process, uint32_t pid, uint64_t realtime_ns, std::string_view tag,
                                uint8_t format) {
    const std::time_t t = static_cast<std::time_t>(realtime_ns / 1000000000ull);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char ts[32];
    std::snprintf(ts, sizeof ts, "%04d%02d%02d-%02d%02d%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    std::string name = sanitize_process_name(process);
    char mid[48];
    std::snprintf(mid, sizeof mid, "_%u_", pid);
    name += mid;
    name += ts;
    const std::string t2 = sanitize_save_tag(tag);
    if (!t2.empty()) {
        name += '_';
        name += t2;
    }
    name += format == static_cast<uint8_t>(proto::SaveFormat::ChromeJson) ? ".json" : ".svkt";
    return name;
}

std::string default_save_directory() {
    std::error_code ec;
    fs::path p = fs::temp_directory_path(ec);
#if defined(_WIN32)
    if (ec) p = fs::path("C:\\Windows\\Temp");
    return fsu::to_utf8(p / "svkt");  // %TEMP% is per-user
#else
    if (ec) p = fs::path("/tmp");
    // /tmp is shared: a fixed name could be pre-created (or symlinked) by another local user, who could then read
    // or tamper with the saved traces or fill the quota. One private directory per user instead.
    return fsu::to_utf8(p / ("svkt-" + std::to_string(static_cast<unsigned long>(::geteuid()))));
#endif
}

bool prepare_save_directory(const std::string& dir_s, bool private_dir, std::string* err) {
    const fs::path dir = fsu::from_utf8(dir_s);
    std::error_code ec;
#if !defined(_WIN32)
    if (private_dir) {
        if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
            fs::create_directories(dir.parent_path(), ec);  // e.g. TMPDIR does not exist yet
            if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
                if (err) *err = "cannot create save directory " + dir_s;
                return false;
            }
        }
        struct stat st;
        if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            if (err) *err = "save directory " + dir_s + " is not a directory (or is a symbolic link)";
            return false;
        }
        if (st.st_uid != ::geteuid()) {
            if (err) *err = "save directory " + dir_s + " is owned by another user";
            return false;
        }
        if ((st.st_mode & 077) != 0 && ::chmod(dir.c_str(), 0700) != 0) {
            if (err) *err = "cannot make save directory " + dir_s + " private";
            return false;
        }
        return true;
    }
#else
    (void)private_dir;
#endif
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) {
        if (err) *err = "cannot create save directory " + dir_s;
        return false;
    }
    return true;
}

SaveDirUsage save_directory_usage(const std::string& dir) {
    SaveDirUsage u;
    std::error_code ec;
    fs::directory_iterator it(fsu::from_utf8(dir), ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (!it->is_regular_file(ec2)) continue;
        const fs::path ext = it->path().extension();
        if (ext != ".svkt" && ext != ".json") continue;
        const uint64_t sz = it->file_size(ec2);
        ++u.files;
        if (!ec2) u.bytes += sz;
    }
    return u;
}

ServerDetails server_details() {
    if (g_server_forked.load(std::memory_order_relaxed)) return ServerDetails{};  // details_mu_ may be held
    Server* s = g_server.load(std::memory_order_acquire);
    return s ? s->details() : ServerDetails{};
}

// ---------------------------------------------------------------------------------------
// server_hook.hpp
// ---------------------------------------------------------------------------------------
bool server_start(Global& g) {
    std::lock_guard<std::mutex> lk(g_server_mu);
    if (g_server_forked.load(std::memory_order_relaxed)) return false;
#if !defined(_WIN32)
    static bool atfork_registered = false;
    if (!atfork_registered) {
        // Child handler only (an atomic store): no lock ordering against the core's handlers.
        atfork_registered = pthread_atfork(nullptr, nullptr, &server_atfork_child) == 0;
    }
#endif
    try {
        // A previous instance whose stop() timed out (a long save or snapshot still running) cannot be restarted
        // until its threads finish: run a fresh instance instead. The old one is kept (never freed, see
        // g_server_retired); its detached threads still use it, and it exits on its own.
        Server* s = g_server.load(std::memory_order_relaxed);
        if (!s || s->exiting()) {
            Server* old = s;
            s = new Server;
            if (old) {
                old->retired_next = g_server_retired;
                g_server_retired = old;
            }
            g_server.store(s, std::memory_order_release);
        }
        return s->start(g);
    } catch (...) {
        return false;
    }
}

void server_stop() noexcept {
    std::lock_guard<std::mutex> lk(g_server_mu);
    if (g_server_forked.load(std::memory_order_relaxed)) return;  // the server threads do not exist here
    if (Server* s = g_server.load(std::memory_order_relaxed)) s->stop();
}

bool server_release() noexcept {
    std::lock_guard<std::mutex> lk(g_server_mu);
    if (g_server_forked.load(std::memory_order_relaxed)) return false;
    Server* s = g_server.load(std::memory_order_relaxed);
    if (s && !s->releasable()) return false;
    for (Server* r = g_server_retired; r; r = r->retired_next)
        if (!r->releasable()) return false;
    g_server.store(nullptr, std::memory_order_release);
    delete s;
    while (Server* r = g_server_retired) {
        g_server_retired = r->retired_next;
        delete r;
    }
    return true;
}

ServerStatus server_status() noexcept {
    // Lock-free: called by svkt::stats() from any thread, including in a fork()ed child (no server there).
    if (g_server_forked.load(std::memory_order_relaxed)) return ServerStatus{};
    Server* s = g_server.load(std::memory_order_acquire);
    return s ? s->status() : ServerStatus{};
}

}  // namespace svkt::detail
