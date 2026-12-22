// Minimal cross-platform socket layer used by the streaming server, discovery and the tests'
// consumer (Winsock2 on Windows, BSD sockets on Linux). IPv4 only (PROTOCOL 3/7).
//
// All sockets are created non-inheritable (CLOEXEC / WSA_FLAG_NO_HANDLE_INHERIT) so child
// processes spawned by the application never hold the producer's listening port (the files the
// library writes, saves and the registry file, are opened non-inheritable too).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace svkt::detail::net {

#if defined(_WIN32)
using sock_t = uintptr_t;
inline constexpr sock_t kInvalidSocket = ~static_cast<uintptr_t>(0);
#else
using sock_t = int;
inline constexpr sock_t kInvalidSocket = -1;
#endif

// Initializes the socket library once per process (WSAStartup on Windows). Thread-safe.
bool startup() noexcept;

// Owning socket handle (closed on destruction).
class Socket {
public:
    Socket() = default;
    explicit Socket(sock_t s) noexcept : s_(s) {}
    ~Socket() { close(); }
    Socket(Socket&& o) noexcept : s_(o.s_) { o.s_ = kInvalidSocket; }
    Socket& operator=(Socket&& o) noexcept {
        if (this != &o) {
            close();
            s_ = o.s_;
            o.s_ = kInvalidSocket;
        }
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    sock_t get() const noexcept { return s_; }
    bool valid() const noexcept { return s_ != kInvalidSocket; }
    void close() noexcept;
    sock_t release() noexcept {
        sock_t s = s_;
        s_ = kInvalidSocket;
        return s;
    }

private:
    sock_t s_ = kInvalidSocket;
};

// IPv4 address in host byte order.
struct Addr4 {
    uint32_t ip = 0;
    uint16_t port = 0;
};
// Parses a dotted IPv4 address ("" and "0.0.0.0" = any, 0). Returns false if invalid.
bool parse_ipv4(const std::string& s, uint32_t& ip_host_order) noexcept;
std::string ipv4_to_string(uint32_t ip_host_order);
inline bool is_loopback(uint32_t ip_host_order) noexcept { return (ip_host_order >> 24) == 127; }

// Listening TCP socket bound to addr, trying port, port+1, ... port+range-1 (port 0: one
// ephemeral attempt). Windows: SO_EXCLUSIVEADDRUSE (never SO_REUSEADDR); Linux: SO_REUSEADDR.
// The socket is non-blocking. On success *bound_port receives the actual port. "0.0.0.0" listens on
// every interface; an empty addr is refused (it is not taken as "any").
bool listen_tcp(const std::string& addr, uint16_t port, uint16_t range, Socket& out, uint16_t* bound_port,
                std::string* err);

// Accepts one pending connection (non-blocking listener). The accepted socket is non-blocking.
enum class AcceptResult {
    Accepted,
    None,       // nothing pending
    Transient,  // a pending connection failed (reset/aborted before accept, network error): try again later
    Exhausted,  // out of descriptors/buffers (EMFILE, ENFILE, ENOBUFS, ENOMEM): the connection stays
                // pending and the listener stays readable, so the caller must back off
};
AcceptResult accept_conn(const Socket& listener, Socket& out, Addr4* peer) noexcept;

#if !defined(_WIN32)
// Child side of fork() (CLOEXEC works only at exec): closes the child's copies of every socket that listen_tcp(),
// accept_conn() and open_multicast_sender() returned and that is still open, so the child does not keep the
// producer's port listening and its connections open after the parent closed them. Only close(): no shutdown(), which
// would end the parent's connections. Async-signal-safe. The Socket objects in the child keep their stale numbers:
// they must not be used or destroyed there.
void close_producer_sockets_after_fork() noexcept;
#endif

bool set_nonblocking(sock_t s, bool on) noexcept;
// TCP_NODELAY, SO_KEEPALIVE (+ short keepalive timers where supported), larger send buffer.
void tune_stream(sock_t s, int sndbuf_bytes) noexcept;

// Non-blocking I/O. Returns > 0 bytes transferred, 0 = would block, -1 = closed or error.
long send_some(sock_t s, const void* p, size_t n) noexcept;
long recv_some(sock_t s, void* p, size_t n) noexcept;
// Shuts down the sending direction (FIN after pending data).
void shutdown_send(sock_t s) noexcept;

struct PollItem {
    sock_t fd = kInvalidSocket;
    bool want_read = false;
    bool want_write = false;
    bool readable = false;  // includes hang-up/error (a read then reports it)
    bool writable = false;
};
// Waits until one of the items is ready or timeout_ms elapses. Returns the number of ready
// items (0 on timeout), -1 on error (the caller should back off).
int poll_items(PollItem* items, size_t n, int timeout_ms) noexcept;

// Blocking connect with a timeout (used by tests/tools); the returned socket is blocking.
bool connect_tcp(const std::string& host_ipv4, uint16_t port, Socket& out, int timeout_ms) noexcept;
// Blocking helpers for tests: send everything / receive with a timeout (returns bytes read,
// 0 on timeout, -1 on close/error).
bool send_all(sock_t s, const void* p, size_t n) noexcept;
long recv_timeout(sock_t s, void* p, size_t n, int timeout_ms) noexcept;

// UDP socket for multicast announcements (TTL 1, loopback delivery on).
bool open_multicast_sender(Socket& out) noexcept;
// Selects the outgoing interface (IPv4 address, host order) for subsequent sends.
bool set_multicast_interface(sock_t s, uint32_t iface_ip) noexcept;
bool send_to(sock_t s, const void* p, size_t n, uint32_t ip, uint16_t port) noexcept;
// UDP socket receiving `group`:`port` on interface iface_ip (address reuse; Linux binds the group
// address, Windows the interface address). Non-blocking. Used by tests/tools.
bool open_multicast_receiver(uint32_t group, uint16_t port, uint32_t iface_ip, Socket& out) noexcept;
// IPv4 addresses (host order) of every up, multicast-capable interface (may include loopback).
std::vector<uint32_t> multicast_interfaces();

}  // namespace svkt::detail::net
