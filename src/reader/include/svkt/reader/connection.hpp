// SVKT reader: live TCP connection to one producer (PROTOCOL 3, 6).
//
// Threading model:
//   * One network thread per Connection: connects, performs the handshake, reads the socket, frames messages,
//     sends Pings (heartbeat + offset estimation) and any queued requests (SaveRequest, SetStreamLevel, Bye).
//   * Received messages are handed over as Batches (byte buffers holding complete framed wire messages) through a
//     bounded queue. When the queue is full the network thread stops reading the socket, so TCP backpressure makes
//     the producer fall behind and report Dropped (the intended overload path). Pings keep flowing meanwhile.
//   * Any thread may call the public methods (they are internally synchronised). The model consumes batches on
//     its own (UI) thread via pop().
//   * The network thread itself peeks at a few small messages (Hello, ClockSync, HistoryEnd, Pong, Response,
//     Error, Goodbye) to maintain status() - all of them are still delivered in the batches as well.
//   * Authentication (PROTOCOL 3.3): the consumer sends nothing after its stream header until the producer's first
//     message. If that is an AuthRequest, the network thread answers it with one AuthResponse (AuthOptions,
//     auth.hpp), and after a refusal reconnects once per remaining method. The state stays Handshake until Hello
//     arrives; pings and requests start with Hello. AuthRequest is never put into a batch; status().auth says how
//     the authentication went.
#pragma once

#include <svkt/protocol.hpp>
#include <svkt/reader/auth.hpp>
#include <svkt/reader/clock.hpp>
#include <svkt/reader/ssh.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace svkt::reader {

namespace detail {
class ChildProcess;
}

struct ConnectionOptions {
    std::string host = "127.0.0.1";
    uint16_t port = proto::kDefaultPort;
    // Through an ssh tunnel (ssh.hpp): the connection's thread runs `ssh -N -L <free local port>:127.0.0.1:<port>`
    // to `ssh`, connects to that local port once the login is through, and ends ssh when the connection ends.
    // `port` is then the producer's port on that machine (where producers listen on loopback); `host` is not used.
    // That local port is free when ssh starts, and another user of this machine could listen on it during the login.
    // Before a password or token goes through the tunnel, the connection checks who answers there (Linux:
    // /proc/net/tcp; Windows: the TCP table's owning process): a process of another user fails the connection, and
    // where that cannot be found out the tunnel counts as a network peer (AuthOptions::allow_cleartext_network).
    // A connection that sends neither (no authentication, the key method) is not checked.
    bool via_ssh = false;
    SshTarget ssh;
    SshOptions ssh_options;
    size_t max_queue_bytes = 128u << 20;  // backpressure threshold for undelivered batches
    size_t recv_chunk = 1u << 20;         // bytes per recv() call
    int connect_timeout_ms = 3000;
    int ping_interval_ms = 1000;  // PROTOCOL: <= 2000; 1000 recommended
    int initial_ping_count = 4;   // fast pings right after the handshake (>= 4 per PROTOCOL 2.3)
    int initial_ping_spacing_ms = 20;
    int send_timeout_ms = 5000;  // give up on a send that makes no progress for this long
    // Fail the connection when the producer sent nothing for this long while we were reading (producers send a
    // ClockSync at least once per second and answer every Ping, PROTOCOL 2.2 / 3). Time spent not reading because
    // our own queue is full (backpressure) does not count. <= 0 disables the check.
    int idle_timeout_ms = 15000;
    // Credentials for a producer that requires authentication (auth.hpp). Never part of endpoint().
    AuthOptions auth;
};

// Parses "host", "host:port", "[v6]:port" is not supported (IPv4 only). Returns false on syntax error.
bool parse_host_port(const std::string& s, std::string& host, uint16_t& port,
                     uint16_t default_port = proto::kDefaultPort);
// An endpoint as the user writes it, into o (its other fields are kept): "host[:port]", or through an ssh tunnel
// "ssh://[user@]host[:port]" (port: the producer's on that machine in both forms, default 47474). False and *err on
// a syntax error.
bool parse_endpoint(const std::string& s, ConnectionOptions& o, std::string* err = nullptr);

struct HelloInfo {
    uint16_t protocol_version = 0;
    uint32_t minor_revision = 0;
    uint64_t capabilities = 0;
    uint32_t pid = 0;
    uint64_t instance_id = 0;
    double ns_per_tick = 1.0;
    std::string process_name, host_name, clock_domain_id, client_library;
};

struct ResponseInfo {
    uint32_t request_id = 0;
    proto::ResponseStatus status = proto::ResponseStatus::Ok;
    std::string message;
};

enum class ConnState : uint8_t { Idle, Connecting, Handshake, Streaming, Closed, Failed };
const char* conn_state_name(ConnState s);

// How the authentication of a connection went (PROTOCOL 3.3). UIs decide by this, never by the error text.
enum class AuthOutcome : uint8_t {
    None,           // the producer did not ask (yet)
    Sent,           // AuthResponse sent, no answer yet
    Accepted,       // Hello arrived after our AuthResponse
    NoCredentials,  // the producer asked; nothing usable for any method it offers (nothing was sent)
    Refused,        // Error{AuthFailed} for the last method tried
    Unavailable,    // Error{AuthUnavailable}: throttled or not checked in time; try again later
};
struct AuthStatus {
    AuthOutcome outcome = AuthOutcome::None;
    uint32_t offered = 0;            // bit m set = the producer offered method id m, 1 <= m <= 31 (0 = it did not ask)
    uint8_t used = 0;                // method id of the last AuthResponse sent (0 = none)
    uint32_t tried = 0;              // bit m = a response with method m was sent on some attempt
    bool automatic = false;          // the last response used the default key file, not a credential the user set
    bool cleartext_blocked = false;  // a password / token was set but not sent: non-loopback peer (PROTOCOL 3.3)
    // NoCredentials because a credential that was set cannot be used (an explicit key file that does not load, a
    // value beyond the protocol's limits or not valid UTF-8): ConnectionStatus::error says which.
    bool credential_unusable = false;
};

struct ConnectionStatus {
    ConnState state = ConnState::Idle;
    std::string error;  // set when Failed (or on a non-fatal producer Error message)
    bool have_hello = false;
    HelloInfo hello;
    bool history_done = false;
    bool goodbye = false;  // producer announced shutdown
    bool have_clock = false;
    ClockSample last_clock;  // most recent ClockSync / Pong sample
    uint64_t bytes_received = 0;
    uint64_t messages_received = 0;
    uint64_t batches_queued = 0;
    size_t queue_bytes = 0;
    size_t queue_capacity = 0;
    uint64_t backpressure_events = 0;  // times the reader paused because the queue was full
    // Ping/Pong offset estimate (producer_mono - consumer_mono).
    size_t pongs = 0;
    bool offset_valid = false;
    bool offset_frozen = false;
    int64_t offset_ns = 0;
    uint64_t rtt_ns = 0;
    uint64_t last_rtt_ns = 0;
    bool refinement_available = false;
    uint64_t connected_at_ns = 0;  // consumer monotonic
    AuthStatus auth;
};

// A batch of complete framed wire messages in arrival order.
struct Batch {
    std::vector<uint8_t> data;
};

class Connection {
public:
    explicit Connection(ConnectionOptions opt);
    ~Connection();  // stops (sending Bye) and joins
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Starts the network thread (connect happens asynchronously). Returns false if already started.
    bool start();
    // Requests shutdown. If send_bye, a Bye is sent before closing. Joins the thread: its waits look at the request
    // every 20 ms, also while a host name is looked up (that runs on a helper thread, which is abandoned).
    void stop(bool send_bye = true);

    // Non-blocking: moves the oldest batch into out. Returns false if the queue is empty.
    bool pop(Batch& out);
    // Blocks up to timeout_ms for a batch.
    bool pop_wait(Batch& out, int timeout_ms);
    // True when the network thread has ended (Closed/Failed) and every batch has been popped.
    bool finished() const;

    ConnectionStatus status() const;
    // (Its auth.password and auth.token are wiped by the network thread when the session ends: do not read them.)
    const ConnectionOptions& options() const { return opt_; }
    // As parse_endpoint reads it: "host:port" or "ssh://[user@]host:port".
    std::string endpoint() const {
        return (opt_.via_ssh ? opt_.ssh.url() : opt_.host) + ":" + std::to_string(opt_.port);
    }

    // Requests (sent by the network thread). Return false if the producer does not advertise the capability
    // (or the connection is not streaming yet).
    bool save_request(proto::SaveFormat format, const std::string& tag, uint32_t* request_id = nullptr);
    bool set_stream_level(uint8_t level);
    // Responses received so far (removed from the connection). At most 1024 are kept: beyond that the oldest half is
    // dropped (logged once).
    std::vector<ResponseInfo> take_responses();
    // Applies an offered Ping refinement (explicit, logged step - PROTOCOL 2.3). Returns true if applied.
    bool apply_offset_refinement();
    // Human-readable log lines (connection events, alignment steps). Removed from the connection.
    std::vector<std::string> take_log();

private:
    // The network thread: run_session(), then (also after an exception, which fails the connection) the secrets are
    // wiped, the tunnel's ssh ends and thread_done_ is set.
    void run();
    void run_session();
    // Checks who serves the local end of this tunnel connection, right before a password or token would go through
    // it (never for a connection that sends neither): false (failed) when it is another user's process; sets
    // tunnel_unchecked_ when it cannot be found out.
    bool check_tunnel_peer();
    // One TCP connection from the stream header to the close. True: reconnect to try another authentication
    // method. bytes_total and closed_by_peer describe the last attempt's data for run()'s final status.
    bool run_attempt(uint64_t& bytes_total, bool& closed_by_peer);
    bool do_connect();
    bool connect_through_tunnel();
    // A new TCP connection to the same address (through the same tunnel) for an authentication fallback.
    bool reconnect();
    // What the tunnel's ssh has said so far that explains a failure ("" if nothing).
    std::string tunnel_message(int wait_ms);
    void handle_message(uint8_t type, const uint8_t* p, size_t n);
    // Answers the AuthRequest of this connection (network thread, mu_ not held). False: the connection failed.
    bool answer_auth_request();
    // The methods this consumer can answer the offered set with, in the order it tries them, without those tried on
    // an earlier attempt. May load the key file (fatal_error set when an explicit one does not load).
    std::vector<uint8_t> auth_candidates(uint32_t offered, bool& cleartext_blocked, std::string& fatal_error);
    void queue_outgoing(std::vector<uint8_t> msg);
    void send_ping();
    void push_batch(std::vector<uint8_t>&& data);
    void set_failed(const std::string& err);
    void log(std::string line);

    ConnectionOptions opt_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> send_bye_{true};
    std::atomic<bool> started_{false};
    std::atomic<bool> thread_done_{false};

    mutable std::mutex mu_;       // guards everything below
    std::condition_variable cv_;  // signalled on pop (space) and push (data)
    std::deque<Batch> queue_;
    size_t queue_bytes_ = 0;
    std::vector<std::vector<uint8_t>> outgoing_;
    std::vector<ResponseInfo> responses_;
    bool responses_dropped_ = false;  // (logged once)
    std::vector<std::string> log_;
    ConnectionStatus status_;
    PingEstimator ping_;
    uint32_t next_request_id_ = 1;

    // network-thread only
    uint64_t socket_ = ~0ull;  // net::socket_t stored as integer to keep winsock out of this header
    uint64_t next_token_ = 1;
    std::unique_ptr<detail::ChildProcess> tunnel_;  // the ssh of a via_ssh connection, while it is needed
    std::string tunnel_stderr_;
    uint16_t tunnel_local_port_ = 0;
    uint32_t peer_addr_ = 0;  // the resolved IPv4 address (network byte order) of a direct connection
    // 127.0.0.0/8, or through a tunnel (whose local port must then be served by a process of this user before a
    // password or token goes there: check_tunnel_peer)
    bool peer_loopback_ = true;
    bool tunnel_peer_checked_ = false;  // check_tunnel_peer() ran for this TCP connection
    bool tunnel_unchecked_ = false;     // through a tunnel whose local port's process could not be checked
    // Authentication, per TCP connection (decoder callbacks set them under mu_; read on the network thread).
    bool first_message_ = true;    // the next message is this connection's first
    bool auth_requested_ = false;  // the first message was an AuthRequest: answer it
    bool auth_malformed_ = false;  // the first message was an AuthRequest that could not be decoded
    bool auth_sent_ = false;       // this connection sent an AuthResponse
    bool auth_retry_ = false;      // Error{AuthFailed} before Hello and another method is left: reconnect
    bool auth_end_ = false;        // Error{AuthFailed / AuthUnavailable} for our response: the connection failed
    bool hello_seen_ = false;      // Hello arrived on this connection
    bool error_seen_ = false;      // an Error arrived on this connection (an AuthRequest with it is not answered)
    uint8_t auth_nonce_[32] = {};  // the producer's nonce
    uint32_t auth_offered_ = 0;
    // Authentication, across reconnects (network thread only).
    bool auth_explicit_ = false;       // credentials were set (not only use_default_keys)
    std::vector<uint8_t> auth_order_;  // candidates of the last AuthRequest, in the order they are tried
    uint32_t auth_tried_ = 0;
    bool key_looked_up_ = false;  // key_file / the default key was loaded (or tried)
    bool key_unusable_ = false;   // no consumer nonce could be drawn
    bool key_automatic_ = false;  // key_ is the default key file
    std::optional<KeyPair> key_;
};

// Alignment of a live stream relative to the consumer's monotonic clock (PROTOCOL 2.3):
// same clock domain -> 0; else frozen/provisional Ping estimate; else realtime fallback.
Alignment compute_live_alignment(const ConnectionStatus& st);

}  // namespace svkt::reader
