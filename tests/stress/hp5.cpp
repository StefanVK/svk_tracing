// Pinned best-of-N hot-path microbench (round 5 verify-hotpath; not part of the tree).
// usage: hp5 [rounds] [n] [cpu]
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>
#include "core.hpp"
#include <cinttypes>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sched.h>
#endif
using Clock = std::chrono::steady_clock;
volatile uint64_t g_sink = 0;
template <class Fn>
static double measure(uint64_t n, Fn&& fn) {
    for (uint64_t i = 0; i < n / 10; ++i) fn(i);
    auto t0 = Clock::now();
    for (uint64_t i = 0; i < n; ++i) fn(i);
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(n);
}
int main(int argc, char** argv) {
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 50;
    const uint64_t n = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1000000;
    const int cpu = argc > 3 ? std::atoi(argv[3]) : -1;
    if (cpu >= 0) {
#if defined(_WIN32)
        SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
        cpu_set_t s;
        CPU_ZERO(&s);
        CPU_SET(cpu, &s);
        sched_setaffinity(0, sizeof s, &s);
#endif
    }
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.process_name = "hp5";
    if (!svkt::init(cfg)) return 1;
    svkt::register_thread("hp5");
    svkt::Fiber fib("hp fiber");
    const std::string dyn = "dynamic zone name";
    enum { T_S, T_N0, T_N2, T_D0, T_D2, T_IN, T_PL, T_FI, T_FB, K };
    const char* names[K] = {"static", "named0", "named2", "dyn0", "dyn2", "instant", "plot", "filtered", "in_fiber"};
    double best[K];
    for (double& b : best) b = 1e9;
    for (int r = 0; r < rounds; ++r) {
        double v[K];
        v[T_S] = measure(n, [](uint64_t) { SVKT_ZONE("hp_static"); });
        v[T_N0] = measure(n, [](uint64_t) { SVKT_ZONE_NAMED(z, "hp_named0"); });
        v[T_N2] = measure(n, [](uint64_t i) {
            SVKT_ZONE_NAMED(z, "hp_named");
            z.arg("frame", i).arg("gain", 1.5);
        });
        v[T_D0] = measure(n, [&](uint64_t) { SVKT_ZONE_DYN(std::string_view(dyn)); });
        v[T_D2] = measure(n, [&](uint64_t i) {
            SVKT_ZONE_NAMED_DYN(z, std::string_view(dyn));
            z.arg("frame", i).arg("gain", 1.5);
        });
        v[T_IN] = measure(n, [](uint64_t) { SVKT_INSTANT("hp_instant"); });
        v[T_PL] = measure(n, [](uint64_t i) { SVKT_PLOT("hp_plot", static_cast<double>(i)); });
        svkt::set_min_level(svkt::Level::Important);
        v[T_FI] = measure(n, [](uint64_t) { SVKT_ZONE("hp_filtered"); });
        svkt::set_min_level(svkt::Level::Detail);
        {
            svkt::FiberScope in_fiber(fib);
            v[T_FB] = measure(n, [](uint64_t) { SVKT_ZONE("hp_in_fiber"); });
        }
        for (int k = 0; k < K; ++k)
            if (v[k] < best[k]) best[k] = v[k];
    }
    for (int k = 0; k < K; ++k) std::printf("%s %.2f  ", names[k], best[k]);
    const auto st = svkt::stats();
    const auto sp = svkt::detail::slow_path_stats();
    std::printf("| written %" PRIu64 " dropped_no_chunk %" PRIu64 " reentrant %" PRIu64 " switches %" PRIu64
                " self_recycles %" PRIu64 " chunks_dropped %" PRIu64 " max_sw_us %.1f chunks %" PRIu64 "\n",
                st.events_written, st.events_dropped_no_chunk, st.events_dropped_reentrant, sp.switches,
                sp.self_recycles, sp.chunks_dropped, sp.max_switch_ns / 1000.0, st.chunks_total);
    svkt::shutdown();
    return 0;
}
