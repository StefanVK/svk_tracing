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

#include <svkt/auth.hpp>
#include <svkt/protocol.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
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
constexpr uint32_t kMaxConsumers = 64;  // Config::max_consumers is clamped to 1 .. this
constexpr size_t kNoSlot = ~size_t(0);
// ClockSync cadence on a connection (PROTOCOL 2.2 asks for >= 1/s). Consumers map ticks newer than the latest
// sample by extrapolating the last segment, so the mapping jumps by (slope change x interval) when the next sample
// arrives. CLOCK_MONOTONIC is slewed by NTP (<= 500 ppm; WSL2 was measured slewing ~0.1 %/s against the TSC), which
// made 1 s intervals jump by up to ~1.3 ms and reorder causally related events across processes. At 10 Hz the
// jumps stay in the 10 us range; the cost is 32 bytes per sample.
constexpr uint64_t kClockSyncIntervalNs = 100000000ull;
// Authentication (PROTOCOL 3.3, design 2.5 / 2.6 / 5.8)
constexpr size_t kMaxPending = 8;                // connections that have not authenticated yet
constexpr size_t kPendingInputCap = 16u * 1024;  // input buffered before the verdict; more closes the connection
constexpr size_t kAuthKeysFileMax = 64u * 1024;  // allowed_keys_file larger than this gives no keys
constexpr uint32_t kAuthPerSourceNetwork = 2;    // pending connections per source address on a non-loopback bind
constexpr const char* kAuthFailedText = "authentication failed";
constexpr const char* kBusyText = "the producer already serves its maximum number of consumers";

constexpr uint64_t ms_to_ns(uint64_t v) { return v * 1000000ull; }
uint64_t mono() { return clk::monotonic_ns(); }

void append_error(std::vector<uint8_t>& out, proto::ErrorCode code, std::string_view msg) {
    proto::Writer w(out);
    size_t tok = w.begin_message(proto::Msg::Error);
    w.u32(static_cast<uint32_t>(code));
    w.str(msg, proto::kMaxTextBytes);
    w.end_message(tok);
}

std::vector<uint8_t> error_reply(proto::ErrorCode code, std::string_view msg) {
    std::vector<uint8_t> out;
    proto::write_stream_header(out, proto::Role::Producer);
    append_error(out, code, msg);
    return out;
}

enum class HeaderCheck { Ok, BadMagic, BadVersion, BadRole };
// The consumer's 8-byte stream header (PROTOCOL 3.1).
HeaderCheck check_header(const uint8_t* h) {
    if (std::memcmp(h, proto::kStreamMagic, 4) != 0) return HeaderCheck::BadMagic;
    uint16_t version, role;
    std::memcpy(&version, h + 4, 2);
    std::memcpy(&role, h + 6, 2);
    if (version != proto::kVersion) return HeaderCheck::BadVersion;
    if (role != static_cast<uint16_t>(proto::Role::Consumer)) return HeaderCheck::BadRole;
    return HeaderCheck::Ok;
}

// The validated authentication configuration, built once from the first server start's Config (only digests of
// the fixed credentials). Process-global and never freed while a server thread may run (server_release() frees it
// at the unload of a Windows DLL): a server instance whose stop() timed out may still use it.
struct AuthSetup {
    bool password = false, token = false, key = false;  // methods offered
    bool password_fixed = false, token_fixed = false;
    auth::Digest64 user_digest{}, password_digest{}, token_digest{};
    std::function<bool(std::string_view, std::string_view)> password_check;
    std::function<bool(std::string_view)> token_check;
    std::vector<auth::Key32> keys;  // from Config::auth::allowed_keys
    std::string keys_file;          // allowed_keys_file, read at each key attempt
    bool offers(uint8_t method) const {
        switch (static_cast<proto::AuthMethod>(method)) {
            case proto::AuthMethod::Password: return password;
            case proto::AuthMethod::Token: return token;
            case proto::AuthMethod::Ed25519: return key;
        }
        return false;
    }
    // "password, token, key" (the offered ones, ascending method id)
    std::string methods_text() const {
        std::string s;
        auto add = [&](bool on, const char* n) {
            if (!on) return;
            if (!s.empty()) s += ", ";
            s += n;
        };
        add(password, "password");
        add(token, "token");
        add(key, "key");
        return s;
    }
};

// A check for the auth worker. Owns copies of the credentials; every copy is wiped when the job is destroyed (also
// a moved-from one: auth::wipe covers the whole buffer of a string, its small-string buffer included) and when
// another job is assigned over it (std::deque::erase in the middle of the queue move-assigns the neighbours over
// the erased job, and a std::string move assignment may free the target's buffer without wiping it: MSVC, libc++).
struct AuthJob {
    uint64_t conn_id = 0;
    uint64_t deadline = 0;  // mono(): the worker skips the job after this
    uint8_t method = 0;
    std::string user, secret;  // password: user + password; token: secret
    auth::Key32 key{};
    std::array<uint8_t, proto::kAuthSignedMessageSize> msg{};
    auth::Sig64 sig{};

    AuthJob() = default;
    AuthJob(AuthJob&&) noexcept = default;
    AuthJob& operator=(AuthJob&& o) noexcept {
        if (this == &o) return *this;
        auth::wipe(user);
        auth::wipe(secret);
        conn_id = o.conn_id;
        deadline = o.deadline;
        method = o.method;
        user = std::move(o.user);
        secret = std::move(o.secret);
        key = o.key;
        msg = o.msg;
        sig = o.sig;
        return *this;
    }
    AuthJob(const AuthJob&) = delete;
    AuthJob& operator=(const AuthJob&) = delete;
    ~AuthJob() {
        auth::wipe(user);
        auth::wipe(secret);
    }
};
enum class Verdict : uint8_t { Ok, Refused, NotMember, Exception, Expired };
struct AuthDone {
    uint64_t conn_id = 0;
    uint8_t method = 0;
    Verdict verdict = Verdict::Refused;
};

// Throttle bucket of one method (design 2.6), server thread only.
struct Bucket {
    double tokens = 0;
    uint64_t t_refill = 0;
};

// A connection that has not authenticated yet (authentication on only).
struct Pending {
    enum class St : uint8_t { Header, Response, Queued };
    net::Socket s;
    net::Addr4 peer;
    uint64_t id = 0;
    uint64_t t_accept = 0;
    St st = St::Header;
    uint8_t method = 0;        // of the queued job (its throttle bucket)
    std::vector<uint8_t> in;   // reserved once (no reallocation leaves a credential in freed memory); wiped
    std::vector<uint8_t> out;  // stream header + AuthRequest
    size_t sent = 0;           // bytes of out already sent
    uint8_t nonce[proto::kAuthNonceSize]{};

    Pending() = default;
    Pending(Pending&&) noexcept = default;
    Pending& operator=(Pending&&) noexcept = default;
    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;
    ~Pending() {  // NOLINT(bugprone-exception-escape): resize() up to the capacity never allocates
        // `in` may hold credentials: the whole buffer (resize value-initialises the bytes beyond size()).
        if (in.capacity() == 0) return;
        in.resize(in.capacity());
        auth::wipe(in.data(), in.size());
    }
};

// Monotonic over every server instance of the process (Stats::auth_failures).
std::atomic<uint64_t> g_auth_failures{0};

struct Conn {
    net::Socket s;
    net::Addr4 peer;
    uint64_t id = 0;
    Streamer* st = nullptr;  // the slot's Streamer (set at the handshake)
    bool streaming = false;  // handshake completed, Streamer active
    uint64_t t_last_rx = 0;
    uint64_t t_last_progress = 0;
    size_t sent = 0;  // bytes of the Streamer's out() already sent
    size_t skip = 0;  // bytes of an oversized inbound message still to be discarded
    std::vector<uint8_t> in;
    // periodic schedule of this connection
    uint64_t next_pass = 0, next_clock = 0, next_open = 0, next_tracks = 0;
    uint64_t next_exits = 0;  // exit observation alone while track maintenance waits (history, full queue)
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
    // auth: the validated authentication setup, null = authentication off.
    bool start(Global& g, const AuthSetup* auth_setup);
    void stop();
    // stop() timed out and a thread of this instance is still busy (a long save or snapshot, a hung auth callback).
    bool exiting() const {
        return !running_.load() && (thread_running_.load() || saver_running_.load() || auth_running_.load());
    }
    // Safe to delete: stopped, and every thread joined or past its last access to this object (the running
    // flags are their final stores). A thread that was never joined nor detached would std::terminate().
    bool releasable() const {
        return !running_.load(std::memory_order_acquire) && !thread_running_.load(std::memory_order_acquire) &&
               !saver_running_.load(std::memory_order_acquire) && !auth_running_.load(std::memory_order_acquire) &&
               !thread_.joinable() && !saver_.joinable() && !auth_.joinable();
    }
    Server* retired_next = nullptr;  // list of replaced instances (see g_server_retired); g_server_mu
    ServerStatus status() const {
        ServerStatus s;
        s.running = running_.load(std::memory_order_acquire);
        s.client_connected = connected_.load(std::memory_order_relaxed);
        s.port = port_pub_.load(std::memory_order_relaxed);
        s.events_streamed = streamed_.load(std::memory_order_relaxed);
        s.events_dropped_stream = lost_.load(std::memory_order_relaxed);
        s.auth_failures = g_auth_failures.load(std::memory_order_relaxed);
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
    void drop_conn(size_t i) noexcept;
    void drop_all() noexcept;
    size_t streaming_count() const;
    bool room_for_reply(Conn& c);
    void reply(Conn& c, uint32_t request_id, proto::ResponseStatus status, std::string_view msg);
    void save_main();
    SaveDone execute_save(const SaveJob& job);

    // Connections are addressed by slot: anything that may close one (the slot's optional is then empty)
    // takes the slot index, and callers check conns_[i] afterwards.
    void accept_all(uint64_t now);
    // A free slot, else the slot of the consumer silent the longest if that one has been silent beyond the replace
    // threshold (closed here), else kNoSlot (Busy; counted). The caller emplaces the new Conn.
    size_t admit(uint64_t now);
    void service_conn(size_t i, uint64_t now, std::vector<uint8_t>& rbuf);
    void handshake(size_t i, uint64_t now);
    // The second half of a handshake: snapshot, Hello and the rest (Streamer::start); `prefix` (the stream header,
    // or what an authenticated connection has not sent yet of its AuthRequest) goes first.
    void begin_stream(size_t i, uint64_t now, const std::vector<uint8_t>& prefix);

    // Authentication (PROTOCOL 3.3): pending connections are addressed by their index in pending_ like slots.
    void accept_pending(net::Socket&& s, const net::Addr4& peer, uint64_t now);
    void service_pending(uint64_t now);
    void service_pending_one(size_t k, uint64_t now);
    void handle_auth_response(size_t k, uint32_t size, uint64_t now);
    bool flush_pending(Pending& p);
    void close_pending(size_t k) noexcept;
    // The unsent rest of the AuthRequest, then Error (no second stream header), through the linger list.
    void pending_reply(size_t k, proto::ErrorCode code, std::string_view msg, uint64_t now);
    void refused(size_t k, uint64_t now);  // Error{AuthFailed}, counted
    void cancel_job(uint64_t conn_id) noexcept;
    void deliver_auth_results(uint64_t now);
    void deliver_auth_result(const AuthDone& d, uint64_t now);
    Bucket& bucket(uint8_t method, uint64_t now);
    void refund(uint8_t method, uint64_t now);
    void auth_main();
    Verdict check_job(const AuthJob& job) noexcept;
    template <class F>
    void count(F&& f) {
        std::lock_guard<std::mutex> lk(details_mu_);
        f(details_);
    }
    void parse_messages(size_t i, uint64_t now);
    void handle_message(size_t i, uint8_t type, proto::Reader& r, uint64_t now);
    void handle_save(size_t i, uint32_t request_id, uint8_t format, std::string_view tag, uint64_t now);
    void flush_conn(size_t i, uint64_t now);
    void close_conn(size_t i);
    void reject_conn(size_t i, proto::ErrorCode code, std::string_view msg);
    void linger(net::Socket&& s, std::vector<uint8_t> out, uint64_t now);
    void service_lingering(uint64_t now, std::vector<uint8_t>& rbuf);
    void deliver_save_results();
    void publish();
    void goodbye_and_close();

    Global* g_ = nullptr;
    net::Socket listen_;
    uint16_t port_ = 0;
    uint64_t caps_ = 0;
    std::vector<std::optional<Conn>> conns_;            // one per slot (max_consumers)
    std::vector<std::unique_ptr<Streamer>> streamers_;  // per slot; created at its first handshake, then reused
    size_t cur_ = kNoSlot;                              // slot being serviced (an exception drops it)
    std::vector<net::PollItem> items_;                  // poll set (reserved at start: no allocation per pass)
    std::deque<Lingering> lingering_;
    uint64_t next_conn_id_ = 1;
    uint64_t accept_pause_until_ = 0;
    size_t out_peak_ = 0;
    Discovery disc_;
    ServerTestHooks hooks_;
    uint64_t interval_ns_ = 2000000;

    std::thread thread_, saver_, auth_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> thread_running_{false}, saver_running_{false}, auth_running_{false};

    // authentication (all null / empty when it is off)
    const AuthSetup* auth_cfg_ = nullptr;
    std::vector<std::optional<Pending>> pending_;  // kMaxPending entries when authentication is on
    bool bind_loopback_ = true;
    Bucket buckets_[3];  // per method (id - 1), server thread only
    uint32_t bucket_budget_ = 0, bucket_refill_ms_ = 0;
    // auth worker mailbox
    std::mutex auth_mu_;
    std::condition_variable auth_cv_;
    std::deque<AuthJob> auth_q_;
    std::vector<AuthDone> auth_done_;
    bool auth_stop_ = false;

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
bool Server::start(Global& g, const AuthSetup* auth_setup) {
    if (running_.load()) return true;
    // a previous run of this instance is still exiting
    if (thread_running_.load() || saver_running_.load() || auth_running_.load()) return false;
    g_ = &g;
    hooks_ = server_test_hooks();
    if (auth_setup) {
        // Fail closed: without a random source no nonce can be drawn, so no server (design section 6).
        uint8_t probe[proto::kAuthNonceSize];
        const auth::Rng r = auth::random_bytes(probe, sizeof probe);
        auth::wipe(probe, sizeof probe);
        if (r != auth::Rng::Ok) {
            std::fprintf(stderr, "svkt: streaming server not started: auth: %s\n",
                         r == auth::Rng::NotReady ? "no random source yet" : "no random source");
            return false;
        }
    }
    std::string err;
    uint16_t port = 0;
    net::Socket l;
    if (!net::listen_tcp(g.cfg.bind_address, g.cfg.port, g.cfg.port_range, l, &port, &err)) {
        std::fprintf(stderr, "svkt: streaming server not started: %s\n", err.c_str());
        return false;
    }
    if (thread_.joinable()) thread_.join();
    if (saver_.joinable()) saver_.join();
    if (auth_.joinable()) auth_.join();
    listen_ = std::move(l);
    port_ = port;
    // (A restart keeps the first init()'s config, so the slot count never changes; every slot is empty here.)
    const size_t slots = std::clamp<uint32_t>(g.cfg.max_consumers, 1u, kMaxConsumers);
    conns_.clear();
    conns_.resize(slots);
    if (streamers_.size() < slots) streamers_.resize(slots);
    auth_cfg_ = auth_setup;
    pending_.clear();
    pending_.resize(auth_setup ? kMaxPending : 0);
    uint32_t bind_ip = 0;
    bind_loopback_ = net::parse_ipv4(g.cfg.bind_address, bind_ip) && net::is_loopback(bind_ip);
    bucket_budget_ = hooks_.auth_budget;
    bucket_refill_ms_ = hooks_.auth_refill_ms;
    for (Bucket& b : buckets_) {
        b.tokens = bucket_budget_;
        b.t_refill = mono();
    }
    items_.clear();
    items_.reserve(1 + slots + pending_.size() + kMaxLingering);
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
            // The registry file whenever local consumers reach the server at 127.0.0.1 (PROTOCOL 7.2); multicast
            // only on request, and then only where the server listens (PROTOCOL 7.1): a loopback bind stays off
            // the network, and another loopback address (127.0.0.2) is not announced at all.
            disc_.start(a, g.cfg.discovery_multicast && multicast_for_bind(g.cfg.bind_address),
                        announce_interface_for_bind(g.cfg.bind_address), registry_for_bind(g.cfg.bind_address));
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lk(details_mu_);
        details_.registry_path = disc_.running() ? disc_.registry_path() : std::string();
        details_.max_consumers = static_cast<uint32_t>(slots);
    }
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(save_mu_);
        save_stop_ = false;
        save_busy_ = false;
        job_.reset();
        done_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(auth_mu_);
        auth_stop_ = false;
        auth_q_.clear();
        auth_done_.clear();
    }
    try {
        thread_running_.store(true);
        thread_ = std::thread(&Server::run, this);
        saver_running_.store(true);
        saver_ = std::thread(&Server::save_main, this);
        if (auth_setup) {
            auth_running_.store(true);
            auth_ = std::thread(&Server::auth_main, this);
        }
    } catch (...) {
        // Every thread that did start waits for its stop flag: set them all, then join them all, and only then
        // clear the running flags (a flag cleared before its thread ended would let a restart race it).
        stop_.store(true);
        {
            std::lock_guard<std::mutex> lk(save_mu_);
            save_stop_ = true;
        }
        save_cv_.notify_all();
        {
            std::lock_guard<std::mutex> lk(auth_mu_);
            auth_stop_ = true;
        }
        auth_cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        if (saver_.joinable()) saver_.join();
        if (auth_.joinable()) auth_.join();
        thread_running_.store(false);
        saver_running_.store(false);
        auth_running_.store(false);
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
    if (!thread_gone(auth_)) {  // (a terminated auth worker may have held auth_mu_)
        {
            std::lock_guard<std::mutex> lk(auth_mu_);
            auth_stop_ = true;
        }
        auth_cv_.notify_all();
    }
    const bool exiting = g_process_exiting.load(std::memory_order_acquire);
    bounded_join(thread_, thread_running_, exiting ? 1000000000ull : 3000000000ull);
    bounded_join(saver_, saver_running_, exiting ? 200000000ull : 3000000000ull);
    // A callback that hangs must not hang shutdown(): the thread is detached after the bound (the Server object and
    // the AuthSetup it uses are never destroyed while it runs).
    bounded_join(auth_, auth_running_, exiting ? 200000000ull : 3000000000ull);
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
        drop_all();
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
    items_.clear();  // (capacity reserved at start: listener + every slot + kMaxLingering)
    const uint64_t t_poll = mono();
    // While accept() is out of descriptors the pending connection keeps the listener readable: leave it out of
    // the poll set (otherwise this thread would spin) until the back-off ends.
    const bool listening = t_poll >= accept_pause_until_;
    if (listening) {
        net::PollItem it;
        it.fd = listen_.get();
        it.want_read = true;
        items_.push_back(it);
    }
    bool pump_now = false, any_conn = false;
    for (const auto& oc : conns_) {
        if (!oc) continue;
        const Conn& c = *oc;
        any_conn = true;
        net::PollItem it;
        it.fd = c.s.get();
        it.want_read = true;
        it.want_write = c.streaming && c.st->out().size() > c.sent;
        // history: keep generating as soon as the socket drains
        if (c.streaming && c.st->in_history() && c.st->out().size() - c.sent < kLowWater) pump_now = true;
        items_.push_back(it);
    }
    // Pending connections: also while one waits for a verdict, the timeout is the stream interval (the verdict is
    // polled for, never signalled).
    for (const auto& op : pending_) {
        if (!op) continue;
        any_conn = true;
        net::PollItem it;
        it.fd = op->s.get();
        it.want_read = true;
        it.want_write = op->sent < op->out.size();
        items_.push_back(it);
    }
    for (auto& l : lingering_) {
        if (items_.size() == items_.capacity()) break;
        net::PollItem it;
        it.fd = l.s.get();
        it.want_read = true;
        it.want_write = l.sent < l.out.size();
        items_.push_back(it);
    }
    // stream interval while a consumer is connected; otherwise only accept/discovery work
    int timeout_ms = pump_now ? 0 : (any_conn ? static_cast<int>(interval_ns_ / 1000000ull) : 50);
    if (!listening) {
        const int pause_ms = static_cast<int>((accept_pause_until_ - t_poll) / 1000000ull) + 1;
        timeout_ms = std::min(timeout_ms, pause_ms);
    }
    if (net::poll_items(items_.data(), items_.size(), timeout_ms) < 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    hooks_ = server_test_hooks();  // after the wait: changes apply to everything handled below
    const uint64_t now = mono();
    // Every connection is serviced every pass (non-blocking reads/sends), whatever poll reported.
    for (size_t i = 0; i < conns_.size(); ++i) {
        if (!conns_[i]) continue;
        cur_ = i;
        service_conn(i, now, rbuf);
    }
    cur_ = kNoSlot;
    // Accepted after every connection has read its socket in this pass, with the same `now`: the replace rule
    // (silent > replace_silence_ms) then sees the Pings that arrived while the previous pass was busy (a long
    // handshake snapshot), instead of taking a consumer that kept pinging for a silent one.
    accept_all(now);
    if (auth_cfg_) {
        // The same holds for admitting an authenticated connection (after the slots' sockets were read).
        service_pending(now);
        deliver_auth_results(now);
    }
    service_lingering(now, rbuf);
    deliver_save_results();
    if (disc_.running() && !stop_.load(std::memory_order_relaxed)) {
        disc_.set_busy(streaming_count() >= conns_.size());  // a new consumer would get Busy (PROTOCOL 7.1)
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
    // It costs the connection being serviced; outside of one (accept, save results) every connection.
    if (cur_ < conns_.size()) drop_conn(cur_);
    else drop_all();
    cur_ = kNoSlot;
    lingering_.clear();
    // A persistent failure (memory exhausted) must not turn this thread into a busy loop.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void Server::drop_conn(size_t i) noexcept {
    if (!conns_[i]) return;
    try {
        close_conn(i);
    } catch (...) {
        conns_[i].reset();  // closes the socket
        connected_.store(streaming_count() > 0, std::memory_order_relaxed);
    }
}

void Server::drop_all() noexcept {
    for (size_t i = 0; i < conns_.size(); ++i) drop_conn(i);
    for (size_t k = 0; k < pending_.size(); ++k) close_pending(k);
}

size_t Server::streaming_count() const {
    size_t n = 0;
    for (const auto& oc : conns_)
        if (oc && oc->streaming) ++n;
    return n;
}

void Server::publish() {
    // Each slot's Streamer counts over all the connections it served, so the sum is the server's total.
    StreamCounters c;
    for (const auto& st : streamers_) {
        if (!st) continue;
        const StreamCounters& s = st->counters();
        c.records_sent += s.records_sent;
        c.records_lost += s.records_lost;
        c.records_recovered += s.records_recovered;
        c.recovery_scans += s.recovery_scans;
    }
    const size_t consumers = streaming_count();
    streamed_.store(c.records_sent, std::memory_order_relaxed);
    lost_.store(c.records_lost, std::memory_order_relaxed);
    connected_.store(consumers > 0, std::memory_order_relaxed);
    uint32_t pending = 0;
    for (const auto& op : pending_)
        if (op) ++pending;
    std::lock_guard<std::mutex> lk(details_mu_);
    details_.consumers = static_cast<uint32_t>(consumers);
    details_.pending = pending;
    details_.records_sent = c.records_sent;
    details_.records_lost = c.records_lost;
    details_.records_recovered = c.records_recovered;
    details_.recovery_scans = c.recovery_scans;
    details_.out_buffer_peak = out_peak_;
}

void Server::goodbye_and_close() {
    // Best effort: Goodbye after what is pending on each connection, one bounded wait for all of them
    // (shutdown must not hang).
    bool any = false;
    for (auto& oc : conns_) {
        if (oc && oc->streaming) {
            oc->st->goodbye();
            any = true;
        }
    }
    const uint64_t deadline = mono() + (g_process_exiting.load() ? ms_to_ns(100) : ms_to_ns(500));
    while (any && mono() < deadline) {
        items_.clear();
        for (auto& oc : conns_) {
            if (!oc || !oc->streaming || oc->sent >= oc->st->out().size()) continue;
            net::PollItem it;
            it.fd = oc->s.get();
            it.want_write = true;
            items_.push_back(it);
        }
        if (items_.empty()) break;
        net::poll_items(items_.data(), items_.size(), 10);
        for (size_t i = 0; i < conns_.size(); ++i) {
            if (!conns_[i] || !conns_[i]->streaming) continue;
            Conn& c = *conns_[i];
            const std::vector<uint8_t>& out = c.st->out();
            if (c.sent >= out.size()) continue;
            const long r = net::send_some(c.s.get(), out.data() + c.sent, out.size() - c.sent);
            if (r < 0) {
                close_conn(i);
                continue;
            }
            c.sent += static_cast<size_t>(r);
        }
    }
    for (size_t i = 0; i < conns_.size(); ++i) {
        if (!conns_[i]) continue;
        if (conns_[i]->streaming) net::shutdown_send(conns_[i]->s.get());
        close_conn(i);
    }
    for (size_t k = 0; k < pending_.size(); ++k) close_pending(k);  // no Goodbye: they never got Hello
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
        if (auth_cfg_) {
            // Authentication on: no slot, no Busy, no replace before the connection authenticated (design 2.5).
            // An exception (allocation failure) costs the newcomer only (accept_pending changes nothing before its
            // allocation; `s` still owns the socket then and closes it), not every consumer (on_exception).
            try {
                accept_pending(std::move(s), peer, now);
            } catch (...) {
                count([](ServerDetails& d) { ++d.exceptions; });
            }
            continue;
        }
        const size_t slot = admit(now);
        if (slot == kNoSlot) {
            linger(std::move(s), error_reply(proto::ErrorCode::Busy, kBusyText), now);
            continue;
        }
        Conn& c = conns_[slot].emplace();
        c.s = std::move(s);
        c.peer = peer;
        c.id = next_conn_id_++;
        c.t_last_rx = now;
        c.t_last_progress = now;
    }
}

size_t Server::admit(uint64_t now) {
    // A free slot, else (PROTOCOL 3) the slot of the connection silent the longest if that one has been silent
    // beyond the replace threshold, else Busy.
    size_t slot = kNoSlot;
    size_t stalest = kNoSlot;
    for (size_t k = 0; k < conns_.size() && slot == kNoSlot; ++k) {
        if (!conns_[k]) slot = k;
        else if (stalest == kNoSlot || conns_[k]->t_last_rx < conns_[stalest]->t_last_rx) stalest = k;
    }
    if (slot != kNoSlot) return slot;
    if (now - conns_[stalest]->t_last_rx <= ms_to_ns(hooks_.replace_silence_ms)) {
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.connections_rejected_busy;
        return kNoSlot;
    }
    // that consumer has been silent too long: the new connection replaces it
    {
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.connections_replaced;
    }
    close_conn(stalest);
    return stalest;
}

void Server::close_conn(size_t i) {
    if (!conns_[i]) return;
    if (conns_[i]->streaming) conns_[i]->st->stop();
    conns_[i].reset();
    connected_.store(streaming_count() > 0, std::memory_order_relaxed);
}

void Server::reject_conn(size_t i, proto::ErrorCode code, std::string_view msg) {
    if (!conns_[i]) return;
    Conn& c = *conns_[i];
    std::vector<uint8_t> out;
    if (c.streaming) {
        // Our stream header went out already: the unsent rest of the stream (complete messages,
        // possibly the tail of a partially sent one), then the Error.
        const std::vector<uint8_t>& pending = c.st->out();
        out.assign(pending.begin() + static_cast<ptrdiff_t>(c.sent), pending.end());
        proto::Writer w(out);
        size_t tok = w.begin_message(proto::Msg::Error);
        w.u32(static_cast<uint32_t>(code));
        w.str(msg, proto::kMaxTextBytes);
        w.end_message(tok);
    } else {
        out = error_reply(code, msg);  // stream header + Error
    }
    net::Socket s = std::move(c.s);
    const uint64_t now = mono();
    close_conn(i);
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

void Server::service_conn(size_t i, uint64_t now, std::vector<uint8_t>& rbuf) {
    // ---- receive ----
    {
        Conn& c = *conns_[i];
        size_t read_total = 0;
        while (read_total < kMaxReadPerIteration) {
            const long r = net::recv_some(c.s.get(), rbuf.data(), rbuf.size());
            if (r == 0) break;
            if (r < 0) {
                close_conn(i);  // peer closed or connection error
                return;
            }
            c.in.insert(c.in.end(), rbuf.data(), rbuf.data() + r);
            c.t_last_rx = now;
            read_total += static_cast<size_t>(r);
        }
        if (!c.streaming && c.in.size() >= proto::kStreamHeaderSize) handshake(i, now);
    }
    if (!conns_[i]) return;
    if (conns_[i]->streaming) parse_messages(i, now);
    if (!conns_[i]) return;
    Conn& c = *conns_[i];

    // ---- liveness ----
    if (now - c.t_last_rx > ms_to_ns(hooks_.heartbeat_timeout_ms)) {
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            ++details_.heartbeat_timeouts;
        }
        close_conn(i);
        return;
    }
    if (!c.streaming) return;

    // ---- produce ----
    Streamer& st = *c.st;
    std::vector<uint8_t>& out = st.out();
    // Periodic messages wait (their timers stay due) while the consumer is not reading.
    const bool room = out.size() - c.sent < kMaxBacklog;
    if (room && now >= c.next_clock) {
        st.clock_sync();
        c.next_clock = now + kClockSyncIntervalNs;
    }
    if (room && !st.in_history()) {
        if (now >= c.next_open) {
            st.open_zones();  // before the pass: zones that closed meanwhile follow as Zone records
            st.system_info_if_changed();
            c.next_open = now + 100000000ull;
        }
        if (now >= c.next_tracks) {
            st.track_maintenance();
            c.next_tracks = now + 1000000000ull;
            c.next_exits = c.next_tracks;
        }
    } else if (now >= c.next_exits) {
        // Track maintenance waits, but thread exits are still observed (it emits nothing): an exit whose slot is
        // reused meanwhile then keeps its final seq, and its TrackEnd follows once maintenance runs again.
        st.observe_exits();
        c.next_exits = now + 1000000000ull;
    }
    if (out.size() - c.sent < kLowWater && (st.in_history() || now >= c.next_pass)) {
        if (c.sent > 0) {
            out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(c.sent));
            c.sent = 0;
        }
        const bool was_history = st.in_history();
        st.pump(kHighWater);
        if (!was_history) c.next_pass = now + interval_ns_;
    }
    out_peak_ = std::max(out_peak_, out.size());
    flush_conn(i, now);
}

void Server::flush_conn(size_t i, uint64_t now) {
    Conn& c = *conns_[i];
    std::vector<uint8_t>& out = c.st->out();
    while (c.sent < out.size()) {
        const long r = net::send_some(c.s.get(), out.data() + c.sent, out.size() - c.sent);
        if (r == 0) break;
        if (r < 0) {
            close_conn(i);
            return;
        }
        c.sent += static_cast<size_t>(r);
        c.t_last_progress = now;
    }
    if (c.sent == out.size()) {
        out.clear();
        c.sent = 0;
        c.t_last_progress = now;
    } else if (c.sent >= kLowWater && c.sent >= out.size() - c.sent) {
        // Drop the sent prefix here too (not only before a pump): a peer that reads slowly but keeps the backlog
        // full with requests would otherwise grow the buffer by everything it ever read. Moves at most as many
        // bytes as were sent since the last erase.
        out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(c.sent));
        c.sent = 0;
    } else if (now - c.t_last_progress > ms_to_ns(hooks_.send_deadline_ms) &&
               now - c.t_last_rx > ms_to_ns(hooks_.send_deadline_ms)) {
        // No bytes accepted for the deadline AND nothing heard from the consumer either: the peer is gone without
        // RST. (A consumer that still pings but stopped reading - backpressure from a full queue, a stalled UI - is
        // kept: the streamer stops producing meanwhile, chunks lap and the loss is reported as Dropped. The
        // heartbeat timeout covers a consumer that stops both.) Sends are non-blocking, so nothing ever waits.
        {
            std::lock_guard<std::mutex> lk(details_mu_);
            ++details_.send_timeouts;
        }
        close_conn(i);
    }
}

void Server::handshake(size_t i, uint64_t now) {
    Conn& c = *conns_[i];
    const HeaderCheck hc = check_header(c.in.data());
    if (hc == HeaderCheck::BadMagic) {
        close_conn(i);  // not an SVKT consumer
        return;
    }
    c.in.erase(c.in.begin(), c.in.begin() + static_cast<ptrdiff_t>(proto::kStreamHeaderSize));
    if (hc == HeaderCheck::BadVersion) {
        reject_conn(i, proto::ErrorCode::VersionMismatch, "unsupported protocol version");
        return;
    }
    if (hc == HeaderCheck::BadRole) {
        reject_conn(i, proto::ErrorCode::Protocol, "expected the consumer role");
        return;
    }
    std::vector<uint8_t> hdr;
    proto::write_stream_header(hdr, proto::Role::Producer);
    begin_stream(i, now, hdr);
}

void Server::begin_stream(size_t i, uint64_t now, const std::vector<uint8_t>& prefix) {
    Conn& c = *conns_[i];
    if (!streamers_[i]) streamers_[i] = std::make_unique<Streamer>(*g_);
    c.st = streamers_[i].get();
    c.streaming = true;
    if (streaming_count() == 1) out_peak_ = 0;  // (the peak describes the consumers since one was alone)
    c.st->start(caps_);                         // snapshot + Hello, clock log, HistoryBegin, TierCoverage
    {
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.snapshots;
    }
    if (hooks_.throw_in_handshake) throw std::bad_alloc();
    if (hooks_.handshake_delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds(hooks_.handshake_delay_ms));
    std::vector<uint8_t>& out = c.st->out();
    out.insert(out.begin(), prefix.begin(), prefix.end());
    c.sent = 0;
    c.t_last_progress = now;
    c.next_pass = 0;
    c.next_clock = now + kClockSyncIntervalNs;
    c.next_open = 0;
    c.next_tracks = now + 1000000000ull;
    c.next_exits = c.next_tracks;
    connected_.store(true, std::memory_order_relaxed);
}

void Server::parse_messages(size_t i, uint64_t now) {
    size_t off = 0;
    for (;;) {
        Conn& c = *conns_[i];
        std::vector<uint8_t>& in = c.in;
        if (c.skip) {
            const size_t n = std::min(c.skip, in.size() - off);
            off += n;
            c.skip -= n;
            if (c.skip) break;  // the rest arrives later
            continue;
        }
        if (in.size() - off < 4) break;
        uint32_t size;
        std::memcpy(&size, in.data() + off, 4);
        if (size == 0 || size > proto::kMaxMessageSize) {
            // framing violated: the stream cannot be resynchronised
            reject_conn(i, proto::ErrorCode::Protocol, "invalid message size");
            return;
        }
        if (size > kMaxInbound) {
            // Larger than any request this producer knows (a newer message type, or unknown trailing fields):
            // skipped without being buffered (PROTOCOL 3.2).
            off += 4;
            c.skip = size;
            continue;
        }
        if (in.size() - off - 4 < size) break;
        const uint8_t type = in[off + 4];
        proto::Reader r(in.data() + off + 5, size - 1);
        off += 4 + size;
        handle_message(i, type, r, now);
        if (!conns_[i]) return;
    }
    std::vector<uint8_t>& in = conns_[i]->in;
    in.erase(in.begin(), in.begin() + static_cast<ptrdiff_t>(off));
}

bool Server::room_for_reply(Conn& c) {
    if (c.st->out().size() - c.sent < kMaxBacklog) return true;
    std::lock_guard<std::mutex> lk(details_mu_);
    ++details_.control_replies_dropped;
    return false;
}

void Server::reply(Conn& c, uint32_t request_id, proto::ResponseStatus status, std::string_view msg) {
    if (room_for_reply(c)) c.st->response(request_id, static_cast<uint8_t>(status), msg);
}

void Server::handle_message(size_t i, uint8_t type, proto::Reader& r, uint64_t now) {
    Conn& c = *conns_[i];
    switch (static_cast<proto::Msg>(type)) {
        case proto::Msg::Ping: {
            const uint64_t token = r.u64();
            const uint64_t cns = r.u64();
            // A peer that floods Pings without reading gets no more Pongs once the backlog is full.
            if (r.ok() && room_for_reply(c)) c.st->pong(token, cns);
            break;
        }
        case proto::Msg::SaveRequest: {
            const uint32_t id = r.u32();
            const uint8_t fmt = r.u8();
            const std::string_view tag = r.str();
            if (r.ok()) handle_save(i, id, fmt, tag, now);
            break;
        }
        case proto::Msg::SetStreamLevel: {
            const uint8_t level = r.u8();
            if (r.ok()) c.st->set_min_level(level);  // this connection only
            break;
        }
        case proto::Msg::Bye: close_conn(i); break;
        default: break;  // unknown types are skipped (PROTOCOL 3.2)
    }
}

void Server::handle_save(size_t i, uint32_t request_id, uint8_t format, std::string_view tag, uint64_t now) {
    Conn& c = *conns_[i];
    auto refuse = [&](const char* msg) {
        reply(c, request_id, proto::ResponseStatus::Refused, msg);
        std::lock_guard<std::mutex> lk(details_mu_);
        ++details_.saves_refused;
    };
    const Config& cfg = g_->cfg;
    const bool loopback = !hooks_.force_remote_peer && net::is_loopback(c.peer.ip);
    if (loopback && !cfg.allow_remote_save) return refuse("remote save requests are disabled");
    if (!loopback && !cfg.allow_remote_save_from_network)
        return refuse("save requests from non-loopback peers are not allowed");
    if (format > static_cast<uint8_t>(proto::SaveFormat::ChromeJson)) return refuse("unknown save format");
    // Built before the busy flag is set: an allocation failure here (the tag) drops the connection but must not
    // leave the flag set (every later save would be refused as "in progress").
    SaveJob j;
    j.conn_id = c.id;
    j.request_id = request_id;
    j.format = format;
    if (hooks_.throw_in_save_job) throw std::bad_alloc();
    j.tag = std::string(tag);
    {
        std::lock_guard<std::mutex> lk(save_mu_);
        if (save_busy_) return refuse("another save is in progress");
        if (last_save_start_ != 0 && now - last_save_start_ < ms_to_ns(hooks_.save_min_interval_ms)) {
            char msg[96];
            std::snprintf(msg, sizeof msg, "rate limited: at most one save every %u ms", hooks_.save_min_interval_ms);
            reply(c, request_id, proto::ResponseStatus::Refused, msg);
            std::lock_guard<std::mutex> lk2(details_mu_);
            ++details_.saves_refused;
            return;
        }
        save_busy_ = true;
        last_save_start_ = now;
        job_ = std::move(j);  // (moves strings: no allocation)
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
        // The response belongs to the connection that asked (another or a new consumer has its own request ids);
        // if that one is gone, it is dropped.
        for (size_t i = 0; i < conns_.size(); ++i) {
            if (!conns_[i] || !conns_[i]->streaming || conns_[i]->id != d.conn_id) continue;
            cur_ = i;
            reply(*conns_[i], d.request_id, d.status, d.message);
            cur_ = kNoSlot;
            break;
        }
    }
}

// ---------------------------------------------------------------------------------------
// Authentication (PROTOCOL 3.3): pending connections on the server thread
// ---------------------------------------------------------------------------------------
void Server::accept_pending(net::Socket&& s, const net::Addr4& peer, uint64_t now) {
    // The input buffer first, before anything changes (no eviction for a newcomer that then fails): reserved once,
    // never reallocated, so no credential is left behind in freed memory.
    if (hooks_.throw_in_auth_accept) throw std::bad_alloc();
    std::vector<uint8_t> in;
    in.reserve(kPendingInputCap + 1);
    // Per source address (non-loopback bind only, unless the test hook sets a limit): every tunnelled or local peer
    // is 127.0.0.1, so a limit there would only lock out the legitimate ones.
    const uint32_t per_source =
        hooks_.auth_pending_per_source ? hooks_.auth_pending_per_source : (bind_loopback_ ? 0u : kAuthPerSourceNetwork);
    if (per_source) {
        uint32_t same = 0;
        for (const auto& op : pending_)
            if (op && op->peer.ip == peer.ip) ++same;
        if (same >= per_source) {
            count([](ServerDetails& d) { ++d.auth_per_source_refused; });
            return;  // closes s
        }
    }
    size_t k = kNoSlot;
    for (size_t j = 0; j < pending_.size() && k == kNoSlot; ++j)
        if (!pending_[j]) k = j;
    if (k == kNoSlot) {
        // Full: drop the entry with the least progress, the oldest in state Header, else the oldest in state
        // Response. A Queued one (its check runs or waits, it holds a throttle token) is never evicted; if all are
        // Queued the newcomer is closed instead.
        size_t victim = kNoSlot;
        for (const Pending::St st : {Pending::St::Header, Pending::St::Response}) {
            for (size_t j = 0; j < pending_.size(); ++j) {
                const Pending& p = *pending_[j];
                if (p.st == st && (victim == kNoSlot || p.t_accept < pending_[victim]->t_accept)) victim = j;
            }
            if (victim != kNoSlot) break;
        }
        count([](ServerDetails& d) { ++d.auth_evicted; });
        if (victim == kNoSlot) return;  // closes s
        close_pending(victim);
        k = victim;
    }
    // (nothing below throws)
    Pending& p = pending_[k].emplace();
    p.in = std::move(in);  // keeps the reserved buffer
    p.s = std::move(s);
    p.peer = peer;
    p.id = next_conn_id_++;
    p.t_accept = now;
}

void Server::service_pending(uint64_t now) {
    for (size_t k = 0; k < pending_.size(); ++k) {
        if (!pending_[k]) continue;
        // An exception (allocation failure) costs this connection only.
        try {
            service_pending_one(k, now);
        } catch (...) {
            count([](ServerDetails& d) { ++d.exceptions; });
            close_pending(k);
        }
    }
}

bool Server::flush_pending(Pending& p) {
    while (p.sent < p.out.size()) {
        const long r = net::send_some(p.s.get(), p.out.data() + p.sent, p.out.size() - p.sent);
        if (r < 0) return false;
        if (r == 0) return true;
        p.sent += static_cast<size_t>(r);
    }
    return true;
}

void Server::service_pending_one(size_t k, uint64_t now) {
    Pending& p = *pending_[k];
    if (!flush_pending(p)) {
        close_pending(k);
        return;
    }
    // ---- receive (straight into `in`, which never reallocates) ----
    while (p.in.size() <= kPendingInputCap) {
        const size_t have = p.in.size();
        const size_t want = kPendingInputCap + 1 - have;
        p.in.resize(have + want);
        const long r = net::recv_some(p.s.get(), p.in.data() + have, want);
        p.in.resize(have + (r > 0 ? static_cast<size_t>(r) : 0u));
        if (r == 0) break;
        if (r < 0) {
            close_pending(k);  // peer closed or connection error (a queued check is cancelled)
            return;
        }
    }
    if (p.in.size() > kPendingInputCap) {
        close_pending(k);  // more input than an AuthResponse and what may follow it before the verdict
        return;
    }
    // ---- consumer stream header -> producer stream header + AuthRequest ----
    if (p.st == Pending::St::Header && p.in.size() >= proto::kStreamHeaderSize) {
        const HeaderCheck hc = check_header(p.in.data());
        if (hc == HeaderCheck::BadMagic) {
            close_pending(k);  // not an SVKT consumer
            return;
        }
        if (hc != HeaderCheck::Ok) {
            net::Socket s = std::move(p.s);
            close_pending(k);
            linger(std::move(s),
                   hc == HeaderCheck::BadVersion
                       ? error_reply(proto::ErrorCode::VersionMismatch, "unsupported protocol version")
                       : error_reply(proto::ErrorCode::Protocol, "expected the consumer role"),
                   now);
            return;
        }
        p.in.erase(p.in.begin(), p.in.begin() + static_cast<ptrdiff_t>(proto::kStreamHeaderSize));
        if (auth::random_bytes(p.nonce, sizeof p.nonce) != auth::Rng::Ok) {
            // never a zero or reused nonce: no AuthRequest at all
            count([](ServerDetails& d) { ++d.auth_rng_failures; });
            close_pending(k);
            return;
        }
        proto::write_stream_header(p.out, proto::Role::Producer);
        proto::Writer w(p.out);
        const size_t tok = w.begin_message(proto::Msg::AuthRequest);
        w.bytes(p.nonce, sizeof p.nonce);
        uint8_t methods[3] = {};
        uint8_t n = 0;
        for (uint8_t m = 1; m <= 3; ++m)
            if (auth_cfg_->offers(m)) methods[n++] = m;
        w.u8(n);
        w.bytes(methods, n);
        w.end_message(tok);
        p.st = Pending::St::Response;
        if (!flush_pending(p)) {
            close_pending(k);
            return;
        }
    }
    // ---- the one AuthResponse ----
    if (p.st == Pending::St::Response && p.in.size() >= 4) {
        uint32_t size;
        std::memcpy(&size, p.in.data(), 4);
        // Anything but an AuthResponse first (a consumer before revision 4 pings at once) is decided as soon as its
        // size or type is known, without buffering its body.
        const bool bad_size = size == 0 || size > proto::kMaxAuthResponseSize;
        if (bad_size || (p.in.size() >= 5 && p.in[4] != static_cast<uint8_t>(proto::Msg::AuthResponse))) {
            count([](ServerDetails& d) { ++d.auth_not_attempted; });
            pending_reply(k, proto::ErrorCode::AuthRequired,
                          "authentication required (" + auth_cfg_->methods_text() +
                              "): this consumer is too old to authenticate (needs protocol revision 4); update svkt "
                              "/ svkt_viewer",
                          now);
            return;
        }
        if (p.in.size() - 4 >= size) {
            handle_auth_response(k, size, now);
            if (!pending_[k]) return;
        }
    }
    // ---- deadline (from accept; no heartbeat or send deadline before the verdict) ----
    if (now - p.t_accept < ms_to_ns(hooks_.auth_timeout_ms)) return;
    count([&](ServerDetails& d) {
        ++d.auth_timeouts;
        if (p.st != Pending::St::Queued) ++d.auth_not_attempted;
    });
    switch (p.st) {
        case Pending::St::Header: close_pending(k); break;  // not even a stream header: closed without a message
        case Pending::St::Response:
            pending_reply(k, proto::ErrorCode::AuthRequired, "authentication timed out", now);
            break;
        case Pending::St::Queued:
            // no verdict in time (a slow or hung callback): the job is cancelled, a later verdict dropped
            pending_reply(k, proto::ErrorCode::AuthUnavailable, "the credentials could not be checked in time", now);
            break;
    }
}

void Server::handle_auth_response(size_t k, uint32_t size, uint64_t now) {
    Pending& p = *pending_[k];
    // Format checks that need no secret: refused at once, without using the budget (design 2.6).
    proto::Reader r(p.in.data() + 5, size - 1);
    const uint8_t method = r.u8();
    if (!r.ok() || !auth_cfg_->offers(method)) return refused(k, now);
    AuthJob job;
    job.conn_id = p.id;
    job.method = method;
    job.deadline = p.t_accept + ms_to_ns(hooks_.auth_timeout_ms);
    switch (static_cast<proto::AuthMethod>(method)) {
        case proto::AuthMethod::Password: {
            const std::string_view user = r.str();
            const std::string_view password = r.str();
            if (!r.ok() || user.size() > proto::kMaxAuthUserBytes || password.size() > proto::kMaxAuthPasswordBytes ||
                password.empty() || !auth::valid_utf8(user) || !auth::valid_utf8(password))
                return refused(k, now);
            job.user.assign(user);
            job.secret.assign(password);
            break;
        }
        case proto::AuthMethod::Token: {
            const std::string_view token = r.str();
            if (!r.ok() || token.size() > proto::kMaxAuthTokenBytes || token.empty() || !auth::valid_utf8(token))
                return refused(k, now);
            job.secret.assign(token);
            break;
        }
        case proto::AuthMethod::Ed25519: {
            uint8_t consumer_nonce[proto::kAuthNonceSize];
            if (r.remaining() < job.key.size() + sizeof consumer_nonce + job.sig.size()) return refused(k, now);
            std::memcpy(job.key.data(), r.data(), job.key.size());
            r.skip(job.key.size());
            std::memcpy(consumer_nonce, r.data(), sizeof consumer_nonce);
            r.skip(sizeof consumer_nonce);
            std::memcpy(job.sig.data(), r.data(), job.sig.size());
            r.skip(job.sig.size());
            job.msg = auth::signed_message(p.nonce, consumer_nonce);
            break;
        }
    }
    // (bytes after the method's fields are ignored: PROTOCOL 3.2 extension rule)
    Bucket& b = bucket(method, now);
    if (b.tokens < 1.0) {
        count([](ServerDetails& d) { ++d.auth_throttled; });
        pending_reply(k, proto::ErrorCode::AuthUnavailable,
                      "too many failed authentication attempts; try again in a few seconds", now);
        return;
    }
    // The message leaves `in` (wiped first); what the consumer sent after it stays for after the verdict.
    auth::wipe(p.in.data(), 4 + size_t(size));
    p.in.erase(p.in.begin(), p.in.begin() + 4 + static_cast<ptrdiff_t>(size));
    size_t queued;
    {
        std::lock_guard<std::mutex> lk(auth_mu_);
        auth_q_.push_back(std::move(job));
        queued = auth_q_.size();
    }
    auth_cv_.notify_one();
    b.tokens -= 1.0;  // (after the push: an allocation failure above costs no budget)
    p.st = Pending::St::Queued;
    p.method = method;
    // At most one job per pending entry, and a closed entry's job leaves the queue (cancel_job).
    assert(queued <= kMaxPending);
    count([&](ServerDetails& d) { d.auth_queue_max = std::max<uint64_t>(d.auth_queue_max, queued); });
}

Bucket& Server::bucket(uint8_t method, uint64_t now) {
    // A change of the test hooks refills every bucket to the new budget (design 2.6).
    if (hooks_.auth_budget != bucket_budget_ || hooks_.auth_refill_ms != bucket_refill_ms_) {
        bucket_budget_ = hooks_.auth_budget;
        bucket_refill_ms_ = hooks_.auth_refill_ms;
        for (Bucket& x : buckets_) {
            x.tokens = bucket_budget_;
            x.t_refill = now;
        }
    }
    Bucket& b = buckets_[(method - 1u) % 3u];
    const double cap = bucket_budget_;
    if (bucket_refill_ms_ == 0) b.tokens = cap;
    else if (now > b.t_refill)
        b.tokens = std::min(cap, b.tokens + double(now - b.t_refill) / double(ms_to_ns(bucket_refill_ms_)));
    b.t_refill = std::max(b.t_refill, now);
    return b;
}

void Server::refund(uint8_t method, uint64_t now) {
    Bucket& b = bucket(method, now);
    b.tokens = std::min<double>(bucket_budget_, b.tokens + 1.0);
}

void Server::close_pending(size_t k) noexcept {
    if (k >= pending_.size() || !pending_[k]) return;
    if (pending_[k]->st == Pending::St::Queued) cancel_job(pending_[k]->id);
    pending_[k].reset();  // closes the socket, wipes `in`
}

void Server::cancel_job(uint64_t conn_id) noexcept {
    bool cancelled = false;
    {
        std::lock_guard<std::mutex> lk(auth_mu_);
        for (auto it = auth_q_.begin(); it != auth_q_.end(); ++it) {
            if (it->conn_id != conn_id) continue;
            // (the job's credentials are wiped: by its move assignment when a neighbour moves over it, else by its
            // destructor)
            auth_q_.erase(it);
            cancelled = true;
            break;
        }
    }
    // (not taken yet: the worker has it, or its verdict waits in auth_done_ and is dropped as nobody's)
    if (!cancelled) return;
    try {
        count([](ServerDetails& d) { ++d.auth_jobs_cancelled; });
    } catch (...) {
    }
}

void Server::pending_reply(size_t k, proto::ErrorCode code, std::string_view msg, uint64_t now) {
    Pending& p = *pending_[k];
    // Our stream header went out with the AuthRequest: what is left of that, then the Error.
    std::vector<uint8_t> out(p.out.begin() + static_cast<ptrdiff_t>(p.sent), p.out.end());
    append_error(out, code, msg);
    net::Socket s = std::move(p.s);
    close_pending(k);
    linger(std::move(s), std::move(out), now);
}

void Server::refused(size_t k, uint64_t now) {
    g_auth_failures.fetch_add(1, std::memory_order_relaxed);
    count([](ServerDetails& d) { ++d.auth_failed; });
    // One answer for every refusal: it never says which part was wrong.
    pending_reply(k, proto::ErrorCode::AuthFailed, kAuthFailedText, now);
}

void Server::deliver_auth_results(uint64_t now) {
    std::vector<AuthDone> done;
    {
        std::lock_guard<std::mutex> lk(auth_mu_);
        if (auth_done_.empty()) return;
        done.swap(auth_done_);
    }
    for (const AuthDone& d : done) {
        // Each verdict on its own: an exception (allocation failure in the handshake snapshot) costs that
        // connection only, every other consumer keeps streaming.
        try {
            deliver_auth_result(d, now);
        } catch (...) {
            count([](ServerDetails& x) { ++x.exceptions; });
            if (cur_ < conns_.size()) drop_conn(cur_);
            cur_ = kNoSlot;
            for (size_t k = 0; k < pending_.size(); ++k)
                if (pending_[k] && pending_[k]->id == d.conn_id) close_pending(k);
        }
    }
}

void Server::deliver_auth_result(const AuthDone& d, uint64_t now) {
    if (d.verdict == Verdict::Exception) count([](ServerDetails& x) { ++x.auth_callback_exceptions; });
    size_t k = kNoSlot;
    for (size_t j = 0; j < pending_.size() && k == kNoSlot; ++j)
        if (pending_[j] && pending_[j]->id == d.conn_id && pending_[j]->st == Pending::St::Queued) k = j;
    if (k == kNoSlot) return;  // the connection went away (closed, timed out, evicted): the verdict is dropped
    switch (d.verdict) {
        case Verdict::Ok: break;
        case Verdict::NotMember:
            // Membership is checked before any verification: such an attempt costs one keys file read and a
            // string compare per line, never a curve operation, and guesses nothing, so it costs no budget
            // (design 2.6). It is still a refusal like any other.
            refund(d.method, now);
            count([](ServerDetails& x) { ++x.auth_not_member; });
            return refused(k, now);
        case Verdict::Refused:
        case Verdict::Exception: return refused(k, now);
        case Verdict::Expired:
            count([](ServerDetails& x) { ++x.auth_timeouts; });
            return pending_reply(k, proto::ErrorCode::AuthUnavailable, "the credentials could not be checked in time",
                                 now);
    }
    // Allowed: correct attempts never use the budget.
    refund(d.method, now);
    count([](ServerDetails& x) { ++x.auth_ok; });
    // Admission as for a new connection without authentication (after every slot's socket was read this pass).
    const size_t slot = admit(now);
    if (slot == kNoSlot) return pending_reply(k, proto::ErrorCode::Busy, kBusyText, now);  // no second header
    Pending& p = *pending_[k];
    const std::vector<uint8_t> prefix(p.out.begin() + static_cast<ptrdiff_t>(p.sent), p.out.end());
    // Out of the pending table before the stream starts: a throw in begin_stream must not leave the socket in both.
    Pending moved = std::move(p);
    pending_[k].reset();
    cur_ = slot;
    Conn& c = conns_[slot].emplace();
    c.s = std::move(moved.s);
    c.peer = moved.peer;
    c.id = moved.id;
    c.t_last_rx = now;  // a slow verdict must not make it the next replace victim or a heartbeat timeout
    c.t_last_progress = now;
    c.in = std::move(moved.in);  // what the consumer sent after its AuthResponse
    begin_stream(slot, now, prefix);
    cur_ = kNoSlot;
}

// ---------------------------------------------------------------------------------------
// Auth worker
// ---------------------------------------------------------------------------------------
void Server::auth_main() {
    os::set_current_thread_name("svkt-auth");
    for (;;) {
        AuthJob job;
        {
            std::unique_lock<std::mutex> lk(auth_mu_);
            auth_cv_.wait(lk, [&] { return !auth_q_.empty() || auth_stop_; });
            if (auth_stop_) break;
            job = std::move(auth_q_.front());
            auth_q_.pop_front();
        }
        AuthDone d;
        d.conn_id = job.conn_id;
        d.method = job.method;
        d.verdict = Verdict::Expired;
        if (mono() < job.deadline) {  // else skipped without a call: nobody waits for it any more
            if (const uint32_t delay = server_test_hooks().auth_check_delay_ms)
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            d.verdict = check_job(job);
        }
        auth::wipe(job.user);
        auth::wipe(job.secret);
        std::lock_guard<std::mutex> lk(auth_mu_);
        try {
            auth_done_.push_back(d);
        } catch (...) {
            // out of memory: this verdict is lost, the connection times out
        }
    }
    auth_running_.store(false, std::memory_order_release);
}

Verdict Server::check_job(const AuthJob& job) noexcept {
    const AuthSetup& a = *auth_cfg_;
    try {
        switch (static_cast<proto::AuthMethod>(job.method)) {
            case proto::AuthMethod::Password:
                if (a.password_fixed) {
                    // both digests always compared (& not &&): the time does not tell which one differed
                    const bool user_ok = auth::equal_digest(auth::digest(job.user), a.user_digest);
                    const bool password_ok = auth::equal_digest(auth::digest(job.secret), a.password_digest);
                    return (user_ok & password_ok) ? Verdict::Ok : Verdict::Refused;
                }
                try {
                    return a.password_check(job.user, job.secret) ? Verdict::Ok : Verdict::Refused;
                } catch (...) {
                    return Verdict::Exception;
                }
            case proto::AuthMethod::Token:
                if (a.token_fixed)
                    return auth::equal_digest(auth::digest(job.secret), a.token_digest) ? Verdict::Ok
                                                                                        : Verdict::Refused;
                try {
                    return a.token_check(job.secret) ? Verdict::Ok : Verdict::Refused;
                } catch (...) {
                    return Verdict::Exception;
                }
            case proto::AuthMethod::Ed25519: {
                // Membership first (PROTOCOL 3.3): a key that is not allowed is never verified. The keys file is
                // searched by comparing each line's base64 field with the key's encoding (file_has_key), so a
                // non-member attempt, which is refunded, costs one file read and a string compare per line, never
                // a curve operation.
                bool member = std::find(a.keys.begin(), a.keys.end(), job.key) != a.keys.end();
                if (!member && !a.keys_file.empty()) {
                    std::string text;
                    if (auth::read_small_regular_file(a.keys_file, kAuthKeysFileMax, text, nullptr)) {
                        member = auth::file_has_key(text, job.key);
                    } else {
                        count([](ServerDetails& x) { ++x.auth_keys_file_errors; });
                    }
                }
                if (!member) return Verdict::NotMember;
                return auth::ed25519_verify(job.key, job.msg.data(), job.msg.size(), job.sig) ? Verdict::Ok
                                                                                              : Verdict::Refused;
            }
        }
    } catch (...) {
        // (out of memory while reading the keys file or hashing)
    }
    return Verdict::Refused;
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
// The authentication setup (see AuthSetup), built by the first server_prepare() / server_start() from Config::auth.
// Guarded by g_server_mu. g_auth_error not empty: the configuration is invalid (or its setup could not be built)
// and no server is ever started. A fixed buffer, not a std::string: global state is never destroyed (DESIGN 1.2),
// and server_start() may still run during process teardown.
bool g_auth_built = false;
char g_auth_error[256] = {};
AuthSetup* g_auth_setup = nullptr;  // null: authentication off

void set_auth_error(const char* why) noexcept { std::snprintf(g_auth_error, sizeof g_auth_error, "%s", why); }

// Validates g.cfg.auth once, keeps what the server needs (digests instead of the fixed credentials), and wipes the
// credential strings of the library's Config copy, however it ends. Also on an invalid configuration or an
// allocation failure (an error is kept: a later start must not find a wiped and therefore different configuration).
void build_auth_setup(Global& g) noexcept {
    AuthConfig& a = g.cfg.auth;
    struct Wipe {
        AuthConfig& a;
        ~Wipe() { wipe_fixed_credentials(a); }
    } wiper{a};
    g_auth_built = true;
    try {
        std::string why;
        if (!validate_auth(a, &why)) {
            set_auth_error(why.c_str());
            return;
        }
        if (!auth_enabled(a)) return;
        auto s = std::make_unique<AuthSetup>();
        if (server_test_hooks().throw_in_auth_setup) throw std::bad_alloc();
        s->password_fixed = !a.username.empty();
        s->password = s->password_fixed || static_cast<bool>(a.password_check);
        if (s->password_fixed) {
            s->user_digest = auth::digest(a.username);
            s->password_digest = auth::digest(a.password);
        }
        s->password_check = a.password_check;
        s->token_fixed = !a.token.empty();
        s->token = s->token_fixed || static_cast<bool>(a.token_check);
        if (s->token_fixed) s->token_digest = auth::digest(a.token);
        s->token_check = a.token_check;
        for (const std::string& line : a.allowed_keys) {
            auth::Key32 k{};
            if (auth::parse_public_key_line(line, k) && std::find(s->keys.begin(), s->keys.end(), k) == s->keys.end())
                s->keys.push_back(k);
        }
        s->keys_file = a.allowed_keys_file;
        s->key = !a.allowed_keys.empty() || !a.allowed_keys_file.empty();
        g_auth_setup = s.release();
    } catch (...) {
        // Fail closed: the fixed credentials are wiped now, so a retry would see a configuration without them.
        set_auth_error("the setup could not be built (out of memory)");
    }
}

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

bool auth_enabled(const AuthConfig& a) {
    return a.password_check || !a.username.empty() || !a.password.empty() || a.token_check || !a.token.empty() ||
           !a.allowed_keys.empty() || !a.allowed_keys_file.empty();
}

bool validate_auth(const AuthConfig& a, std::string* why) {
    auto fail = [&](std::string reason) {
        if (why) *why = std::move(reason);
        return false;
    };
    if (a.required && !auth_enabled(a)) return fail("required but no method is configured");
    const bool fixed_pair = !a.username.empty() || !a.password.empty();
    if (a.password_check && fixed_pair) return fail("password_check and a fixed user name / password are both set");
    if (fixed_pair && (a.username.empty() || a.password.empty()))
        return fail("the fixed password method needs both a user name and a password");
    if (a.token_check && !a.token.empty()) return fail("token_check and a fixed token are both set");
    struct Fixed {
        const std::string& value;
        size_t max;
        const char* what;
    };
    for (const Fixed& f : {Fixed{a.username, proto::kMaxAuthUserBytes, "user name"},
                           Fixed{a.password, proto::kMaxAuthPasswordBytes, "password"},
                           Fixed{a.token, proto::kMaxAuthTokenBytes, "token"}}) {
        if (f.value.size() > f.max)
            return fail(std::string("the fixed ") + f.what + " is longer than " + std::to_string(f.max) + " bytes");
        if (!auth::valid_utf8(f.value))
            return fail(std::string("the fixed ") + f.what + " is not valid UTF-8 or contains U+0000");
    }
    for (size_t i = 0; i < a.allowed_keys.size(); ++i) {
        auth::Key32 k{};
        if (!auth::parse_public_key_line(a.allowed_keys[i], k))
            return fail("allowed_keys[" + std::to_string(i) +
                        "] is not a usable \"ssh-ed25519 <base64> [comment]\" line (no options, an Ed25519 key that "
                        "is not of small order)");
    }
    return true;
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
void server_prepare(Global& g) noexcept {
    if (g_server_forked.load(std::memory_order_relaxed)) {
        // (no server ever starts here; g_server_mu may be held by a thread that does not exist in this process)
        wipe_fixed_credentials(g.cfg.auth);
        return;
    }
    try {
        std::lock_guard<std::mutex> lk(g_server_mu);
        if (!g_auth_built) build_auth_setup(g);
    } catch (...) {
        // (the lock failed: server_start() builds the setup)
    }
}

bool server_start(Global& g) {
    if (g_server_forked.load(std::memory_order_relaxed)) {
        wipe_fixed_credentials(g.cfg.auth);  // (as in server_prepare)
        return false;
    }
    std::lock_guard<std::mutex> lk(g_server_mu);
#if !defined(_WIN32)
    static bool atfork_registered = false;
    if (!atfork_registered) {
        // Child handler only (an atomic store): no lock ordering against the core's handlers.
        atfork_registered = pthread_atfork(nullptr, nullptr, &server_atfork_child) == 0;
    }
#endif
    try {
        if (!g_auth_built) build_auth_setup(g);
        if (g_auth_error[0] != '\0') {
            // Fail closed: a misconfigured authentication never opens an unauthenticated port.
            std::fprintf(stderr, "svkt: streaming server not started: auth: %s\n", g_auth_error);
            return false;
        }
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
        return s->start(g, g_auth_setup);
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
    // No server thread is left that could use the setup (or call one of its callbacks). The core releases its Global
    // (and Config) next, so a later init() would bring a new configuration: built again then.
    delete g_auth_setup;
    g_auth_setup = nullptr;
    g_auth_built = false;
    g_auth_error[0] = '\0';
    return true;
}

ServerStatus server_status() noexcept {
    // Lock-free: called by svkt::stats() from any thread, including in a fork()ed child (no server there).
    if (g_server_forked.load(std::memory_order_relaxed)) return ServerStatus{};
    Server* s = g_server.load(std::memory_order_acquire);
    return s ? s->status() : ServerStatus{};
}

}  // namespace svkt::detail
