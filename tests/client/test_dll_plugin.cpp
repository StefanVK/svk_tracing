// Instrumented "plugin" DLL for test_dll_exit.cpp: the static svkt library linked into a DLL, the way plugin code
// is instrumented on Windows.
#include <svkt/svkt.hpp>

extern "C" __declspec(dllexport) int svkt_test_plugin_init() {
    svkt::Config cfg;
    cfg.process_name = "svkt_dll_exit_test";
    cfg.enable_server = true;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.enable_discovery = false;
    cfg.tiers = {{4ull << 20, svkt::Level::Detail}};
    if (!svkt::init(cfg)) return -1;
    return svkt::stats().port;
}

extern "C" __declspec(dllexport) void svkt_test_plugin_work(int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE_NAMED(z, "plugin_work");
        z.arg("i", i);
    }
}
