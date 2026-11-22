// svkt_bench: overhead micro-benchmarks of the instrumentation library.
//
//   svkt_bench [--quick] [--threads N]
//
// 1. Single-thread cost per operation (static zone, zones with chained args / a runtime name, SVKT_ZONE_NAMED,
//    instants, plot, filtered zone).
// 2. Multi-thread throughput of static zones for 1..N threads.
// 3. Per-event latency distribution (p50 .. p99.99, max) of a static zone with W writer threads in
//    three situations: steady state (pool full -> background demotion running), plus a concurrent
//    save() loop, plus a "timing only" baseline that shows the OS scheduling noise floor.
#include <svkt/svkt.hpp>

#include "core.hpp"  // internal slow-path diagnostics

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

volatile uint64_t g_sink = 0;

double ns_since(Clock::time_point t0, uint64_t n) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(n);
}

template <class Fn>
double measure(uint64_t n, Fn&& fn) {
    // warm up
    for (uint64_t i = 0; i < n / 10; ++i) fn(i);
    auto t0 = Clock::now();
    for (uint64_t i = 0; i < n; ++i) fn(i);
    return ns_since(t0, n);
}

void single_thread(uint64_t n) {
    std::printf("\n== Single-thread cost per operation (%" PRIu64 " ops each) ==\n", n);
    const std::string dyn = "dynamic zone name";
    const std::string path = "/data/cam0/frame_000123.png";
    double base = measure(n, [](uint64_t i) { g_sink = g_sink + i; });
    double zs = measure(n, [](uint64_t) { SVKT_ZONE("bench_static"); });
    double zc = measure(n, [](uint64_t i) { SVKT_ZONE("bench_chain").args("frame", i, "gain", 1.5); });
    double zstr = measure(n, [&](uint64_t) { SVKT_ZONE("bench_string").arg("path", path); });
    double zd =
        measure(n, [&](uint64_t i) { SVKT_ZONE("").name(std::string_view(dyn)).args("frame", i, "gain", 1.5); });
    double zn = measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED(z, "bench_named");
        z.arg("frame", i).arg("gain", 1.5);
    });
    double zn0 = measure(n, [](uint64_t) { SVKT_ZONE_NAMED(z, "bench_named0"); });
    double zd0 = measure(n, [&](uint64_t) { SVKT_ZONE("").name(std::string_view(dyn)); });
    double in = measure(n, [](uint64_t) { SVKT_INSTANT("bench_instant"); });
    double in2 = measure(n, [](uint64_t i) { SVKT_INSTANT("bench_instant_args").args("frame", i, "gain", 1.5); });
    double pl = measure(n, [](uint64_t i) { SVKT_PLOT("bench_plot", static_cast<double>(i)); });
    double ts = measure(n, [](uint64_t) { g_sink = g_sink + svkt::now_ticks(); });
    svkt::set_min_level(svkt::Level::Important);
    double filt = measure(n, [](uint64_t) { SVKT_ZONE("bench_filtered"); });
    svkt::set_min_level(svkt::Level::Detail);
    std::printf("  %-44s %8.2f ns\n", "empty loop", base);
    std::printf("  %-44s %8.2f ns\n", "now_ticks()", ts);
    std::printf("  %-44s %8.2f ns\n", "static zone (SVKT_ZONE) enter+exit", zs);
    std::printf("  %-44s %8.2f ns\n", "zone + 2 numeric args (chain)", zc);
    std::printf("  %-44s %8.2f ns\n", "zone + 1 std::string arg", zstr);
    std::printf("  %-44s %8.2f ns\n", "SVKT_ZONE_NAMED (256-byte buffer), no args", zn0);
    std::printf("  %-44s %8.2f ns\n", "SVKT_ZONE_NAMED + 2 args (in place)", zn);
    std::printf("  %-44s %8.2f ns\n", "runtime-named zone (.name), no args", zd0);
    std::printf("  %-44s %8.2f ns\n", "runtime-named zone + 2 args (chain)", zd);
    std::printf("  %-44s %8.2f ns\n", "instant", in);
    std::printf("  %-44s %8.2f ns\n", "instant + 2 numeric args", in2);
    std::printf("  %-44s %8.2f ns\n", "plot", pl);
    std::printf("  %-44s %8.2f ns\n", "zone filtered by min_level", filt);
}

void throughput(unsigned max_threads, double seconds) {
    std::printf("\n== Multi-thread throughput: static zones, %.1f s per run ==\n", seconds);
    std::printf("  %7s %14s %16s %10s %14s %14s %10s\n", "threads", "Mzones/s total", "Mzones/s/thread", "dropped",
                "self-recycled", "chunks dropped", "max sw us");
    for (unsigned n = 1; n <= max_threads; n = n < 2 ? n + 1 : n * 2) {
        std::atomic<bool> stop{false};
        std::atomic<unsigned> ready{0};
        std::vector<uint64_t> counts(n * 16, 0);
        std::vector<std::thread> ts;
        const auto before = svkt::stats();
        svkt::detail::reset_slow_path_stats();
        const auto sp0 = svkt::detail::slow_path_stats();
        for (unsigned t = 0; t < n; ++t) {
            ts.emplace_back([&, t] {
                svkt::register_thread("bench-tp");
                ready.fetch_add(1);
                uint64_t c = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    for (int k = 0; k < 256; ++k) {
                        SVKT_ZONE("bench_tp");
                    }
                    c += 256;
                }
                counts[t * 16] = c;
            });
        }
        while (ready.load() < n) std::this_thread::yield();
        auto t0 = Clock::now();
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        stop.store(true);
        for (auto& t : ts) t.join();
        double dt = std::chrono::duration<double>(Clock::now() - t0).count();
        uint64_t total = 0;
        for (unsigned t = 0; t < n; ++t) total += counts[t * 16];
        const auto after = svkt::stats();
        const auto sp1 = svkt::detail::slow_path_stats();
        std::printf("  %7u %14.1f %16.1f %10" PRIu64 " %14" PRIu64 " %14" PRIu64 " %10.1f\n", n,
                    static_cast<double>(total) / dt / 1e6, static_cast<double>(total) / dt / 1e6 / n,
                    after.events_dropped_no_chunk - before.events_dropped_no_chunk,
                    sp1.self_recycles - sp0.self_recycles, sp1.chunks_dropped - sp0.chunks_dropped,
                    sp1.max_switch_ns / 1000.0);
    }
}

struct LatencyResult {
    std::vector<uint32_t> samples;  // ns
};

void print_percentiles(const char* label, std::vector<uint32_t>& v, double extra_info_demoted, uint64_t saves) {
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) -> uint32_t {
        if (v.empty()) return 0;
        size_t i = static_cast<size_t>(p / 100.0 * static_cast<double>(v.size() - 1));
        return v[i];
    };
    size_t over100us = static_cast<size_t>(v.end() - std::upper_bound(v.begin(), v.end(), 100000u));
    size_t over1ms = static_cast<size_t>(v.end() - std::upper_bound(v.begin(), v.end(), 1000000u));
    std::printf("  %-34s n=%9zu p50=%5u p90=%5u p99=%6u p99.9=%7u p99.99=%8u max=%9u ns  >100us=%zu >1ms=%zu", label,
                v.size(), pct(50), pct(90), pct(99), pct(99.9), pct(99.99), v.empty() ? 0 : v.back(), over100us,
                over1ms);
    if (extra_info_demoted >= 0) std::printf("  demoted=%.0f", extra_info_demoted);
    if (saves) std::printf("  saves=%" PRIu64, saves);
    std::printf("\n");
}

// mode 0: zone measured; mode 1: timing only (noise floor)
void latency_run(const char* label, unsigned writers, uint64_t per_thread, int mode, bool concurrent_save) {
    const double npt = svkt::ns_per_tick();
    std::vector<std::vector<uint32_t>> res(writers);
    for (auto& r : res) r.resize(per_thread);
    std::atomic<bool> go{false}, done{false};
    std::atomic<unsigned> ready{0}, finished{0};
    std::atomic<uint64_t> saves{0};
    const auto before = svkt::stats();
    svkt::detail::reset_slow_path_stats();
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < writers; ++t) {
        ts.emplace_back([&, t] {
            svkt::register_thread("bench-lat");
            uint32_t* out = res[t].data();
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            for (uint64_t i = 0; i < per_thread; ++i) {
                const uint64_t a = svkt::now_ticks();
                if (mode == 0) {
                    SVKT_ZONE("bench_lat");
                }
                const uint64_t b = svkt::now_ticks();
                double ns = static_cast<double>(b - a) * npt;
                out[i] = ns > 4e9 ? 4000000000u : static_cast<uint32_t>(ns);
            }
            finished.fetch_add(1);
        });
    }
    std::thread saver;
    if (concurrent_save) {
        saver = std::thread([&] {
            const std::string p = (std::filesystem::temp_directory_path() / "svkt_bench_save.svkt").string();
            while (!go.load()) std::this_thread::yield();
            while (!done.load()) {
                svkt::save(p.c_str());
                saves.fetch_add(1);
            }
            std::error_code ec;
            std::filesystem::remove(p, ec);
        });
    }
    while (ready.load() < writers) std::this_thread::yield();
    go.store(true);
    while (finished.load() < writers) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    done.store(true);
    for (auto& t : ts) t.join();
    if (saver.joinable()) saver.join();
    const auto after = svkt::stats();
    std::vector<uint32_t> all;
    all.reserve(per_thread * writers);
    for (auto& r : res) all.insert(all.end(), r.begin(), r.end());
    print_percentiles(label, all, static_cast<double>(after.events_demoted - before.events_demoted), saves.load());
    const auto sp = svkt::detail::slow_path_stats();
    if (mode == 0)
        std::printf("  %-34s chunk switches=%" PRIu64 " (self-recycled %" PRIu64 ", >100us %" PRIu64
                    ") max switch=%.1f us, chunks dropped (overload) total=%" PRIu64 "\n",
                    "", sp.switches, sp.self_recycles, sp.over_100us, sp.max_switch_ns / 1000.0, sp.chunks_dropped);
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    unsigned max_threads = std::max(1u, std::thread::hardware_concurrency());
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--quick")) quick = true;
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc)
            max_threads = static_cast<unsigned>(std::atoi(argv[++i]));
    }
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.process_name = "svkt_bench";
    if (!svkt::init(cfg)) {
        std::fprintf(stderr, "svkt::init failed\n");
        return 1;
    }
    svkt::register_thread("bench-main");
    const svkt::Stats s0 = svkt::stats();
    std::printf("svkt_bench: ns_per_tick=%.6f (%s), pool chunks=%" PRIu64 " (%.0f MiB), hw threads=%u\n",
                svkt::ns_per_tick(), svkt::ns_per_tick() == 1.0 ? "monotonic clock" : "TSC", s0.chunks_total,
                static_cast<double>(s0.chunks_total) * 32.0 / 1024.0, std::thread::hardware_concurrency());

    single_thread(quick ? 2000000 : 20000000);
    throughput(max_threads, quick ? 0.5 : 1.0);

    const unsigned writers = std::min(4u, std::max(1u, std::thread::hardware_concurrency() / 2));
    const uint64_t per_thread = quick ? 1000000 : 5000000;
    // make sure the pool is full so that every following run demotes continuously
    latency_run("fill pool (zone)", writers, per_thread, 0, false);
    std::printf("\n== Per-event latency of a static zone (%u writer threads, %" PRIu64 " events each) ==\n", writers,
                per_thread);
    latency_run("timing only (noise floor)", writers, per_thread, 1, false);
    latency_run("zone, background demotion", writers, per_thread, 0, false);
    latency_run("zone, demotion + concurrent save", writers, per_thread, 0, true);
    latency_run("timing only + concurrent save", writers, per_thread, 1, true);

    const svkt::Stats s = svkt::stats();
    std::printf("\nstats: written=%" PRIu64 " demoted=%" PRIu64 " discarded=%" PRIu64 " dropped_no_chunk=%" PRIu64
                " dropped_reentrant=%" PRIu64 " chunks_free=%" PRIu64 "/%" PRIu64 "\n",
                s.events_written, s.events_demoted, s.events_discarded, s.events_dropped_no_chunk,
                s.events_dropped_reentrant, s.chunks_free, s.chunks_total);
    svkt::shutdown();
    return 0;
}
