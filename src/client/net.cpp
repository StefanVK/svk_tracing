#include "net.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace svkt::detail::net {

namespace {

#if defined(_WIN32)
bool would_block() noexcept {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAEINPROGRESS;
}
void no_inherit(sock_t s) noexcept { SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0); }
sock_t make_socket(int type, int proto) noexcept {
    SOCKET s = WSASocketW(AF_INET, type, proto, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        // older systems without WSA_FLAG_NO_HANDLE_INHERIT
        s = WSASocketW(AF_INET, type, proto, nullptr, 0, WSA_FLAG_OVERLAPPED);
        if (s == INVALID_SOCKET) return kInvalidSocket;
        no_inherit(static_cast<sock_t>(s));
    }
    return static_cast<sock_t>(s);
}
#else
bool would_block() noexcept {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == EINPROGRESS;
}
sock_t make_socket(int type, int proto) noexcept { return ::socket(AF_INET, type | SOCK_CLOEXEC, proto); }
#endif

sockaddr_in make_sockaddr(uint32_t ip, uint16_t port) noexcept {
    sockaddr_in a;
    std::memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}

#if defined(_WIN32)
void track_for_fork(sock_t) noexcept {}
void untrack_for_fork(sock_t) noexcept {}
#else
// The open sockets of the producer (listener, consumers, announcer) as fd + 1, 0 = free slot: what
// close_producer_sockets_after_fork() closes in a child. The Server's own containers cannot be walked there: the
// server thread may be changing them at the moment of fork(). At most 64 consumers + 16 lingering + listener +
// announcer are open at a time; a socket that finds no slot is only not closed in a child.
constexpr size_t kForkFds = 128;
std::atomic<int> g_fork_fds[kForkFds];

void track_for_fork(sock_t s) noexcept {
    for (std::atomic<int>& f : g_fork_fds) {
        int free_slot = 0;
        if (f.compare_exchange_strong(free_slot, s + 1)) return;
    }
}
// Before the close(), never after it: the number may belong to a file of the application right after.
void untrack_for_fork(sock_t s) noexcept {
    for (std::atomic<int>& f : g_fork_fds) {
        int mine = s + 1;
        if (f.compare_exchange_strong(mine, 0)) return;
    }
}
#endif

void close_raw(sock_t s) noexcept {
    untrack_for_fork(s);
#if defined(_WIN32)
    ::closesocket(static_cast<SOCKET>(s));
#else
    ::close(s);
#endif
}

}  // namespace

#if !defined(_WIN32)
void close_producer_sockets_after_fork() noexcept {
    for (std::atomic<int>& f : g_fork_fds) {
        const int v = f.exchange(0);
        if (v != 0) ::close(v - 1);
    }
}
#endif

bool startup() noexcept {
#if defined(_WIN32)
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        WSADATA d;
        ok = WSAStartup(MAKEWORD(2, 2), &d) == 0;  // never WSACleanup'ed (process lifetime)
    });
    return ok;
#else
    return true;
#endif
}

void Socket::close() noexcept {
    if (s_ != kInvalidSocket) {
        close_raw(s_);
        s_ = kInvalidSocket;
    }
}

bool parse_ipv4(const std::string& s, uint32_t& ip) noexcept {
    if (s.empty()) {
        ip = 0;
        return true;
    }
    in_addr a;
    if (inet_pton(AF_INET, s.c_str(), &a) != 1) return false;
    ip = ntohl(a.s_addr);
    return true;
}

std::string ipv4_to_string(uint32_t ip) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%u.%u.%u.%u", (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
    return buf;
}

bool set_nonblocking(sock_t s, bool on) noexcept {
#if defined(_WIN32)
    u_long v = on ? 1 : 0;
    return ioctlsocket(static_cast<SOCKET>(s), FIONBIO, &v) == 0;
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0) return false;
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return fcntl(s, F_SETFL, fl) == 0;
#endif
}

bool listen_tcp(const std::string& addr, uint16_t port, uint16_t range, Socket& out, uint16_t* bound_port,
                std::string* err) {
    if (!startup()) {
        if (err) *err = "socket library initialization failed";
        return false;
    }
    // An empty address is refused, not taken as "every interface": it comes from an unset config value far more
    // often than from a decision to put the unauthenticated stream on the network (that takes "0.0.0.0").
    if (addr.empty()) {
        if (err) *err = "empty bind address (use 127.0.0.1, or 0.0.0.0 for every interface)";
        return false;
    }
    uint32_t ip = 0;
    if (!parse_ipv4(addr == "0.0.0.0" ? std::string() : addr, ip)) {
        if (err) *err = "invalid bind address '" + addr + "' (IPv4 expected)";
        return false;
    }
    const uint32_t attempts = port == 0 ? 1u : (range == 0 ? 1u : range);
    for (uint32_t i = 0; i < attempts; ++i) {
        const uint32_t p32 = port == 0 ? 0u : static_cast<uint32_t>(port) + i;
        if (p32 > 65535u) break;
        Socket s(make_socket(SOCK_STREAM, IPPROTO_TCP));
        if (!s.valid()) {
            if (err) *err = "socket() failed";
            return false;
        }
        int one = 1;
#if defined(_WIN32)
        // PROTOCOL 3: exclusive use, never SO_REUSEADDR (two producers could share a port otherwise)
        setsockopt(static_cast<SOCKET>(s.get()), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one),
                   sizeof one);
#else
        setsockopt(s.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        sockaddr_in sa = make_sockaddr(ip, static_cast<uint16_t>(p32));
        if (::bind(s.get(), reinterpret_cast<const sockaddr*>(&sa), sizeof sa) != 0) continue;
        if (::listen(s.get(), 8) != 0) continue;
        if (!set_nonblocking(s.get(), true)) continue;
        sockaddr_in got;
        socklen_t len = sizeof got;
        if (::getsockname(s.get(), reinterpret_cast<sockaddr*>(&got), &len) != 0) continue;
        if (bound_port) *bound_port = ntohs(got.sin_port);
        track_for_fork(s.get());
        out = std::move(s);
        return true;
    }
    if (err) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "no free port in %u..%u", static_cast<unsigned>(port),
                      static_cast<unsigned>(port + attempts - 1));
        *err = buf;
    }
    return false;
}

AcceptResult accept_conn(const Socket& listener, Socket& out, Addr4* peer) noexcept {
    sockaddr_in sa;
    socklen_t len = sizeof sa;
#if defined(_WIN32)
    SOCKET s = ::accept(static_cast<SOCKET>(listener.get()), reinterpret_cast<sockaddr*>(&sa), &len);
    if (s == INVALID_SOCKET) {
        const int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return AcceptResult::None;
        if (e == WSAEMFILE || e == WSAENOBUFS) return AcceptResult::Exhausted;
        return AcceptResult::Transient;
    }
    no_inherit(static_cast<sock_t>(s));
    Socket r(static_cast<sock_t>(s));
#else
    int s = ::accept4(listener.get(), reinterpret_cast<sockaddr*>(&sa), &len, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (s < 0) {
        const int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK) return AcceptResult::None;
        if (e == EMFILE || e == ENFILE || e == ENOBUFS || e == ENOMEM) return AcceptResult::Exhausted;
        return AcceptResult::Transient;  // ECONNABORTED, EINTR, EPROTO, pending network errors (accept(2))
    }
    Socket r(s);
#endif
    if (!set_nonblocking(r.get(), true)) return AcceptResult::Transient;
    if (peer) {
        peer->ip = sa.sin_family == AF_INET ? ntohl(sa.sin_addr.s_addr) : 0;
        peer->port = sa.sin_family == AF_INET ? ntohs(sa.sin_port) : 0;
    }
    track_for_fork(r.get());
    out = std::move(r);
    return AcceptResult::Accepted;
}

void tune_stream(sock_t s, int sndbuf) noexcept {
    int one = 1;
#if defined(_WIN32)
    const SOCKET w = static_cast<SOCKET>(s);
    setsockopt(w, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    setsockopt(w, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof one);
    if (sndbuf > 0) setsockopt(w, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof sndbuf);
    tcp_keepalive ka;
    ka.onoff = 1;
    ka.keepalivetime = 5000;      // ms idle before the first probe
    ka.keepaliveinterval = 1000;  // ms between probes
    DWORD ret = 0;
    WSAIoctl(w, SIO_KEEPALIVE_VALS, &ka, sizeof ka, nullptr, 0, &ret, nullptr, nullptr);
#else
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    if (sndbuf > 0) setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    int idle = 5, intvl = 1, cnt = 5;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
    setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
#endif
}

long send_some(sock_t s, const void* p, size_t n) noexcept {
    if (n == 0) return 0;
    const int chunk = n > (1u << 30) ? (1 << 30) : static_cast<int>(n);
#if defined(_WIN32)
    int r = ::send(static_cast<SOCKET>(s), static_cast<const char*>(p), chunk, 0);
#else
    ssize_t r = ::send(s, p, static_cast<size_t>(chunk), MSG_NOSIGNAL);
#endif
    if (r > 0) return static_cast<long>(r);
    if (r < 0 && would_block()) return 0;
    return -1;
}

long recv_some(sock_t s, void* p, size_t n) noexcept {
    if (n == 0) return 0;
    const int chunk = n > (1u << 30) ? (1 << 30) : static_cast<int>(n);
#if defined(_WIN32)
    int r = ::recv(static_cast<SOCKET>(s), static_cast<char*>(p), chunk, 0);
#else
    ssize_t r = ::recv(s, p, static_cast<size_t>(chunk), 0);
#endif
    if (r > 0) return static_cast<long>(r);
    if (r < 0 && would_block()) return 0;
    return -1;  // 0 = orderly close
}

void shutdown_send(sock_t s) noexcept {
#if defined(_WIN32)
    ::shutdown(static_cast<SOCKET>(s), SD_SEND);
#else
    ::shutdown(s, SHUT_WR);
#endif
}

int poll_items(PollItem* items, size_t n, int timeout_ms) noexcept {
    // The server polls its listener, up to 64 consumer connections and up to 16 lingering ones.
    constexpr size_t kMax = 128;
    if (n > kMax) n = kMax;
#if defined(_WIN32)
    WSAPOLLFD fds[kMax];
#else
    pollfd fds[kMax];
#endif
    for (size_t i = 0; i < n; ++i) {
        fds[i].fd = items[i].fd;
        fds[i].events = static_cast<short>((items[i].want_read ? POLLIN : 0) | (items[i].want_write ? POLLOUT : 0));
        fds[i].revents = 0;
        items[i].readable = items[i].writable = false;
    }
    if (n == 0) {
        // nothing to wait on: plain sleep
#if defined(_WIN32)
        Sleep(static_cast<DWORD>(timeout_ms < 0 ? 0 : timeout_ms));
#else
        ::poll(nullptr, 0, timeout_ms);
#endif
        return 0;
    }
#if defined(_WIN32)
    int r = WSAPoll(fds, static_cast<ULONG>(n), timeout_ms);
#else
    int r = ::poll(fds, static_cast<nfds_t>(n), timeout_ms);
#endif
    if (r <= 0) return r < 0 ? -1 : 0;
    for (size_t i = 0; i < n; ++i) {
        const short re = fds[i].revents;
        items[i].readable = (re & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0;
        items[i].writable = (re & (POLLOUT | POLLERR | POLLHUP)) != 0;
    }
    return r;
}

bool connect_tcp(const std::string& host, uint16_t port, Socket& out, int timeout_ms) noexcept {
    if (!startup()) return false;
    uint32_t ip = 0;
    if (!parse_ipv4(host, ip)) return false;
    Socket s(make_socket(SOCK_STREAM, IPPROTO_TCP));
    if (!s.valid() || !set_nonblocking(s.get(), true)) return false;
    sockaddr_in sa = make_sockaddr(ip, port);
    int r = ::connect(s.get(), reinterpret_cast<const sockaddr*>(&sa), sizeof sa);
    if (r != 0) {
        if (!would_block()) return false;
        PollItem it;
        it.fd = s.get();
        it.want_write = true;
        if (poll_items(&it, 1, timeout_ms) <= 0) return false;
        int e = 0;
        socklen_t len = sizeof e;
        if (getsockopt(s.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &len) != 0 || e != 0) return false;
    }
    if (!set_nonblocking(s.get(), false)) return false;
    int one = 1;
    setsockopt(s.get(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    out = std::move(s);
    return true;
}

bool send_all(sock_t s, const void* p, size_t n) noexcept {
    const char* c = static_cast<const char*>(p);
    while (n > 0) {
        const int chunk = n > (1u << 30) ? (1 << 30) : static_cast<int>(n);
#if defined(_WIN32)
        int r = ::send(static_cast<SOCKET>(s), c, chunk, 0);
#else
        ssize_t r = ::send(s, c, static_cast<size_t>(chunk), MSG_NOSIGNAL);
#endif
        if (r <= 0) {
            if (r < 0 && would_block()) {
                PollItem it;
                it.fd = s;
                it.want_write = true;
                poll_items(&it, 1, 100);
                continue;
            }
            return false;
        }
        c += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

long recv_timeout(sock_t s, void* p, size_t n, int timeout_ms) noexcept {
    PollItem it;
    it.fd = s;
    it.want_read = true;
    int r = poll_items(&it, 1, timeout_ms);
    if (r < 0) return -1;
    if (r == 0) return 0;
    const int chunk = n > (1u << 30) ? (1 << 30) : static_cast<int>(n);
#if defined(_WIN32)
    int got = ::recv(static_cast<SOCKET>(s), static_cast<char*>(p), chunk, 0);
#else
    ssize_t got = ::recv(s, p, static_cast<size_t>(chunk), 0);
#endif
    if (got > 0) return static_cast<long>(got);
    if (got < 0 && would_block()) return 0;
    return -1;
}

bool open_multicast_sender(Socket& out) noexcept {
    if (!startup()) return false;
    Socket s(make_socket(SOCK_DGRAM, IPPROTO_UDP));
    if (!s.valid()) return false;
#if defined(_WIN32)
    DWORD ttl = 1, loop = 1;
#else
    unsigned char ttl = 1, loop = 1;
#endif
    if (setsockopt(s.get(), IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof ttl) != 0)
        return false;
    setsockopt(s.get(), IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof loop);
    set_nonblocking(s.get(), true);
    track_for_fork(s.get());
    out = std::move(s);
    return true;
}

bool set_multicast_interface(sock_t s, uint32_t iface_ip) noexcept {
    in_addr a;
    a.s_addr = htonl(iface_ip);
    return setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&a), sizeof a) == 0;
}

bool send_to(sock_t s, const void* p, size_t n, uint32_t ip, uint16_t port) noexcept {
    sockaddr_in sa = make_sockaddr(ip, port);
#if defined(_WIN32)
    int r = ::sendto(static_cast<SOCKET>(s), static_cast<const char*>(p), static_cast<int>(n), 0,
                     reinterpret_cast<const sockaddr*>(&sa), sizeof sa);
#else
    ssize_t r = ::sendto(s, p, n, MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&sa), sizeof sa);
#endif
    return r == static_cast<decltype(r)>(n);
}

bool open_multicast_receiver(uint32_t group, uint16_t port, uint32_t iface_ip, Socket& out) noexcept {
    if (!startup()) return false;
    Socket s(make_socket(SOCK_DGRAM, IPPROTO_UDP));
    if (!s.valid()) return false;
    int one = 1;
    setsockopt(s.get(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
#if defined(_WIN32)
    sockaddr_in sa = make_sockaddr(iface_ip, port);
#else
    sockaddr_in sa = make_sockaddr(group, port);
#endif
    if (::bind(s.get(), reinterpret_cast<const sockaddr*>(&sa), sizeof sa) != 0) return false;
    ip_mreq m;
    m.imr_multiaddr.s_addr = htonl(group);
    m.imr_interface.s_addr = htonl(iface_ip);
    if (setsockopt(s.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&m), sizeof m) != 0)
        return false;
    set_nonblocking(s.get(), true);
    out = std::move(s);
    return true;
}

std::vector<uint32_t> multicast_interfaces() {
    std::vector<uint32_t> v;
#if defined(_WIN32)
    if (!startup()) return v;
    Socket s(make_socket(SOCK_DGRAM, IPPROTO_UDP));
    if (!s.valid()) return v;
    INTERFACE_INFO info[64];
    DWORD bytes = 0;
    if (WSAIoctl(static_cast<SOCKET>(s.get()), SIO_GET_INTERFACE_LIST, nullptr, 0, info, sizeof info, &bytes, nullptr,
                 nullptr) != 0)
        return v;
    const size_t n = bytes / sizeof(INTERFACE_INFO);
    for (size_t i = 0; i < n; ++i) {
        const u_long fl = info[i].iiFlags;
        if (!(fl & IFF_UP) || !(fl & IFF_MULTICAST)) continue;
        if (info[i].iiAddress.Address.sa_family != AF_INET) continue;
        const uint32_t ip = ntohl(info[i].iiAddress.AddressIn.sin_addr.s_addr);
        if (ip == 0) continue;
        v.push_back(ip);
    }
#else
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return v;
    for (ifaddrs* i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST)) continue;
        const uint32_t ip = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr);
        if (ip == 0) continue;
        bool dup = false;
        for (uint32_t x : v) dup = dup || x == ip;
        if (!dup) v.push_back(ip);
    }
    freeifaddrs(ifs);
#endif
    return v;
}

}  // namespace svkt::detail::net
