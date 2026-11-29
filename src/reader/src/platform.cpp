#include <svkt/reader/platform.hpp>

#include "net.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <csignal>
#include <ctime>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#endif

namespace svkt::reader {

uint64_t monotonic_ns() {
#ifdef _WIN32
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    uint64_t v = static_cast<uint64_t>(c.QuadPart);
    // Exact integer formula from PROTOCOL 2.1 (shared with every producer).
    return (v / freq) * 1000000000ull + (v % freq) * 1000000000ull / freq;
#else
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

uint64_t realtime_ns() {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return (t - 116444736000000000ull) * 100ull;
#else
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

int64_t local_realtime_offset_ns() {
    // Minimum-latency bracketed read: mono, real, mono.
    int64_t best_off = 0;
    uint64_t best_lat = ~0ull;
    for (int i = 0; i < 7; ++i) {
        uint64_t m1 = monotonic_ns();
        uint64_t r = realtime_ns();
        uint64_t m2 = monotonic_ns();
        if (m2 - m1 < best_lat) {
            best_lat = m2 - m1;
            best_off = static_cast<int64_t>(r) - static_cast<int64_t>(m1 + (m2 - m1) / 2);
        }
    }
    return best_off;
}

const std::string& local_clock_domain_id() {
    static const std::string id = [] {
        std::string out;
#ifdef _WIN32
        char guid[128] = {};
        DWORD size = sizeof(guid);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", "MachineGuid",
                         RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, guid, &size) == ERROR_SUCCESS) {
            // boot time = (realtime_ns - monotonic_ns) rounded to seconds (PROTOCOL 2.3).
            double off = static_cast<double>(local_realtime_offset_ns());
            long long boot_s = static_cast<long long>(std::llround(off / 1e9));
            char buf[200];
            std::snprintf(buf, sizeof(buf), "%s-%lld", guid, boot_s);
            out = buf;
        }
#else
        if (std::FILE* f = std::fopen("/proc/sys/kernel/random/boot_id", "rb")) {
            char buf[128] = {};
            size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
            std::fclose(f);
            out.assign(buf, n);
            while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
        }
#endif
        return out;
    }();
    return id;
}

uint32_t current_pid() {
#ifdef _WIN32
    return static_cast<uint32_t>(GetCurrentProcessId());
#else
    return static_cast<uint32_t>(getpid());
#endif
}

bool process_alive(uint32_t pid) {
    if (pid == 0) return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;  // exists but not ours
    DWORD r = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return r == WAIT_TIMEOUT;
#else
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;
#endif
}

std::string temp_directory() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH + 2];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    if (n == 0 || n > MAX_PATH + 1) return ".";
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(len > 0 ? len : 0), '\0');
    if (len > 0) WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), s.data(), len, nullptr, nullptr);
    while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    return s;
#else
    return "/tmp";
#endif
}

std::string local_host_name() {
    net_init();
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0) return "localhost";
    return buf;
}

bool net_init() {
    static const bool ok = [] {
#ifdef _WIN32
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
#else
        std::signal(SIGPIPE, SIG_IGN);
        return true;
#endif
    }();
    return ok;
}

namespace net {

bool set_nonblocking(socket_t s, bool on) {
#ifdef _WIN32
    u_long mode = on ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0) return false;
    return fcntl(s, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) == 0;
#endif
}

void set_nodelay(socket_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
}

void set_keepalive(socket_t s) {
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof(one));
}

std::atomic<resolve_hook_t> resolve_hook{nullptr};

bool resolve_ipv4(const std::string& host, in_addr& out) {
    net_init();
    if (inet_pton(AF_INET, host.c_str(), &out) == 1) return true;
    if (const resolve_hook_t hook = resolve_hook.load()) return hook(host, out);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
    out = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

std::string error_string(int err) {
#ifdef _WIN32
    char buf[256] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(err), 0, buf,
                   sizeof(buf), nullptr);
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s + " (" + std::to_string(err) + ")";
#else
    return std::string(std::strerror(err)) + " (" + std::to_string(err) + ")";
#endif
}

bool send_all(socket_t s, const uint8_t* p, size_t n, int timeout_ms) {
    while (n > 0) {
        int chunk = static_cast<int>(n > (1u << 30) ? (1u << 30) : n);
#ifdef _WIN32
        int r = ::send(s, reinterpret_cast<const char*>(p), chunk, 0);
#else
        ssize_t r = ::send(s, p, static_cast<size_t>(chunk), MSG_NOSIGNAL);
#endif
        if (r > 0) {
            p += r;
            n -= static_cast<size_t>(r);
            continue;
        }
        int e = last_error();
        if (r < 0 && (would_block(e) || interrupted(e))) {
            pollfd_t pf{};
            pf.fd = s;
            pf.events = POLLOUT;
            int pr = poll_fds(&pf, 1, timeout_ms);
            if (pr <= 0) return false;  // timeout without progress or error
            continue;
        }
        return false;
    }
    return true;
}

}  // namespace net
std::vector<std::string> utf8_args(int argc, char** argv) {
    std::vector<std::string> out;
#ifdef _WIN32
    int wargc = 0;
    if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
        if (wargc == argc) {
            for (int i = 0; i < wargc; ++i) {
                const int wl = static_cast<int>(wcslen(wargv[i]));
                const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], wl, nullptr, 0, nullptr, nullptr);
                std::string a(static_cast<size_t>(n > 0 ? n : 0), ' ');
                if (n > 0) WideCharToMultiByte(CP_UTF8, 0, wargv[i], wl, a.data(), n, nullptr, nullptr);
                out.push_back(std::move(a));
            }
        }
        LocalFree(wargv);
        if (static_cast<int>(out.size()) == argc) return out;
        out.clear();
    }
#endif
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i] ? argv[i] : "");
    return out;
}

}  // namespace svkt::reader
