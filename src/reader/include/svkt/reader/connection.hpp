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
#pragma once

#include <svkt/protocol.hpp>
#include <svkt/reader/clock.hpp>
#include <svkt/reader/ssh.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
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
    void run();
    bool do_connect();
    bool connect_through_tunnel();
    // What the tunnel's ssh has said so far that explains a failure ("" if nothing).
    std::string tunnel_message(int wait_ms);
    void handle_message(uint8_t type, const uint8_t* p, size_t n);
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
};

// Alignment of a live stream relative to the consumer's monotonic clock (PROTOCOL 2.3):
// same clock domain -> 0; else frozen/provisional Ping estimate; else realtime fallback.
Alignment compute_live_alignment(const ConnectionStatus& st);

}  // namespace svkt::reader
