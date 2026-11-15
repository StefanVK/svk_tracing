// svkt_switch_latency: chunk-switch latency while the pool lock holder is descheduled.
//
//   svkt_switch_latency [--writers N] [--seconds S] [--hold-ms H] [--every-ms P] [--hogs K]
//                       [--cpus C] [--pool-mb M] [--work-ns W] [--tier-mutex] [--oncpu]
//
// N writer threads record static zones (W ns of busy work between events) into a small pool
// that is full after a moment (background demotion running). A "descheduled bulk holder" takes
// the pool lock every P ms and keeps it for H ms (sleeping: like a snapshot / service / streamer
// thread the OS preempted while it held the lock); with --tier-mutex it also holds tier 1's mutex.
// K CPU-hog threads and an affinity of C CPUs add oversubscription. Prints the per-event latency
// distribution (each event timed; events that crossed a chunk switch dominate the tail), the
// number of events slower than 1 ms, drops, and the slow-path counters. With the round-5 design
// (lock-free switch, bounded spin, R2 backoff) no event waits for the holder: the tail stays far
// below H, overload during a hold shows up as accounted drops. Before it, every chunk switch during
// a hold waited for the holder (tail = H). --oncpu also reads the writer's thread CPU time around
// every event (one syscall each: perturbs the run) and reports the largest on-CPU time of the
// events slower than 1 ms: a slow event with little on-CPU time was preempted by the OS (waiting
// for a CPU), not spinning or working in the library.
//
// Not run by ctest (timing-dependent); the regression test with hard bounds is
// tests/client/test_pool.cpp "chunk switch never waits for a descheduled pool-lock holder".
#include <svkt/svkt.hpp>

#include "core.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

struct Opts {
    int writers = 4;
    int seconds = 5;
    int hold_ms = 50;
    int every_ms = 200;
    int hogs = 0;
    int cpus = 0;  // 0 = all
    int pool_mb = 8;
    int work_ns = 200;
    bool tier_mutex = false;
    bool oncpu = false;
};

// CPU time of the calling thread in ns (cycle-exact on Windows).
uint64_t thread_cpu_ns(double cyc_ns) {
#if defined(_WIN32)
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return static_cast<uint64_t>(static_cast<double>(c) * cyc_ns);
#else
    (void)cyc_ns;
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

void set_affinity(int cpus) {
    if (cpus <= 0) return;
#if defined(_WIN32)
    DWORD_PTR mask = 0;
    for (int i = 0; i < cpus && i < 63; ++i) mask |= DWORD_PTR{1} << i;
    SetProcessAffinityMask(GetCurrentProcess(), mask);
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < cpus; ++i) CPU_SET(i, &set);
    sched_setaffinity(0, sizeof set, &set);
#endif
}

// log2 histogram of event latency in ns (bucket b: [2^b, 2^(b+1)))
struct Hist {
    uint64_t b[64] = {};
    uint64_t n = 0, over_100us = 0, over_1ms = 0;
    double max_ns = 0;
    double slow_oncpu_max_ns = 0;  // --oncpu: largest on-CPU time of an event slower than 1 ms
    uint64_t slow_oncpu_over_200us = 0;
    void add(double ns) {
        const uint64_t v = ns < 1 ? 1 : static_cast<uint64_t>(ns);
        int k = 63;
        while (k > 0 && !(v >> k)) --k;
        ++b[k];
        ++n;
        over_100us += ns > 100e3;
        over_1ms += ns > 1e6;
        max_ns = std::max(max_ns, ns);
    }
    void merge(const Hist& o) {
        for (int i = 0; i < 64; ++i) b[i] += o.b[i];
        n += o.n;
        slow_oncpu_max_ns = std::max(slow_oncpu_max_ns, o.slow_oncpu_max_ns);
        slow_oncpu_over_200us += o.slow_oncpu_over_200us;
        over_100us += o.over_100us;
        over_1ms += o.over_1ms;
        max_ns = std::max(max_ns, o.max_ns);
    }
    // upper bound of the bucket holding quantile q
    double q(double quant) const {
        const uint64_t target = static_cast<uint64_t>(quant * static_cast<double>(n));
        uint64_t acc = 0;
        for (int i = 0; i < 64; ++i) {
            acc += b[i];
            if (acc > target) return static_cast<double>(2ull << i);
        }
        return max_ns;
    }
};

}  // namespace

int main(int argc, char** argv) {
    Opts o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--tier-mutex") {
            o.tier_mutex = true;
            continue;
        }
        if (a == "--oncpu") {
            o.oncpu = true;
            continue;
        }
        if (i + 1 >= argc) break;
        const int v = std::atoi(argv[++i]);
        if (a == "--writers") o.writers = v;
        else if (a == "--seconds") o.seconds = v;
        else if (a == "--hold-ms") o.hold_ms = v;
        else if (a == "--every-ms") o.every_ms = v;
        else if (a == "--hogs") o.hogs = v;
        else if (a == "--cpus") o.cpus = v;
        else if (a == "--pool-mb") o.pool_mb = v;
        else if (a == "--work-ns") o.work_ns = v;
    }
    set_affinity(o.cpus);
    svkt::Config c;
    c.enable_server = false;
    c.enable_discovery = false;
    c.bind_address = "127.0.0.1";
    c.port = 0;
    const uint64_t mb = static_cast<uint64_t>(std::max(o.pool_mb, 2)) << 20;
    c.tiers = {{mb / 2, svkt::Level::Detail}, {mb / 4, svkt::Level::Normal}, {mb / 4, svkt::Level::Important}};
    if (!svkt::init(c)) {
        std::fprintf(stderr, "init failed\n");
        return 1;
    }
    svkt::detail::Global& g = *svkt::detail::G();
    const double npt = svkt::ns_per_tick();
    // Windows thread cycle counts run at the TSC rate: ns per cycle = ns per tick when the TSC is the clock.
    const double cyc_ns = svkt::detail::G()->using_tsc ? npt : 1.0;
    std::atomic<bool> stop{false}, measuring{false};
    std::vector<Hist> hist(static_cast<size_t>(o.writers));
    std::vector<std::thread> ts;
    for (int h = 0; h < o.hogs; ++h)
        ts.emplace_back([&] {
            volatile uint64_t x = 0;
            while (!stop.load(std::memory_order_relaxed)) x = x + 1;
        });
    for (int w = 0; w < o.writers; ++w)
        ts.emplace_back([&, w] {
            svkt::set_thread_name("writer");
            Hist& hs = hist[static_cast<size_t>(w)];
            while (!stop.load(std::memory_order_relaxed)) {
                const uint64_t c0 = o.oncpu ? thread_cpu_ns(cyc_ns) : 0;
                const uint64_t a = svkt::now_ticks();
                {
                    SVKT_ZONE("switch_latency");
                }
                const uint64_t b = svkt::now_ticks();
                if (measuring.load(std::memory_order_relaxed)) {
                    const double ns = static_cast<double>(b - a) * npt;
                    hs.add(ns);
                    if (o.oncpu && ns > 1e6) {
                        const double on = static_cast<double>(thread_cpu_ns(cyc_ns) - c0);
                        hs.slow_oncpu_max_ns = std::max(hs.slow_oncpu_max_ns, on);
                        hs.slow_oncpu_over_200us += on > 200e3;
                    }
                }
                const uint64_t until = b + static_cast<uint64_t>(o.work_ns / npt);
                while (svkt::now_ticks() < until) {
                }
            }
        });
    // warm up: fill the pool
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    svkt::detail::reset_slow_path_stats();
    const svkt::Stats s0 = svkt::stats();
    measuring = true;
    int holds = 0;
    const auto t_end = Clock::now() + std::chrono::seconds(o.seconds);
    while (Clock::now() < t_end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(o.every_ms));
        g.mu.lock_bulk();
        if (o.tier_mutex && g.ntiers > 1) g.tiers[1].mu.lock();
        std::this_thread::sleep_for(std::chrono::milliseconds(o.hold_ms));  // "descheduled" holder
        if (o.tier_mutex && g.ntiers > 1) g.tiers[1].mu.unlock();
        g.mu.unlock();
        ++holds;
    }
    measuring = false;
    stop = true;
    for (auto& t : ts) t.join();
    const svkt::Stats s1 = svkt::stats();
    const svkt::detail::SlowPathStats sp = svkt::detail::slow_path_stats();
    Hist all;
    for (const Hist& h : hist) all.merge(h);
    const uint64_t written = s1.events_written - s0.events_written;
    const uint64_t dropped = s1.events_dropped_no_chunk - s0.events_dropped_no_chunk;
    std::printf("writers %d, hogs %d, cpus %d, pool %d MiB, work %d ns, holds %d x %d ms every %d ms%s\n", o.writers,
                o.hogs, o.cpus, o.pool_mb, o.work_ns, holds, o.hold_ms, o.every_ms,
                o.tier_mutex ? " (+tier mutex)" : "");
    std::printf(
        "events %" PRIu64 " written, %" PRIu64 " dropped (%.4f%%)\n", written, dropped,
        written + dropped ? 100.0 * static_cast<double>(dropped) / static_cast<double>(written + dropped) : 0.0);
    std::printf(
        "event latency (bucket upper bounds): p50 %.0f ns, p99 %.0f ns, p99.9 %.0f ns, p99.99 %.0f ns, max %.1f us\n",
        all.q(0.5), all.q(0.99), all.q(0.999), all.q(0.9999), all.max_ns / 1000.0);
    std::printf("events > 100 us: %" PRIu64 ", events > 1 ms: %" PRIu64 "\n", all.over_100us, all.over_1ms);
    if (o.oncpu)
        std::printf("events > 1 ms: max on-CPU %.1f us, %" PRIu64 " with on-CPU > 200 us\n",
                    all.slow_oncpu_max_ns / 1000.0, all.slow_oncpu_over_200us);
    std::printf("switches %" PRIu64 ", self-recycles %" PRIu64 ", chunks dropped %" PRIu64
                ", max switch %.1f us, > 100 us %" PRIu64 "\n",
                sp.switches, sp.self_recycles, sp.chunks_dropped, sp.max_switch_ns / 1000.0, sp.over_100us);
#if !defined(SVKT_SWITCH_LATENCY_HEAD)
    std::printf("lock timeouts %" PRIu64 ", backoff drops %" PRIu64 ", unlocked cov %" PRIu64
                ", lost mid-demotion %" PRIu64 ", drain max %u, headroom %u, bulk sleeps %" PRIu64 ", parks %" PRIu64
                "\n",
                sp.lock_timeouts, sp.backoff_drops, sp.cov_unlocked, sp.events_lost_demote, sp.drain_max, sp.headroom,
                g.mu.bulk_sleeps(), g.mu.parks());
#endif
    svkt::shutdown();
    return 0;
}
