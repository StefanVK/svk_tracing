#include <svkt/reader/platform.hpp>

#include "net.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <iphlpapi.h>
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

std::string environment_utf8(const char* name) {
#ifdef _WIN32
    const auto widen = [](const char* s) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
        std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
        w.resize(wcslen(w.c_str()));
        return w;
    };
    const wchar_t* v = _wgetenv(widen(name).c_str());
    if (!v || !*v) return {};
    const int wl = static_cast<int>(wcslen(v));
    const int n = WideCharToMultiByte(CP_UTF8, 0, v, wl, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, v, wl, s.data(), n, nullptr, nullptr);
    return s;
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

std::string config_directory() {
#ifdef _WIN32
    const std::string appdata = environment_utf8("APPDATA");
    if (appdata.empty()) return {};
    return appdata + "\\svkt";
#else
    const std::string xdg = environment_utf8("XDG_CONFIG_HOME");
    if (!xdg.empty() && xdg.front() == '/') return xdg + "/svkt";
    const std::string home = environment_utf8("HOME");
    if (home.empty()) return {};
    return home + "/.config/svkt";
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

TcpRow proc_net_tcp_row(std::string_view table, uint16_t local_port, uint16_t remote_port, uint32_t& uid) {
    // "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ...", the
    // addresses as hex "0100007F:1F90" (IPv6: 32 hex digits before the colon), the port in hex after the colon.
    // A row without a socket inode (0) has no owning socket yet or any more: its uid column is not its user's (the
    // kernel printed 0 for it before 6.17), so only a row with an inode decides.
    const auto port_of = [](std::string_view a, uint16_t& port) {
        const size_t colon = a.rfind(':');
        if (colon == std::string_view::npos || a.size() - colon - 1 != 4) return false;
        unsigned v = 0;
        for (const char c : a.substr(colon + 1)) {
            const int d = c >= '0' && c <= '9'   ? c - '0'
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10
                          : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                 : -1;
            if (d < 0) return false;
            v = v * 16 + unsigned(d);
        }
        port = static_cast<uint16_t>(v);
        return true;
    };
    // A decimal column (at most 20 digits; false for anything else).
    const auto decimal = [](std::string_view s, uint64_t& v) {
        if (s.empty() || s.size() > 20) return false;
        v = 0;
        for (const char c : s) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + uint64_t(c - '0');
        }
        return true;
    };
    TcpRow result = TcpRow::None;
    while (!table.empty()) {
        const size_t nl = table.find('\n');
        std::string_view line = table.substr(0, nl);
        table = nl == std::string_view::npos ? std::string_view() : table.substr(nl + 1);
        std::string_view f[10];
        size_t n = 0;
        while (n < 10) {
            const size_t b = line.find_first_not_of(" \t");
            if (b == std::string_view::npos) break;
            line.remove_prefix(b);
            const size_t e = std::min(line.find_first_of(" \t"), line.size());
            f[n++] = line.substr(0, e);
            line.remove_prefix(e);
        }
        uint16_t lp = 0, rp = 0;
        if (n < 10 || !port_of(f[1], lp) || !port_of(f[2], rp) || lp != local_port || rp != remote_port) continue;
        uint64_t u = 0, inode = 0;
        if (!decimal(f[7], u) || u > UINT32_MAX || !decimal(f[9], inode)) continue;
        if (inode == 0) {
            result = TcpRow::NotAccepted;  // (a row with an inode may still follow)
            continue;
        }
        uid = static_cast<uint32_t>(u);
        return TcpRow::Found;
    }
    return result;
}

#ifdef _WIN32
bool process_of_this_user(uint32_t pid) {
    // The user SID of a process token ("" when it cannot be read).
    const auto user_sid = [](HANDLE process) {
        std::vector<unsigned char> sid;
        HANDLE token = nullptr;
        if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return sid;
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<unsigned char> buf(size);
        if (size && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
            const PSID s = reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid;
            if (IsValidSid(s)) {
                const auto* p = static_cast<const unsigned char*>(s);
                sid.assign(p, p + GetLengthSid(s));
            }
        }
        CloseHandle(token);
        return sid;
    };
    if (pid == GetCurrentProcessId()) return true;
    // (Another user's process usually cannot be opened at all: that is "not ours" as well.)
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    const std::vector<unsigned char> theirs = user_sid(h);
    CloseHandle(h);
    const std::vector<unsigned char> mine = user_sid(GetCurrentProcess());
    return !mine.empty() && theirs == mine;
}
#endif

std::atomic<peer_owner_hook_t> peer_owner_hook{nullptr};

PeerOwner local_peer_owner(socket_t s) {
    if (const peer_owner_hook_t hook = peer_owner_hook.load()) return hook(s);
    sockaddr_in me{}, peer{};
    socklen_t ml = sizeof(me), pl = sizeof(peer);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &ml) != 0 ||
        getpeername(s, reinterpret_cast<sockaddr*>(&peer), &pl) != 0 || me.sin_family != AF_INET ||
        peer.sin_family != AF_INET)
        return PeerOwner::Unknown;
#if defined(_WIN32) || defined(__linux__)
    const uint16_t my_port = ntohs(me.sin_port), peer_port = ntohs(peer.sin_port);
    // The peer's end of this connection: the row whose local port is the peer's and whose remote port is ours.
    const auto look_up = [&]() -> PeerOwner {
#ifdef _WIN32
        ULONG size = 0;
        std::vector<unsigned char> buf;
        DWORD r = ERROR_INSUFFICIENT_BUFFER;
        for (int i = 0; i < 4 && r == ERROR_INSUFFICIENT_BUFFER; ++i) {
            buf.resize(size ? size + 4096 : 0);
            size = static_cast<ULONG>(buf.size());
            r = GetExtendedTcpTable(buf.empty() ? nullptr : buf.data(), &size, FALSE, AF_INET,
                                    TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
        }
        if (r != NO_ERROR || buf.size() < sizeof(MIB_TCPTABLE_OWNER_PID)) return PeerOwner::Unknown;
        const auto* t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            const MIB_TCPROW_OWNER_PID& row = t->table[i];
            if (ntohs(static_cast<u_short>(row.dwLocalPort)) != peer_port ||
                ntohs(static_cast<u_short>(row.dwRemotePort)) != my_port || row.dwLocalAddr != peer.sin_addr.s_addr ||
                row.dwRemoteAddr != me.sin_addr.s_addr || row.dwOwningPid == 0)
                continue;
            return process_of_this_user(row.dwOwningPid) ? PeerOwner::Own : PeerOwner::Other;
        }
#else
        // (Rows are matched by their ports: a row of another user with these ports gives Other, never Own. A row
        // not accepted yet gives Unknown, so the next try looks again.)
        for (const char* file : {"/proc/net/tcp", "/proc/net/tcp6"}) {
            std::string text;
            if (FILE* f = std::fopen(file, "r")) {
                char chunk[8192];
                size_t got = 0;
                while ((got = std::fread(chunk, 1, sizeof(chunk), f)) > 0 && text.size() < (64u << 20))
                    text.append(chunk, got);
                std::fclose(f);
            }
            uint32_t uid = 0;
            if (proc_net_tcp_row(text, peer_port, my_port, uid) == TcpRow::Found)
                return uid == static_cast<uint32_t>(::geteuid()) ? PeerOwner::Own : PeerOwner::Other;
        }
#endif
        return PeerOwner::Unknown;
    };
    // Right after the connect the peer's end may still be on its way into the table, or not accepted yet: a few
    // tries (Unknown when it stays so).
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const PeerOwner o = look_up();
        if (o != PeerOwner::Unknown) return o;
    }
#endif
    return PeerOwner::Unknown;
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
