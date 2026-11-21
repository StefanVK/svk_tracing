// Per-fiber cost: create + one fiber zone + destroy; create + destroy without records; TracedPromise
// coroutine create/run/destroy; static zone on a thread and inside an entered fiber (hot path reference).
//   fm_cost [iters=2000000] [reps=5] [cpu=-1]
// Round 5 (client2): pinned; cold-entry ring (3000 alive, every create touches another entry), nearly full table
// (max_fibers - 1 alive) and full table (untracked creates).
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <memory>
#include <source_location>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sched.h>
#endif

using Clock = std::chrono::steady_clock;

namespace {
// Flow: the creation flow (TracedPromise default). Site: named after the coroutine function (svkt_set_site).
template <bool Flow, bool Site>
struct SyncT {
    struct promise_type : svkt::coro::TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "sync task";
        static constexpr bool svkt_flow_create = Flow;
        SyncT get_return_object(std::source_location loc = std::source_location::current()) {
            if constexpr (Site) this->svkt_set_site(loc);
            else (void)loc;
            return SyncT{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
    std::coroutine_handle<promise_type> h;
    ~SyncT() {
        if (h) h.destroy();
    }
};
using Sync = SyncT<true, false>;
// Not inlined: a coroutine that is created, run and destroyed inside one function may get its frame
// allocation elided, and MSVC did that for two of the three variants only (about 50 ns apart), which made
// them incomparable. Real coroutines that suspend across threads always allocate their frame.
#if defined(_MSC_VER)
#define FM_NOINLINE __declspec(noinline)
#else
#define FM_NOINLINE __attribute__((noinline))
#endif
FM_NOINLINE Sync sync_task() {
    SVKT_ZONE("inner");
    co_return;
}
FM_NOINLINE SyncT<false, false> sync_task_no_flow() {
    SVKT_ZONE("inner");
    co_return;
}
FM_NOINLINE SyncT<true, true> sync_task_site() {
    SVKT_ZONE("inner");
    co_return;
}

template <class F>
double measure(const char* what, uint64_t iters, int reps, F&& f) {
    std::vector<double> v;
    for (int r = 0; r < reps; ++r) {
        const auto t0 = Clock::now();
        for (uint64_t i = 0; i < iters; ++i) f(i);
        v.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / double(iters));
    }
    std::sort(v.begin(), v.end());
    std::printf("%-44s median %7.1f ns  min %7.1f ns\n", what, v[v.size() / 2], v[0]);
    return v[v.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
    const uint64_t iters = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2000000;
    const int reps = argc > 2 ? std::atoi(argv[2]) : 5;
    const int cpu = argc > 3 ? std::atoi(argv[3]) : -1;
    if (cpu >= 0) {
#if defined(_WIN32)
        SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu);
#else
        cpu_set_t cs;
        CPU_ZERO(&cs);
        CPU_SET(cpu, &cs);
        sched_setaffinity(0, sizeof cs, &cs);
#endif
    }
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.tiers = {
        {64ull << 20, svkt::Level::Detail}, {16ull << 20, svkt::Level::Normal}, {8ull << 20, svkt::Level::Important}};
    svkt::init(cfg);
    svkt::register_thread("bench");
    measure("static zone (thread)", iters * 5, reps, [](uint64_t) { SVKT_ZONE("z"); });
    {
        svkt::Fiber f("entered");
        svkt::FiberScope sc(f);
        measure("static zone (entered fiber)", iters * 5, reps, [](uint64_t) { SVKT_ZONE("z"); });
    }
    measure("Fiber create+destroy (no records)", iters, reps, [](uint64_t) { svkt::Fiber f("conn 12345"); });
    measure("Fiber create+1 fiber zone+destroy", iters, reps, [](uint64_t) {
        svkt::Fiber f("conn 12345");
        SVKT_FIBER_ZONE(f, "x");
    });
    measure("Fiber create+FiberScope+zone+destroy", iters, reps, [](uint64_t) {
        svkt::Fiber f("conn 12345");
        svkt::FiberScope sc(f);
        SVKT_ZONE("x");
    });
    measure("TracedPromise coroutine (1 inner zone)", iters, reps, [](uint64_t) {
        Sync s = sync_task();
        s.h.resume();
    });
    measure("  without the creation flow", iters, reps, [](uint64_t) {
        auto s = sync_task_no_flow();
        s.h.resume();
    });
    measure("  named by svkt_set_site()", iters, reps, [](uint64_t) {
        auto s = sync_task_site();
        s.h.resume();
    });
    {
        const std::source_location here = std::source_location::current();
        const svkt::detail::CoroSite* sink = nullptr;
        measure("    site lookup alone", iters * 5, reps,
                [&](uint64_t) { sink = svkt::detail::coro_site(here.function_name(), here.file_name(), here.line()); });
        svkt::Fiber f("renamed");
        measure("    Fiber::set_name alone", iters * 5, reps,
                [&](uint64_t) { f.set_name(sink ? sink->name : "none"); });
    }
    {
        std::vector<std::unique_ptr<svkt::Fiber>> ring(3000);
        for (auto& f : ring) f = std::make_unique<svkt::Fiber>("ring");
        size_t k = 0;
        measure("cold ring (3000 alive): create+1 fiber zone+destroy", iters, reps, [&](uint64_t) {
            ring[k] = std::make_unique<svkt::Fiber>("conn 12345");
            SVKT_FIBER_ZONE(*ring[k], "x");
            k = k + 1 == ring.size() ? 0 : k + 1;
        });
        measure("cold ring (3000 alive): create+destroy (no records)", iters, reps, [&](uint64_t) {
            ring[k] = std::make_unique<svkt::Fiber>("conn 12345");
            k = k + 1 == ring.size() ? 0 : k + 1;
        });
    }
    {
        std::vector<std::unique_ptr<svkt::Fiber>> fill;
        for (uint32_t i = 0; i + 1 < cfg.max_fibers; ++i) fill.push_back(std::make_unique<svkt::Fiber>("fill"));
        measure("nearly full table (n-1 alive): create+destroy", iters / 20, reps,
                [](uint64_t) { svkt::Fiber f("conn 12345"); });
        fill.push_back(std::make_unique<svkt::Fiber>("fill"));
        fill.push_back(std::make_unique<svkt::Fiber>("fill"));  // (old code: may still find one within 64 probes)
        measure("full table: create+destroy", iters, reps, [](uint64_t) { svkt::Fiber f("conn 12345"); });
        measure("full table: create+1 fiber zone+destroy", iters, reps, [](uint64_t) {
            svkt::Fiber f("conn 12345");
            SVKT_FIBER_ZONE(f, "x");
        });
    }
    svkt::shutdown();
    return 0;
}
