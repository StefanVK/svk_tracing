// Internal socket helpers (not installed). Thin portability layer over BSD sockets / Winsock.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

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

// Who serves the other end of the connected TCP socket s, whose peer is on this machine (the local end of an ssh
// tunnel): a process of this process's user, of another user, or Unknown (could not be found out; always Unknown
// on systems other than Linux and Windows). Tries for up to about 50 ms while the peer's end is not in the table yet
// or not accepted yet.
enum class PeerOwner { Own, Other, Unknown };
PeerOwner local_peer_owner(socket_t s);
// Test seam: when set, its result replaces local_peer_owner's lookup (a tunnel owned by another user, or one that
// cannot be checked, played on a system where the lookup works).
using peer_owner_hook_t = PeerOwner (*)(socket_t s);
extern std::atomic<peer_owner_hook_t> peer_owner_hook;
// The row of a /proc/net/tcp or /proc/net/tcp6 table (its text) whose local port is local_port and whose remote port
// is remote_port. Found: uid is its uid column. NotAccepted: only rows with inode 0 match (a connection still in its
// listener's accept queue, or one that is closing; before Linux 6.17 such a row shows uid 0, not its user's).
enum class TcpRow { None, NotAccepted, Found };
TcpRow proc_net_tcp_row(std::string_view table, uint16_t local_port, uint16_t remote_port, uint32_t& uid);
#ifdef _WIN32
// The process runs as this process's user (false also when that cannot be found out).
bool process_of_this_user(uint32_t pid);
#endif

}  // namespace svkt::reader::net
