#include <svkt/reader/connection.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/platform.hpp>

#include "net.hpp"
#include "process.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

namespace svkt::reader {

namespace {
constexpr size_t kMergeBatchBelow = 1u << 20;  // append to the last queued batch while it is smaller than this
constexpr size_t kMaxMergedBatch = 4u << 20;
constexpr int kPollSliceMs = 20;
constexpr size_t kMaxResponses = 1024;                     // Responses kept until take_responses()
constexpr size_t kMaxResponseText = proto::kMaxTextBytes;  // bytes kept of each Response's message

net::socket_t sock_of(uint64_t v) { return static_cast<net::socket_t>(v); }
uint64_t sock_val(net::socket_t s) { return static_cast<uint64_t>(s); }

// One TCP connection attempt, waited for in slices so that a stop request is seen. kInvalid if it failed (*err says
// why) or stop was set (*err stays empty).
net::socket_t connect_once(const in_addr& addr, uint16_t port, int timeout_ms, const std::atomic<bool>& stop,
                           std::string* err) {
    net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == net::kInvalid) {
        *err = "socket(): " + net::error_string(net::last_error());
        return net::kInvalid;
    }
    net::set_nonblocking(s, true);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr = addr;
    sa.sin_port = htons(port);
    if (::connect(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
        int e = net::last_error();
        if (!net::would_block(e)) {
            net::close_socket(s);
            *err = "connect: " + net::error_string(e);
            return net::kInvalid;
        }
        const uint64_t deadline = monotonic_ns() + uint64_t(std::max(timeout_ms, 1)) * 1000000ull;
        for (;;) {
            if (stop.load()) {
                net::close_socket(s);
                return net::kInvalid;
            }
            net::pollfd_t pf{};
            pf.fd = s;
            pf.events = POLLOUT;
            int pr = net::poll_fds(&pf, 1, std::min(kPollSliceMs, std::max(timeout_ms, 1)));
            if (pr > 0) break;
            if (pr < 0 && !net::interrupted(net::last_error())) {
                *err = "connect poll: " + net::error_string(net::last_error());
                net::close_socket(s);
                return net::kInvalid;
            }
            if (monotonic_ns() > deadline) {
                net::close_socket(s);
                *err = "connect timeout";
                return net::kInvalid;
            }
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len);
        if (so_err != 0) {
            net::close_socket(s);
            *err = "connect: " + net::error_string(so_err);
            return net::kInvalid;
        }
    }
    return s;
}

// A TCP port on 127.0.0.1 that is free right now (0 if none could be found), for the local end of an ssh tunnel.
uint16_t free_loopback_port() {
    net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == net::kInvalid) return 0;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = 0;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    socklen_t len = sizeof(sa);
    uint16_t port = 0;
    if (::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) == 0)
        port = ntohs(sa.sin_port);
    net::close_socket(s);
    return port;
}

enum class Lookup { Ok, Failed, Stopped };

// The IPv4 address of host. A name is looked up on a helper thread, so that a stop need not wait for a name service
// that does not answer: getaddrinfo cannot be interrupted, and gives up only after its own timeouts (glibc 5 s per
// server and attempt, Windows about 10-15 s). The helper is detached and shares nothing but its result: it may end
// after the Connection is gone.
Lookup lookup_host(const std::string& host, const std::atomic<bool>& stop, in_addr& out) {
    if (inet_pton(AF_INET, host.c_str(), &out) == 1) return Lookup::Ok;
    struct Result {
        std::atomic<int> state{0};  // 0 running, 1 found, 2 failed
        in_addr addr{};
    };
    auto result = std::make_shared<Result>();
    try {
        std::thread([result, host] {
            in_addr a{};
            const bool ok = net::resolve_ipv4(host, a);
            result->addr = a;
            result->state.store(ok ? 1 : 2, std::memory_order_release);
        }).detach();
    } catch (const std::system_error&) {
        return net::resolve_ipv4(host, out) ? Lookup::Ok : Lookup::Failed;  // no thread to be had: wait here
    }
    for (;;) {
        const int st = result->state.load(std::memory_order_acquire);
        if (st == 1) {
            out = result->addr;
            return Lookup::Ok;
        }
        if (st == 2) return Lookup::Failed;
        if (stop.load()) return Lookup::Stopped;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
}  // namespace

bool parse_endpoint(const std::string& s, ConnectionOptions& o, std::string* err) {
    if (is_ssh_endpoint(s)) {
        SshTarget t;
        uint16_t port = 0;
        if (!parse_ssh_endpoint(s, t, port, err)) return false;
        o.via_ssh = true;
        o.ssh = std::move(t);
        o.port = port ? port : proto::kDefaultPort;
        return true;
    }
    std::string host;
    uint16_t port = 0;
    if (!parse_host_port(s, host, port)) {
        if (err) *err = "expected host[:port] or, through ssh, ssh://[user@]host[:port]";
        return false;
    }
    o.via_ssh = false;
    o.host = std::move(host);
    o.port = port;
    return true;
}

bool parse_host_port(const std::string& s, std::string& host, uint16_t& port, uint16_t default_port) {
    if (s.empty()) return false;
    size_t colon = s.rfind(':');
    if (colon == std::string::npos) {
        host = s;
        port = default_port;
        return true;
    }
    host = s.substr(0, colon);
    std::string p = s.substr(colon + 1);
    if (host.empty() || p.empty() || p.size() > 5) return false;
    unsigned v = 0;
    for (char c : p) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + unsigned(c - '0');
    }
    if (v == 0 || v > 65535) return false;
    port = static_cast<uint16_t>(v);
    return true;
}

const char* conn_state_name(ConnState s) {
    switch (s) {
        case ConnState::Idle: return "idle";
        case ConnState::Connecting: return "connecting";
        case ConnState::Handshake: return "handshake";
        case ConnState::Streaming: return "streaming";
        case ConnState::Closed: return "closed";
        case ConnState::Failed: return "failed";
    }
    return "?";
}

Connection::Connection(ConnectionOptions opt) : opt_(std::move(opt)) {
    if (opt_.max_queue_bytes < (1u << 20)) opt_.max_queue_bytes = 1u << 20;
    if (opt_.recv_chunk < 4096) opt_.recv_chunk = 4096;
    if (opt_.ping_interval_ms <= 0 || opt_.ping_interval_ms > 2000) opt_.ping_interval_ms = 1000;
    status_.queue_capacity = opt_.max_queue_bytes;
    socket_ = sock_val(net::kInvalid);
    const AuthOptions& a = opt_.auth;
    auth_explicit_ = !a.username.empty() || !a.password.empty() || !a.token.empty() || !a.key_file.empty();
}

Connection::~Connection() {
    stop(true);
    auth::wipe(opt_.auth.password);
    auth::wipe(opt_.auth.token);
}

bool Connection::start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) return false;
    {
        std::lock_guard lk(mu_);
        status_.state = ConnState::Connecting;
    }
    thread_ = std::thread([this] { run(); });
    return true;
}

void Connection::stop(bool send_bye) {
    send_bye_.store(send_bye);
    stop_.store(true);
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

bool Connection::pop(Batch& out) {
    std::lock_guard lk(mu_);
    if (queue_.empty()) return false;
    out = std::move(queue_.front());
    queue_.pop_front();
    queue_bytes_ -= out.data.size();
    status_.queue_bytes = queue_bytes_;
    cv_.notify_all();  // the network thread may be waiting for space
    return true;
}

bool Connection::pop_wait(Batch& out, int timeout_ms) {
    std::unique_lock lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !queue_.empty() || thread_done_.load(); });
    if (queue_.empty()) return false;
    out = std::move(queue_.front());
    queue_.pop_front();
    queue_bytes_ -= out.data.size();
    status_.queue_bytes = queue_bytes_;
    cv_.notify_all();
    return true;
}

bool Connection::finished() const {
    std::lock_guard lk(mu_);
    return thread_done_.load() && queue_.empty();
}

ConnectionStatus Connection::status() const {
    std::lock_guard lk(mu_);
    ConnectionStatus s = status_;
    s.queue_bytes = queue_bytes_;
    PingEstimator::Sample cur = ping_.current();
    s.pongs = ping_.count();
    s.offset_valid = ping_.has_estimate();
    s.offset_frozen = ping_.frozen();
    s.offset_ns = cur.offset_ns;
    s.rtt_ns = s.offset_valid ? cur.rtt_ns : 0;
    s.refinement_available = ping_.refinement_available();
    return s;
}

std::vector<ResponseInfo> Connection::take_responses() {
    std::lock_guard lk(mu_);
    return std::exchange(responses_, {});
}

std::vector<std::string> Connection::take_log() {
    std::lock_guard lk(mu_);
    return std::exchange(log_, {});
}

void Connection::log(std::string line) {
    // caller holds mu_ or is single-threaded at that point; keep the log bounded
    if (log_.size() > 1000) log_.erase(log_.begin(), log_.begin() + 500);
    log_.push_back(std::move(line));
}

bool Connection::apply_offset_refinement() {
    std::lock_guard lk(mu_);
    if (!ping_.refinement_available()) return false;
    PingEstimator::Sample old = ping_.current();
    PingEstimator::Sample now = ping_.apply_refinement();
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s: ping offset refined %lld ns -> %lld ns (rtt %llu -> %llu ns)",
                  endpoint().c_str(), static_cast<long long>(old.offset_ns), static_cast<long long>(now.offset_ns),
                  static_cast<unsigned long long>(old.rtt_ns), static_cast<unsigned long long>(now.rtt_ns));
    log(buf);
    return true;
}

void Connection::queue_outgoing(std::vector<uint8_t> msg) {
    std::lock_guard lk(mu_);
    outgoing_.push_back(std::move(msg));
}

bool Connection::save_request(proto::SaveFormat format, const std::string& tag, uint32_t* request_id) {
    std::vector<uint8_t> m;
    uint32_t id = 0;
    {
        std::lock_guard lk(mu_);
        if (status_.state != ConnState::Streaming || !status_.have_hello ||
            !(status_.hello.capabilities & proto::caps::SaveRequest))
            return false;
        id = next_request_id_++;
    }
    proto::Writer w(m);
    size_t tok = w.begin_message(proto::Msg::SaveRequest);
    w.u32(id);
    w.u8(static_cast<uint8_t>(format));
    w.str(tag, 48);
    w.end_message(tok);
    queue_outgoing(std::move(m));
    if (request_id) *request_id = id;
    return true;
}

bool Connection::set_stream_level(uint8_t level) {
    {
        std::lock_guard lk(mu_);
        if (status_.state != ConnState::Streaming || !status_.have_hello ||
            !(status_.hello.capabilities & proto::caps::SetStreamLevel))
            return false;
    }
    std::vector<uint8_t> m;
    proto::Writer w(m);
    size_t tok = w.begin_message(proto::Msg::SetStreamLevel);
    w.u8(level);
    w.end_message(tok);
    queue_outgoing(std::move(m));
    return true;
}

void Connection::set_failed(const std::string& err) {
    std::lock_guard lk(mu_);
    status_.state = ConnState::Failed;
    // Keep an error the producer reported (e.g. Busy) - a reset that follows it is only a consequence.
    if (status_.error.empty()) status_.error = err;
    else status_.error += " (" + err + ")";
    log(endpoint() + ": " + err);
}

void Connection::push_batch(std::vector<uint8_t>&& data) {
    std::lock_guard lk(mu_);
    size_t n = data.size();
    // Merge small consecutive batches to keep the per-batch overhead low for the consumer.
    if (!queue_.empty() && queue_.back().data.size() < kMergeBatchBelow &&
        queue_.back().data.size() + n <= kMaxMergedBatch) {
        auto& b = queue_.back().data;
        b.insert(b.end(), data.begin(), data.end());
    } else {
        queue_.push_back(Batch{std::move(data)});
    }
    queue_bytes_ += n;
    status_.queue_bytes = queue_bytes_;
    ++status_.batches_queued;
    cv_.notify_all();
}

void Connection::send_ping() {
    std::vector<uint8_t> m;
    proto::Writer w(m);
    size_t tok = w.begin_message(proto::Msg::Ping);
    w.u64(next_token_++);
    w.u64(monotonic_ns());
    w.end_message(tok);
    net::send_all(sock_of(socket_), m.data(), m.size(), opt_.send_timeout_ms);
}

bool Connection::do_connect() {
    if (!net_init()) {
        set_failed("socket initialisation failed");
        return false;
    }
    if (opt_.via_ssh) return connect_through_tunnel();
    in_addr addr{};
    const Lookup found = lookup_host(opt_.host, stop_, addr);
    if (found == Lookup::Stopped) return false;
    if (found == Lookup::Failed) {
        set_failed("cannot resolve host '" + opt_.host + "'");
        return false;
    }
    peer_addr_ = addr.s_addr;
    peer_loopback_ = (ntohl(addr.s_addr) >> 24) == 127;
    std::string err;
    net::socket_t s = connect_once(addr, opt_.port, opt_.connect_timeout_ms, stop_, &err);
    if (s == net::kInvalid) {
        if (!err.empty()) set_failed(err);
        return false;
    }
    net::set_nodelay(s);
    net::set_keepalive(s);
    socket_ = sock_val(s);
    return true;
}

bool Connection::reconnect() {
    {
        std::lock_guard lk(mu_);
        status_.state = ConnState::Connecting;
    }
    in_addr addr{};
    uint16_t port = opt_.port;
    if (opt_.via_ssh) {
        if (!tunnel_ || !tunnel_->running()) {
            set_failed("the ssh tunnel ended");
            return false;
        }
        inet_pton(AF_INET, "127.0.0.1", &addr);
        port = tunnel_local_port_;
    } else {
        addr.s_addr = peer_addr_;
    }
    std::string err;
    net::socket_t s = connect_once(addr, port, opt_.connect_timeout_ms, stop_, &err);
    if (s == net::kInvalid) {
        if (!err.empty()) set_failed(err);
        return false;
    }
    net::set_nodelay(s);
    net::set_keepalive(s);
    tunnel_peer_checked_ = false;
    socket_ = sock_val(s);
    return true;
}

bool Connection::check_tunnel_peer() {
    // ssh takes the local port only after the login, and the port was free before: until then another user's
    // process could listen there and would get the password or token meant for the producer. A process of this user
    // is the tunnel (or could read this process's memory anyway). Checked only before a password or token goes
    // through the tunnel: a connection that sends neither is not delayed or failed by it.
    tunnel_peer_checked_ = true;
    const net::PeerOwner owner = net::local_peer_owner(sock_of(socket_));
    if (owner == net::PeerOwner::Other) {
        set_failed("the ssh tunnel's local port " + std::to_string(tunnel_local_port_) +
                   " is answered by a process of another user, not by ssh");
        return false;
    }
    tunnel_unchecked_ = owner == net::PeerOwner::Unknown;
    if (tunnel_unchecked_) {
        std::lock_guard lk(mu_);
        log(endpoint() +
            ": which process serves the ssh tunnel's local port cannot be checked: a password or token "
            "is sent through it only when allowed explicitly");
    }
    return true;
}

bool Connection::connect_through_tunnel() {
    const uint16_t local_port = free_loopback_port();
    if (!local_port) {
        set_failed("no free local port for the ssh tunnel");
        return false;
    }
    tunnel_ = std::make_unique<detail::ChildProcess>();
    std::string err;
    if (!tunnel_->start(ssh_tunnel_argv(opt_.ssh, opt_.ssh_options, local_port, opt_.port), &err)) {
        tunnel_.reset();
        set_failed(err);
        return false;
    }
    {
        std::lock_guard lk(mu_);
        log(endpoint() + ": ssh tunnel starting (local port " + std::to_string(local_port) + ")");
    }
    in_addr loopback{};
    inet_pton(AF_INET, "127.0.0.1", &loopback);
    const int ready_ms = std::max(opt_.ssh_options.ready_timeout_ms, 1000);
    const uint64_t deadline = monotonic_ns() + uint64_t(ready_ms) * 1000000ull;
    // ssh listens on the local port once the login is through: try it until then. (A refused attempt returns at
    // once on Linux and after about 2 s on Windows, hence the short timeout.)
    for (;;) {
        net::socket_t s = connect_once(loopback, local_port, 250, stop_, &err);
        std::string out;
        int code = -1;
        const bool running = tunnel_->running(&code);
        tunnel_->read_output(out, tunnel_stderr_, 16u << 10);  // (also keeps its pipes empty during a long login)
        if (s != net::kInvalid && running) {
            net::set_nodelay(s);
            net::set_keepalive(s);
            tunnel_local_port_ = local_port;
            peer_loopback_ = true;  // (credentials travel inside ssh, once check_tunnel_peer() agrees)
            tunnel_peer_checked_ = false;
            socket_ = sock_val(s);
            return true;
        }
        // (A connection without our ssh running is not the tunnel: another program took that port meanwhile.)
        net::close_socket(s);
        if (stop_.load()) return false;
        if (!running) {
            set_failed(ssh_error_text(tunnel_stderr_, code));
            return false;
        }
        if (monotonic_ns() > deadline) {
            const std::string said = tunnel_message(0);
            set_failed("the ssh login took longer than " + std::to_string(ready_ms / 1000) + " s" +
                       (said.empty() ? "" : " (" + said + ")"));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

std::string Connection::tunnel_message(int wait_ms) {
    if (!tunnel_) return {};
    std::string out;
    const uint64_t until = monotonic_ns() + uint64_t(std::max(wait_ms, 0)) * 1000000ull;
    for (;;) {
        tunnel_->read_output(out, tunnel_stderr_, 16u << 10);
        out.clear();
        if (!ssh_last_message(tunnel_stderr_).empty() || monotonic_ns() >= until) break;
        tunnel_->wait_activity(20);
    }
    return ssh_last_message(tunnel_stderr_).empty() ? std::string() : ssh_error_text(tunnel_stderr_, -1);
}

void Connection::handle_message(uint8_t type, const uint8_t* p, size_t n) {
    switch (static_cast<proto::Msg>(type)) {
        case proto::Msg::Hello:
        case proto::Msg::ClockSync:
        case proto::Msg::HistoryEnd:
        case proto::Msg::Pong:
        case proto::Msg::Response:
        case proto::Msg::Error:
        case proto::Msg::Goodbye:
        case proto::Msg::AuthRequest: break;
        default: return;  // everything else only goes to the queue
    }
    struct H : DecodeHandler {
        Connection& c;
        explicit H(Connection& cc) : c(cc) {}
        void on_auth_request(const AuthRequestMsg& m) override {
            // (run() passes an AuthRequest here only when it is the connection's first message)
            std::memcpy(c.auth_nonce_, m.nonce, sizeof(c.auth_nonce_));
            c.auth_offered_ = m.offered;
            c.auth_requested_ = true;
            c.status_.auth.offered = m.offered;
        }
        void on_malformed(uint8_t type, const char*) override {
            if (type == static_cast<uint8_t>(proto::Msg::AuthRequest)) c.auth_malformed_ = true;
        }
        void on_hello(const HelloMsg& m) override {
            c.hello_seen_ = true;
            AuthStatus& a = c.status_.auth;
            if (c.auth_sent_ && a.outcome == AuthOutcome::Sent) {  // (sent on this connection)
                a.outcome = AuthOutcome::Accepted;
                c.log(c.endpoint() + ": authenticated (" + auth_method_name(a.used) + ")");
            } else if (!c.auth_requested_ && c.auth_explicit_) {
                c.log(c.endpoint() + ": the producer did not ask for authentication");
            }
            HelloInfo h;
            h.protocol_version = m.protocol_version;
            h.minor_revision = m.minor_revision;
            h.capabilities = m.capabilities;
            h.pid = m.pid;
            h.instance_id = m.instance_id;
            h.ns_per_tick = m.ns_per_tick;
            h.process_name = std::string(m.process_name);
            h.host_name = std::string(m.host_name);
            h.clock_domain_id = std::string(m.clock_domain_id);
            h.client_library = std::string(m.client_library);
            c.status_.hello = std::move(h);
            c.status_.have_hello = true;
        }
        void on_clock_sync(const ClockSyncMsg& m) override {
            c.status_.last_clock = ClockSample{m.ticks, m.monotonic_ns, m.realtime_ns};
            c.status_.have_clock = true;
        }
        void on_history_end() override {
            c.status_.history_done = true;
            c.ping_.history_done();
        }
        void on_pong(const PongMsg& m) override {
            uint64_t now = monotonic_ns();
            bool was_frozen = c.ping_.frozen();
            c.ping_.add(m.consumer_ns, now, m.monotonic_ns);
            c.status_.last_rtt_ns = now >= m.consumer_ns ? now - m.consumer_ns : 0;
            c.status_.last_clock = ClockSample{m.ticks, m.monotonic_ns, m.realtime_ns};
            c.status_.have_clock = true;
            if (!was_frozen && c.ping_.frozen()) {
                char buf[160];
                auto v = c.ping_.current();
                std::snprintf(buf, sizeof(buf), "%s: ping offset frozen at %lld ns (rtt %llu ns, %zu samples)",
                              c.endpoint().c_str(), static_cast<long long>(v.offset_ns),
                              static_cast<unsigned long long>(v.rtt_ns), c.ping_.count());
                c.log(buf);
            }
        }
        void on_response(const ResponseMsg& m) override {
            // Bounded: a producer may send Responses nobody asked for, and a consumer may never take them (svkt
            // capture). The oldest half goes when the limit is reached, far above what can be outstanding.
            if (c.responses_.size() >= kMaxResponses) {
                c.responses_.erase(c.responses_.begin(), c.responses_.begin() + kMaxResponses / 2);
                if (!c.responses_dropped_)
                    c.log(c.endpoint() + ": more than " + std::to_string(kMaxResponses) +
                          " responses not taken: the oldest are dropped");
                c.responses_dropped_ = true;
            }
            ResponseInfo r;
            r.request_id = m.request_id;
            r.status = static_cast<proto::ResponseStatus>(m.status);
            // The text too (a status line or a saved file's path): 4 KiB each, at most 4 MiB in all.
            r.message = std::string(m.message.substr(0, proto::Writer::utf8_truncate_len(m.message, kMaxResponseText)));
            c.responses_.push_back(std::move(r));
        }
        void on_error(const ErrorMsg& m) override {
            const std::string text(m.message);  // (UIs bound and sanitise it for display)
            AuthStatus& a = c.status_.auth;
            const auto code = static_cast<proto::ErrorCode>(m.code);
            c.error_seen_ = true;
            // The verdict on our AuthResponse comes before Hello; an authentication error after Hello is only an
            // error (no fallback in the middle of a stream).
            const bool verdict = c.auth_sent_ && !c.hello_seen_;
            if (code == proto::ErrorCode::AuthFailed && verdict) {
                // Another method left (automatic choice)? Then this connection ends and a new one tries it.
                uint8_t next = 0;
                for (const uint8_t cand : c.auth_order_)
                    if (!(c.auth_tried_ & (1u << cand))) {
                        next = cand;
                        break;
                    }
                if (next != 0) {
                    c.auth_retry_ = true;
                    c.log(c.endpoint() + ": authentication with " + auth_method_name(a.used) + " was refused; trying " +
                          auth_method_name(next));
                    return;
                }
                a.outcome = AuthOutcome::Refused;
                c.auth_end_ = true;
                c.status_.state = ConnState::Failed;
                c.status_.error = std::string("authentication failed (") + auth_method_name(a.used) + ")";
            } else if (code == proto::ErrorCode::AuthUnavailable && verdict) {
                a.outcome = AuthOutcome::Unavailable;
                c.auth_end_ = true;
                c.status_.state = ConnState::Failed;
                c.status_.error = "producer could not check the credentials" + (text.empty() ? "" : ": " + text);
            } else {
                const char* what = code == proto::ErrorCode::Busy              ? "producer busy"
                                   : code == proto::ErrorCode::VersionMismatch ? "version mismatch"
                                   : code == proto::ErrorCode::AuthRequired    ? "producer requires authentication"
                                   : code == proto::ErrorCode::AuthFailed      ? "authentication failed"
                                                                               : "producer error";
                // Busy is sent only after the credentials were accepted (PROTOCOL 3).
                if (code == proto::ErrorCode::Busy && verdict && a.outcome == AuthOutcome::Sent)
                    a.outcome = AuthOutcome::Accepted;
                c.status_.error = what + (text.empty() ? "" : ": " + text);
            }
            c.log(c.endpoint() + ": " + c.status_.error);
        }
        void on_goodbye() override {
            c.status_.goodbye = true;
            c.log(c.endpoint() + ": producer said goodbye");
        }
    } h(*this);
    std::lock_guard lk(mu_);
    decode_message(type, p, n, h);
}

void Connection::run() {
    try {
        run_session();
    } catch (const std::exception& e) {
        // (A bug or an exhausted resource fails this connection; it must not end the process.)
        net::close_socket(sock_of(socket_));
        socket_ = sock_val(net::kInvalid);
        set_failed(std::string("internal error: ") + e.what());
    }
    // The secrets are not needed any more (the Connection may be kept long after: a viewer's ended session), and the
    // tunnel's ssh ends with this thread, whichever way it ends (stop() and the destructor join it).
    auth::wipe(opt_.auth.password);
    auth::wipe(opt_.auth.token);
    key_.reset();  // (wipes the seed)
    thread_done_.store(true);
    cv_.notify_all();
    tunnel_.reset();
}

void Connection::run_session() {
    if (!do_connect()) {
        // Stopped while connecting (do_connect only reports real errors): do not stay "connecting" forever.
        std::lock_guard lk(mu_);
        if (status_.state != ConnState::Failed) status_.state = ConnState::Closed;
        return;
    }
    uint64_t bytes_total = 0;
    bool closed_by_peer = false;
    // One attempt per TCP connection: more only when a refused authentication leaves another method to try.
    while (run_attempt(bytes_total, closed_by_peer)) {
        closed_by_peer = false;
        if (stop_.load() || !reconnect()) break;
    }
    // A tunnel that closes before any data came through usually has a reason ssh states (nothing listens on that
    // port there): give it a moment to say so.
    const bool ended_itself = closed_by_peer || !stop_.load();
    const std::string ssh_said = tunnel_ && ended_itself ? tunnel_message(bytes_total == 0 ? 500 : 0) : std::string();
    {
        std::lock_guard lk(mu_);
        if (status_.state != ConnState::Failed && closed_by_peer && status_.auth.outcome == AuthOutcome::Sent &&
            status_.error.empty()) {
            // No Hello and no Error after our AuthResponse (the producer's answer may have been dropped).
            status_.state = ConnState::Failed;
            status_.error = "the connection was closed during authentication";
        }
        if (status_.state != ConnState::Failed) {
            status_.state = ConnState::Closed;
            if (closed_by_peer && !status_.goodbye && status_.error.empty())
                status_.error = ssh_said.empty() ? "connection closed by producer" : ssh_said;
        } else if (!ssh_said.empty()) {
            // Before any data, what ssh says is the cause and the socket error only its effect.
            if (bytes_total == 0) status_.error = ssh_said;
            else status_.error += " (" + ssh_said + ")";
        }
        log(endpoint() + ": connection " + conn_state_name(status_.state));
    }
}

bool Connection::run_attempt(uint64_t& bytes_total, bool& closed_by_peer) {
    net::socket_t s = sock_of(socket_);
    first_message_ = true;
    auth_requested_ = auth_malformed_ = auth_sent_ = auth_retry_ = auth_end_ = hello_seen_ = error_seen_ = false;
    {
        std::lock_guard lk(mu_);
        // Nothing is sent on this connection yet (a fallback's previous response is in `tried`).
        if (status_.auth.outcome == AuthOutcome::Sent) status_.auth.outcome = AuthOutcome::None;
        status_.state = ConnState::Handshake;
        status_.connected_at_ns = monotonic_ns();
        log("connected to " + endpoint());
    }
    std::vector<uint8_t> hdr;
    proto::write_stream_header(hdr, proto::Role::Consumer);
    if (!net::send_all(s, hdr.data(), hdr.size(), opt_.send_timeout_ms)) {
        set_failed("sending stream header failed");
        net::close_socket(s);
        socket_ = sock_val(net::kInvalid);
        return false;
    }

    MessageFramer framer(true);
    std::vector<uint8_t> rbuf(opt_.recv_chunk);
    int initial_left = std::max(opt_.initial_ping_count, 4);
    uint64_t next_ping = monotonic_ns();
    bool streaming = false;  // Hello arrived: pings and requests may be sent (PROTOCOL 3.3 consumer rule 1)
    bool role_checked = false;
    bool retry = false;
    bool waiting_for_space = false;
    uint64_t last_rx_ns = monotonic_ns();  // last inbound bytes (or end of a backpressure pause)
    const uint64_t idle_limit_ns = opt_.idle_timeout_ms > 0 ? uint64_t(opt_.idle_timeout_ms) * 1000000ull : 0;
    uint64_t next_tunnel_read = 0;

    while (!stop_.load()) {
        uint64_t now = monotonic_ns();
        if (tunnel_ && now >= next_tunnel_read) {
            // Keep ssh's output pipes empty (it would block on a full one); what it says is used when it fails.
            std::string out;
            tunnel_->read_output(out, tunnel_stderr_, 16u << 10);
            next_tunnel_read = now + 500000000ull;
            // Without its ssh this is not the tunnel any more (the socket usually ends first; this also covers a
            // local port that another program answers on).
            if (!tunnel_->running()) {
                set_failed("the ssh tunnel ended");
                break;
            }
        }
        if (idle_limit_ns && now - last_rx_ns > idle_limit_ns) {
            set_failed("no data from producer for " + std::to_string(opt_.idle_timeout_ms / 1000) +
                       " s (peer dead or network down)");
            break;
        }
        if (streaming && now >= next_ping) {
            send_ping();
            if (initial_left > 0) --initial_left;
            next_ping =
                now + uint64_t(initial_left > 0 ? opt_.initial_ping_spacing_ms : opt_.ping_interval_ms) * 1000000ull;
        }
        // Flush queued requests (only after Hello: PROTOCOL 3.3 consumer rule 1).
        std::vector<std::vector<uint8_t>> out;
        if (streaming) {
            std::lock_guard lk(mu_);
            out.swap(outgoing_);
        }
        for (auto& m : out) {
            if (!net::send_all(s, m.data(), m.size(), opt_.send_timeout_ms)) {
                set_failed("send failed: " + net::error_string(net::last_error()));
                stop_.store(true);
                break;
            }
        }
        if (stop_.load()) break;

        // Backpressure: while the queue is full do not read the socket (the producer then laps and reports
        // Dropped). Wait in short slices so pings and stop requests are still serviced.
        {
            std::unique_lock lk(mu_);
            if (queue_bytes_ >= opt_.max_queue_bytes) {
                if (!waiting_for_space) {
                    ++status_.backpressure_events;
                    waiting_for_space = true;
                }
                cv_.wait_for(lk, std::chrono::milliseconds(kPollSliceMs),
                             [&] { return stop_.load() || queue_bytes_ < opt_.max_queue_bytes; });
                last_rx_ns = monotonic_ns();  // we are not reading: the producer's silence is our own doing
                continue;
            }
            waiting_for_space = false;
        }

        int timeout = kPollSliceMs;
        if (streaming) {
            uint64_t now2 = monotonic_ns();
            int64_t until_ping = next_ping > now2 ? int64_t((next_ping - now2) / 1000000ull) : 0;
            timeout = static_cast<int>(std::min<int64_t>(timeout, until_ping));
        }
        net::pollfd_t pf{};
        pf.fd = s;
        pf.events = POLLIN;
        int pr = net::poll_fds(&pf, 1, timeout);
        if (pr < 0) {
            if (net::interrupted(net::last_error())) continue;
            set_failed("poll: " + net::error_string(net::last_error()));
            break;
        }
        if (pr == 0) continue;
#ifdef _WIN32
        int got = ::recv(s, reinterpret_cast<char*>(rbuf.data()), static_cast<int>(rbuf.size()), 0);
#else
        ssize_t got = ::recv(s, rbuf.data(), rbuf.size(), 0);
#endif
        if (got == 0) {
            closed_by_peer = true;
            break;
        }
        if (got < 0) {
            int e = net::last_error();
            if (net::would_block(e) || net::interrupted(e)) continue;
            set_failed("recv: " + net::error_string(e));
            break;
        }
        last_rx_ns = monotonic_ns();
        if (tunnel_ && bytes_total == 0) {
            // The producer answers, so the tunnel works: what ssh said until now (a server's banner, warnings) is
            // not the cause of a later end. (Before any data it may be: "open failed" when nothing listens there.)
            std::string ssh_out;
            tunnel_->read_output(ssh_out, tunnel_stderr_, 16u << 10);
            tunnel_stderr_.clear();
        }
        bytes_total += static_cast<uint64_t>(got);
        framer.feed(rbuf.data(), static_cast<size_t>(got));
        std::vector<uint8_t> batch;
        FramedMessage m;
        uint64_t msgs = 0;
        while (framer.next(m)) {
            ++msgs;
            const bool first = first_message_;
            first_message_ = false;
            if (m.type == static_cast<uint8_t>(proto::Msg::AuthRequest)) {
                // Only the first message counts (consumer rule 3); never part of the trace.
                if (first) handle_message(m.type, m.payload.data(), m.payload.size());
                continue;
            }
            handle_message(m.type, m.payload.data(), m.payload.size());
            if (auth_retry_) break;  // (the refusal is consumed by the fallback; nothing else follows it)
            batch.insert(batch.end(), m.raw.begin(), m.raw.end());
        }
        if (framer.header_done() && !role_checked && framer.state() == MessageFramer::State::Ok) {
            if (framer.peer_role() != static_cast<uint16_t>(proto::Role::Producer)) {
                set_failed("peer is not an SVKT producer");
                break;
            }
            role_checked = true;
        }
        if (hello_seen_ && !streaming) {
            streaming = true;
            std::lock_guard lk(mu_);
            status_.state = ConnState::Streaming;
        }
        {
            std::lock_guard lk(mu_);
            status_.bytes_received += static_cast<uint64_t>(got);
            status_.messages_received += msgs;
        }
        if (!batch.empty()) push_batch(std::move(batch));
        if (auth_retry_) {
            retry = true;
            break;
        }
        if (auth_end_) break;  // (state and error set by the Error)
        if (auth_malformed_) {
            set_failed("malformed authentication request from the producer");
            break;
        }
        // (Not when an Error came with it: e.g. the producer's authentication timeout after a long pause here.)
        if (auth_requested_ && !auth_sent_ && !hello_seen_ && !error_seen_) {
            if (!answer_auth_request()) break;
        }
        if (framer.state() == MessageFramer::State::VersionMismatch) {
            std::vector<uint8_t> em;
            proto::Writer w(em);
            size_t tok = w.begin_message(proto::Msg::Error);
            w.u32(static_cast<uint32_t>(proto::ErrorCode::VersionMismatch));
            w.str("consumer supports protocol version 1 only");
            w.end_message(tok);
            net::send_all(s, em.data(), em.size(), 1000);
            set_failed("protocol version mismatch (producer version " + std::to_string(framer.peer_version()) + ")");
            break;
        }
        if (framer.state() == MessageFramer::State::BadHeader) {
            set_failed("bad stream header (not an SVKT producer)");
            break;
        }
        if (framer.state() == MessageFramer::State::BadFrame) {
            set_failed("corrupt message frame from producer");
            break;
        }
    }

    if (stop_.load() && send_bye_.load() && streaming) {
        std::vector<uint8_t> m;
        proto::Writer w(m);
        size_t tok = w.begin_message(proto::Msg::Bye);
        w.end_message(tok);
        net::send_all(s, m.data(), m.size(), 500);
        if (tunnel_) {
            // Through a tunnel the Bye has only reached ssh so far, and ending ssh now could lose it. Close this
            // direction and wait (briefly) until the producer's end has closed too: then everything went through.
            ::shutdown(s, 1);  // SD_SEND / SHUT_WR
            const uint64_t until = monotonic_ns() + 500000000ull;
            while (monotonic_ns() < until) {
                net::pollfd_t pf{};
                pf.fd = s;
                pf.events = POLLIN;
                if (net::poll_fds(&pf, 1, kPollSliceMs) <= 0) continue;
#ifdef _WIN32
                const int got = ::recv(s, reinterpret_cast<char*>(rbuf.data()), static_cast<int>(rbuf.size()), 0);
#else
                const ssize_t got = ::recv(s, rbuf.data(), rbuf.size(), 0);
#endif
                if (got <= 0) break;  // (data still arriving is no longer wanted)
            }
        }
    }
    net::close_socket(s);
    socket_ = sock_val(net::kInvalid);
    return retry && !stop_.load();
}

std::vector<uint8_t> Connection::auth_candidates(uint32_t offered, bool& cleartext_blocked, std::string& fatal_error) {
    const AuthOptions& a = opt_.auth;
    const auto pw = static_cast<uint8_t>(proto::AuthMethod::Password);
    const auto tok = static_cast<uint8_t>(proto::AuthMethod::Token);
    const auto key = static_cast<uint8_t>(proto::AuthMethod::Ed25519);
    std::vector<uint8_t> order;
    if (a.method != 0) order = {a.method};
    else order = {key, tok, pw};
    // (An exception from the loader, which does not throw for any path but may run out of memory, fails the
    // connection instead of ending the process: nothing catches on this thread.)
    const auto load = [](const std::string& path, KeyPair& k, std::string& err) {
        try {
            return load_private_key(path, k, &err);
        } catch (const std::exception& e) {
            err = "key file " + path + " cannot be read (" + e.what() + ")";
            return false;
        }
    };
    std::vector<uint8_t> out;
    for (const uint8_t m : order) {
        if (m >= 32 || !(offered & (1u << m))) continue;
        if (m == key) {
            if (!key_looked_up_) {
                key_looked_up_ = true;
                KeyPair k;
                std::string err;
                if (!a.key_file.empty()) {
                    if (!load(a.key_file, k, err)) {
                        fatal_error = err;  // explicit: a file that cannot be loaded is an error
                        return {};
                    }
                    key_ = std::move(k);
                } else if (a.use_default_keys) {
                    const std::string path = default_key_path();
                    if (!path.empty() && load(path, k, err)) {
                        key_ = std::move(k);
                        key_automatic_ = true;
                    } else if (!path.empty()) {
                        std::lock_guard lk(mu_);
                        log(endpoint() + ": default key not used: " + err);
                    }
                }
            }
            if (key_ && !key_unusable_) out.push_back(m);
        } else if (m == tok || m == pw) {
            if ((m == tok ? a.token : a.password).empty()) continue;
            if (!peer_loopback_ && !a.allow_cleartext_network) {
                cleartext_blocked = true;
                continue;
            }
            out.push_back(m);
        }
    }
    return out;
}

bool Connection::answer_auth_request() {
    const AuthOptions& a = opt_.auth;
    bool cleartext_blocked = false;
    std::string fatal;
    auth_order_ = auth_candidates(auth_offered_, cleartext_blocked, fatal);
    // unusable: a credential that was set cannot be used (AuthStatus::credential_unusable).
    const auto fail_locally = [&](const std::string& why, bool unusable) {
        {
            std::lock_guard lk(mu_);
            status_.auth.outcome = AuthOutcome::NoCredentials;
            status_.auth.cleartext_blocked = cleartext_blocked;
            status_.auth.credential_unusable = unusable;
        }
        set_failed(why);
        return false;
    };
    if (!fatal.empty()) return fail_locally(fatal, true);
    for (;;) {
        uint8_t m = 0;
        for (const uint8_t cand : auth_order_)
            if (!(auth_tried_ & (1u << cand))) {
                m = cand;
                break;
            }
        if (m == 0) {
            if (cleartext_blocked) {
                const bool tok = !a.token.empty() && (auth_offered_ & (1u << uint8_t(proto::AuthMethod::Token)));
                const std::string what = tok ? "token" : "password";
                if (tunnel_unchecked_)
                    return fail_locally("not sending a " + what +
                                            " through the ssh tunnel: which process serves its local port cannot be "
                                            "checked on this system (allow it explicitly)",
                                        false);
                return fail_locally("not sending a " + what + " unencrypted to " + opt_.host +
                                        ": use an ssh:// endpoint, or allow it explicitly",
                                    false);
            }
            const std::string offered = auth_methods_text(auth_offered_);
            return fail_locally("the producer requires authentication (" +
                                    (offered.empty() ? std::string("no method this consumer knows") : offered) +
                                    "); no credentials for it are set",
                                false);
        }
        const bool secret = m == static_cast<uint8_t>(proto::AuthMethod::Token) ||
                            m == static_cast<uint8_t>(proto::AuthMethod::Password);
        if (secret && opt_.via_ssh && !tunnel_peer_checked_) {
            if (!check_tunnel_peer()) return false;  // (another user's process: failed)
            if (tunnel_unchecked_ && !a.allow_cleartext_network) {
                // Then it counts as a network peer: neither the token nor the password goes there.
                cleartext_blocked = true;
                std::erase_if(auth_order_, [](uint8_t c) {
                    return c == static_cast<uint8_t>(proto::AuthMethod::Token) ||
                           c == static_cast<uint8_t>(proto::AuthMethod::Password);
                });
                continue;
            }
        }
        std::vector<uint8_t> msg;
        struct WipeMsg {
            std::vector<uint8_t>& v;
            ~WipeMsg() { auth::wipe(v.data(), v.size()); }
        } wipe_msg{msg};
        msg.reserve(512);
        proto::Writer w(msg);
        const size_t tok = w.begin_message(proto::Msg::AuthResponse);
        w.u8(m);
        const auto check = [&](const std::string& v, size_t max, const char* what) -> std::string {
            if (v.size() > max)
                return std::string("the ") + what + " is longer than " + std::to_string(max) + " bytes: not sent";
            if (!auth::valid_utf8(v)) return std::string("the ") + what + " is not valid UTF-8: not sent";
            return {};
        };
        if (m == static_cast<uint8_t>(proto::AuthMethod::Ed25519)) {
            uint8_t consumer_nonce[32];
            if (auth::random_bytes(consumer_nonce, sizeof(consumer_nonce)) != auth::Rng::Ok) {
                key_unusable_ = true;  // (and the next candidate is taken)
                auth_order_.erase(std::find(auth_order_.begin(), auth_order_.end(), m));
                std::lock_guard lk(mu_);
                log(endpoint() + ": no random source for the key method: not used");
                continue;
            }
            const std::array<uint8_t, 84> sm = auth::signed_message(auth_nonce_, consumer_nonce);
            auth::Sig64 sig{};
            auth::ed25519_sign(key_->seed, sm.data(), sm.size(), sig);
            w.bytes(key_->public_key.data(), key_->public_key.size());
            w.bytes(consumer_nonce, sizeof(consumer_nonce));
            w.bytes(sig.data(), sig.size());
        } else if (m == static_cast<uint8_t>(proto::AuthMethod::Token)) {
            if (std::string e = check(a.token, proto::kMaxAuthTokenBytes, "token"); !e.empty())
                return fail_locally(e, true);
            w.str(a.token);
        } else {
            if (std::string e = check(a.username, proto::kMaxAuthUserBytes, "user name"); !e.empty())
                return fail_locally(e, true);
            if (std::string e = check(a.password, proto::kMaxAuthPasswordBytes, "password"); !e.empty())
                return fail_locally(e, true);
            w.str(a.username);
            w.str(a.password);
        }
        w.end_message(tok);
        auth_tried_ |= 1u << m;
        auth_sent_ = true;
        {
            std::lock_guard lk(mu_);
            AuthStatus& st = status_.auth;
            st.outcome = AuthOutcome::Sent;
            st.used = m;
            st.tried = auth_tried_;
            st.automatic = m == static_cast<uint8_t>(proto::AuthMethod::Ed25519) && key_automatic_;
            st.cleartext_blocked = cleartext_blocked;
        }
        if (!net::send_all(sock_of(socket_), msg.data(), msg.size(), opt_.send_timeout_ms)) {
            set_failed("send failed: " + net::error_string(net::last_error()));
            return false;
        }
        return true;
    }
}

Alignment compute_live_alignment(const ConnectionStatus& st) {
    Alignment a;
    if (st.have_hello && st.have_clock) {
        const int64_t prod_rt =
            sat_sub(static_cast<int64_t>(st.last_clock.realtime_ns), static_cast<int64_t>(st.last_clock.monotonic_ns));
        int64_t local_rt = local_realtime_offset_ns();
        if (same_clock_domain(st.hello.clock_domain_id, prod_rt, local_clock_domain_id(), local_rt)) {
            a.method = proto::AlignMethod::SameDomain;
            a.offset_ns = 0;
            a.approximate = false;
            a.final = true;
            return a;
        }
        if (st.offset_valid) {
            a.method = proto::AlignMethod::Ping;
            a.offset_ns = st.offset_ns;
            a.rtt_ns = st.rtt_ns;
            a.approximate = !st.offset_frozen;
            a.final = st.offset_frozen;
            return a;
        }
        a.method = proto::AlignMethod::Realtime;
        a.offset_ns = realtime_alignment_offset(prod_rt, local_rt);
        a.approximate = true;
        return a;
    }
    if (st.offset_valid) {
        a.method = proto::AlignMethod::Ping;
        a.offset_ns = st.offset_ns;
        a.rtt_ns = st.rtt_ns;
        a.approximate = !st.offset_frozen;
        a.final = st.offset_frozen;
    }
    return a;
}

}  // namespace svkt::reader
