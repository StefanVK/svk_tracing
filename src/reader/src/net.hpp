// Internal socket helpers (not installed). Thin portability layer over BSD sockets / Winsock.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace svkt::reader::net {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalid = INVALID_SOCKET;
inline int last_error() { return WSAGetLastError(); }
inline bool would_block(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
inline bool interrupted(int e) { return e == WSAEINTR; }
inline void close_socket(socket_t s) {
    if (s != kInvalid) closesocket(s);
}
using pollfd_t = WSAPOLLFD;
inline int poll_fds(pollfd_t* f, unsigned n, int timeout_ms) { return WSAPoll(f, n, timeout_ms); }
#else
using socket_t = int;
inline constexpr socket_t kInvalid = -1;
inline int last_error() { return errno; }
inline bool would_block(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS; }
inline bool interrupted(int e) { return e == EINTR; }
inline void close_socket(socket_t s) {
    if (s != kInvalid) ::close(s);
}
using pollfd_t = struct pollfd;
inline int poll_fds(pollfd_t* f, unsigned n, int timeout_ms) { return ::poll(f, n, timeout_ms); }
#endif

bool set_nonblocking(socket_t s, bool on);
void set_nodelay(socket_t s);
void set_keepalive(socket_t s);
// Resolves host (name or dotted quad) to an IPv4 address. Returns false on failure. A name blocks for as long as
// the system's resolver takes (Connection runs it on a helper thread).
bool resolve_ipv4(const std::string& host, in_addr& out);
// Test seam: when set, it replaces the system's lookup of a name (not of a dotted quad) in resolve_ipv4.
using resolve_hook_t = bool (*)(const std::string& host, in_addr& out);
extern std::atomic<resolve_hook_t> resolve_hook;
std::string error_string(int err);
// Sends all bytes, waiting with poll up to timeout_ms of no progress. Returns false on error/timeout.
bool send_all(socket_t s, const uint8_t* p, size_t n, int timeout_ms);

}  // namespace svkt::reader::net
