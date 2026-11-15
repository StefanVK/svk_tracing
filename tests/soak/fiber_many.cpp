// Many short-lived fibers (like coroutines), N zones each, then save. Used to measure reader memory per track.
#include <svkt/svkt.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    const int fibers = argc > 1 ? std::atoi(argv[1]) : 200000;
    const int zones = argc > 2 ? std::atoi(argv[2]) : 5;
    const char* out = argc > 3 ? argv[3] : "fiber_many.svkt";
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.tiers = {{512ull << 20, svkt::Level::Detail}};  // keep everything
    svkt::init(cfg);
    for (int i = 0; i < fibers; ++i) {
        svkt::Fiber f("task " + std::to_string(i));
        for (int z = 0; z < zones; ++z) {
            SVKT_FIBER_ZONE(f, "step");
        }
    }
    std::printf("save %s: %d\n", out, svkt::save(out) ? 1 : 0);
    svkt::shutdown();
    return 0;
}
