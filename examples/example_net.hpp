// Minimal blocking TCP helpers and process spawning for the multi_process example (IPv4,
// loopback). Kept separate from the library: examples only use the public SVKT API.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
// POSIX has the application declare it (<unistd.h> does only with _GNU_SOURCE)
extern char** environ;  // NOLINT(readability-redundant-declaration)
#endif

namespace example::net {

#if defined(_WIN32)
using sock_t = SOCKET;
inline constexpr sock_t kBad = INVALID_SOCKET;
inline void close_sock(sock_t s) { closesocket(s); }
inline void shutdown_sock(sock_t s) { ::shutdown(s, SD_BOTH); }
#else
using sock_t = int;
inline constexpr sock_t kBad = -1;
inline void close_sock(sock_t s) { ::close(s); }
inline void shutdown_sock(sock_t s) { ::shutdown(s, SHUT_RDWR); }
#endif
// To stop a thread blocked in recv() on a socket: shutdown_sock() (wakes it: recv() returns 0), join the thread,
// then close_sock(). close() alone does not wake a recv() in another thread on POSIX, and the descriptor number
// can be reused at once by an unrelated socket that the still-running thread would then read from.

inline bool startup() {
#if defined(_WIN32)
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
#else
    return true;
#endif
}

inline sock_t make_tcp() {
#if defined(_WIN32)
    // not inheritable: children must not hold the parent's sockets
    return WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    return ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
#endif
}

// Listens on 127.0.0.1:<ephemeral>; returns the socket and the port.
inline sock_t listen_loopback(uint16_t& port) {
    sock_t s = make_tcp();
    if (s == kBad) return kBad;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    socklen_t len = sizeof a;
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(s, 16) != 0 ||
        ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
        close_sock(s);
        return kBad;
    }
    port = ntohs(a.sin_port);
    return s;
}

inline sock_t accept_one(sock_t l) {
    sock_t s = ::accept(l, nullptr, nullptr);
    if (s == kBad) return kBad;
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    return s;
}

inline sock_t connect_loopback(uint16_t port) {
    sock_t s = make_tcp();
    if (s == kBad) return kBad;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        close_sock(s);
        return kBad;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    return s;
}

inline bool send_all(sock_t s, const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n > 0) {
#if defined(_WIN32)
        int r = ::send(s, c, static_cast<int>(n), 0);
#else
        ssize_t r = ::send(s, c, n, MSG_NOSIGNAL);
#endif
        if (r <= 0) return false;
        c += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

inline bool recv_all(sock_t s, void* p, size_t n) {
    char* c = static_cast<char*>(p);
    while (n > 0) {
#if defined(_WIN32)
        int r = ::recv(s, c, static_cast<int>(n), 0);
#else
        ssize_t r = ::recv(s, c, n, 0);
#endif
        if (r <= 0) return false;
        c += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

// ---- child processes ----
struct Child {
#if defined(_WIN32)
    HANDLE process = nullptr;
#else
    pid_t pid = -1;
#endif
};

inline std::string self_path() {
#if defined(_WIN32)
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), s.data(), len, nullptr, nullptr);
    return s;
#else
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(n));
#endif
}

// Starts `exe args...` (arguments must not contain quotes).
inline bool spawn(const std::string& exe, const std::vector<std::string>& args, Child& out) {
#if defined(_WIN32)
    std::string cmd = "\"" + exe + "\"";
    for (const auto& a : args) cmd += " \"" + a + "\"";
    int wl = MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, nullptr, 0);
    std::vector<wchar_t> wcmd(static_cast<size_t>(wl));
    MultiByteToWideChar(CP_UTF8, 0, cmd.c_str(), -1, wcmd.data(), wl);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    out.process = pi.hProcess;
    return true;
#else
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(exe.c_str()));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid;
    if (posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv.data(), environ) != 0) return false;
    out.pid = pid;
    return true;
#endif
}

// Waits for the child; returns its exit code (-1 on error).
inline int wait_child(Child& c) {
#if defined(_WIN32)
    if (!c.process) return -1;
    WaitForSingleObject(c.process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(c.process, &code);
    CloseHandle(c.process);
    c.process = nullptr;
    return static_cast<int>(code);
#else
    if (c.pid <= 0) return -1;
    int st = 0;
    if (waitpid(c.pid, &st, 0) < 0) return -1;
    c.pid = -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}

}  // namespace example::net
