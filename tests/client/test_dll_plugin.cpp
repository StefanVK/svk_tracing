// Instrumented "plugin" DLL for test_dll_exit.cpp: the static svkt library linked into a DLL, the way plugin code
// is instrumented on Windows.
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include <winsock2.h>
#include <windows.h>

#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace {

// The loader may swallow an access violation raised in DLL_PROCESS_DETACH (the process then exits
// with code 0 although the teardown touched freed memory). A vectored handler turns any access
// violation in this process into a distinct exit code the test checks. It is removed by the first
// object of this file (destroyed last), before the module's code is unmapped.
LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        TerminateProcess(GetCurrentProcess(), 0xC0000005u);
    return EXCEPTION_CONTINUE_SEARCH;
}
struct VehGuard {
    void* h = AddVectoredExceptionHandler(1, &on_exception);
    ~VehGuard() {
        if (h) RemoveVectoredExceptionHandler(h);
    }
    VehGuard() = default;
    VehGuard(const VehGuard&) = delete;
    VehGuard& operator=(const VehGuard&) = delete;
} g_veh;

// Job-system / coroutine-scheduler pattern: static containers constructed at DLL load (before svkt::init) and
// filled after init. Their destructors run in the DLL's teardown, after the library's own atexit handler has
// released the library state: ~Fiber and ~Zone must then be inert (they used to touch the freed fiber table).
constinit svkt::SourceLoc g_static_loc{"plugin_static_zone", "svkt_test_plugin_init", "test_dll_plugin.cpp", 1, 0,
                                       svkt::Level::Normal};
std::unique_ptr<svkt::detail::ZoneN<0>> g_zone;      // still open at process exit / FreeLibrary
std::vector<std::unique_ptr<svkt::Fiber>> g_fibers;  // destroyed after the library state was released

}  // namespace

extern "C" __declspec(dllexport) int svkt_test_plugin_init() {
    svkt::Config cfg;
    cfg.process_name = "svkt_dll_exit_test";
    cfg.enable_server = true;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.enable_discovery = false;
    cfg.tiers = {{4ull << 20, svkt::Level::Detail}};
    // Authentication on: the library runs its "svkt-auth" thread too. The token "slow" keeps the check busy for 5 s
    // (a job at the worker when the process exits), "short" for 1 s (shutdown() waits for it before FreeLibrary);
    // svkt_test_plugin_auth_job.
    cfg.auth.token_check = [](std::string_view token) {
        if (token == "slow") Sleep(5000);
        if (token == "short") Sleep(1000);
        return token == "dll-token";
    };
    if (!svkt::init(cfg)) return -1;
    for (int i = 0; i < 8; ++i) {
        g_fibers.push_back(std::make_unique<svkt::Fiber>("job"));
        svkt::FiberScope fs(*g_fibers.back());
        SVKT_ZONE("job_work");
    }
    g_zone = std::make_unique<svkt::detail::ZoneN<0>>(g_static_loc);
    return svkt::stats().port;
}

extern "C" __declspec(dllexport) void svkt_test_plugin_work(int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE("plugin_work").arg("i", i);
    }
}

extern "C" __declspec(dllexport) void svkt_test_plugin_shutdown() { svkt::shutdown(); }

// Connects to the plugin's own server and sends a token of 4 or 5 bytes, "slow" or "short" (PROTOCOL 3.3: header,
// wait for the producer's header + AuthRequest, AuthResponse): the auth worker is then inside the callback. The socket
// stays open (the job is not cancelled). Returns 1 once the AuthResponse was sent.
extern "C" __declspec(dllexport) int svkt_test_plugin_auth_job(int port, const char* token) {
    const size_t n = std::strlen(token);
    if (n < 4 || n > 5) return 0;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) return 0;
    const unsigned char header[8] = {'S', 'V', 'K', 'T', 1, 0, 1, 0};  // consumer role
    if (send(s, reinterpret_cast<const char*>(header), 8, 0) != 8) return 0;
    // producer header (8) + AuthRequest (4 + 1 + 32 + 1 + 1: the token method only)
    char in[64];
    int got = 0;
    while (got < 8 + 39) {
        const int r = recv(s, in + got, static_cast<int>(sizeof in) - got, 0);
        if (r <= 0) return 0;
        got += r;
    }
    // frame: u32 length (type + payload), u8 AuthResponse, u8 method token, str (u16 length + bytes)
    unsigned char response[13] = {static_cast<unsigned char>(4 + n), 0, 0, 0, 0x85, 2,
                                  static_cast<unsigned char>(n),     0};
    std::memcpy(response + 8, token, n);
    const int len = static_cast<int>(8 + n);
    if (send(s, reinterpret_cast<const char*>(response), len, 0) != len) return 0;
    return 1;  // (s is left open on purpose)
}
