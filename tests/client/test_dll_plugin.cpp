// Instrumented "plugin" DLL for test_dll_exit.cpp: the static svkt library linked into a DLL, the way plugin code
// is instrumented on Windows.
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include <windows.h>

#include <memory>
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
std::unique_ptr<svkt::Zone> g_zone;                  // still open at process exit / FreeLibrary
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
    if (!svkt::init(cfg)) return -1;
    for (int i = 0; i < 8; ++i) {
        g_fibers.push_back(std::make_unique<svkt::Fiber>("job"));
        svkt::FiberScope fs(*g_fibers.back());
        SVKT_ZONE("job_work");
    }
    g_zone = std::make_unique<svkt::Zone>(g_static_loc);
    return svkt::stats().port;
}

extern "C" __declspec(dllexport) void svkt_test_plugin_work(int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE_NAMED(z, "plugin_work");
        z.arg("i", i);
    }
}

extern "C" __declspec(dllexport) void svkt_test_plugin_shutdown() { svkt::shutdown(); }
