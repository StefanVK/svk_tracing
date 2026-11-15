// Throughput runs with the round-5 slow-path counters (new tree only). usage: tp5 reps seconds threads...
#include <svkt/svkt.hpp>
#include "core.hpp"
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
int main(int argc, char** argv) {
    const int reps = argc > 1 ? std::atoi(argv[1]) : 10;
    const double secs = argc > 2 ? std::atof(argv[2]) : 0.5;
    std::vector<unsigned> ns;
    for (int i = 3; i < argc; ++i) ns.push_back(static_cast<unsigned>(std::atoi(argv[i])));
    if (ns.empty()) ns = {4, 8};
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.process_name = "tp5";
    if (!svkt::init(cfg)) return 1;
    for (int r = 0; r < reps; ++r) {
        for (unsigned n : ns) {
            std::atomic<bool> stop{false};
            std::atomic<unsigned> ready{0};
            std::vector<uint64_t> counts(n * 16, 0);
            std::vector<std::thread> ts;
            const auto before = svkt::stats();
            svkt::detail::reset_slow_path_stats();
            const auto sp0 = svkt::detail::slow_path_stats();
            for (unsigned t = 0; t < n; ++t)
                ts.emplace_back([&, t] {
                    svkt::register_thread("tp");
                    ready.fetch_add(1);
                    uint64_t c = 0;
                    while (!stop.load(std::memory_order_relaxed)) {
                        for (int k = 0; k < 256; ++k) {
                            SVKT_ZONE("tp");
                        }
                        c += 256;
                    }
                    counts[t * 16] = c;
                });
            while (ready.load() < n) std::this_thread::yield();
            auto t0 = std::chrono::steady_clock::now();
            std::this_thread::sleep_for(std::chrono::duration<double>(secs));
            stop.store(true);
            for (auto& t : ts) t.join();
            const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            uint64_t total = 0;
            for (unsigned t = 0; t < n; ++t) total += counts[t * 16];
            const auto after = svkt::stats();
            const auto sp = svkt::detail::slow_path_stats();
            std::printf("T=%u Mz/s %.1f dropped %" PRIu64 " (%.4f%%) selfrec %" PRIu64 " lock_to %" PRIu64
                        " backoff %" PRIu64 " chunks_dropped %" PRIu64 " lost_demote %" PRIu64
                        " maxsw_us %.1f sw>100us %" PRIu64 " drain_max %u headroom %u\n",
                        n, total / dt / 1e6, after.events_dropped_no_chunk - before.events_dropped_no_chunk,
                        100.0 * double(after.events_dropped_no_chunk - before.events_dropped_no_chunk) /
                            double(total ? total : 1),
                        sp.self_recycles - sp0.self_recycles, sp.lock_timeouts, sp.backoff_drops,
                        sp.chunks_dropped - sp0.chunks_dropped, sp.events_lost_demote, sp.max_switch_ns / 1000.0,
                        sp.over_100us, sp.drain_max, sp.headroom);
            std::fflush(stdout);
        }
    }
    svkt::shutdown();
    return 0;
}
