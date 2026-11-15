// Cost of one closed-list drain (pool lock hold) vs the number of chunks closed lock-free since the
// previous acquisition. Writer on one thread, drain timed on another (cross-core headers).
#include <svkt/svkt.hpp>
#include "core.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <thread>
#include <vector>
using namespace svkt::detail;
int main() {
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.process_name = "drain_cost";
    if (!svkt::init(cfg)) return 1;
    Global& g = *G();
    for (uint32_t K : {16u, 64u, 128u, 256u, 450u, 700u}) {
        std::vector<double> us;
        uint32_t dm = 0;
        for (int rep = 0; rep < 7; ++rep) {
            service_pause(true);
            service_run_once();
            {
                g.mu.lock();
                g.mu.unlock();
            }
            reset_slow_path_stats();
            std::atomic<bool> done{false}, leave{false};
            std::thread w([&] {
                svkt::register_thread("w");
                const uint64_t s0 = slow_path_stats().switches;
                while (slow_path_stats().switches - s0 < K)
                    for (int i = 0; i < 256; ++i) {
                        SVKT_ZONE("d");
                    }
                done = true;
                while (!leave.load()) std::this_thread::yield();  // exit takes the lock: after the measurement
            });
            while (!done.load()) std::this_thread::yield();
            const auto t0 = std::chrono::steady_clock::now();
            g.mu.lock();
            g.mu.unlock();
            us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            dm = std::max(dm, slow_path_stats().drain_max);
            leave = true;
            w.join();
            service_pause(false);
        }
        std::sort(us.begin(), us.end());
        std::printf("K=%u drain_max=%u hold us: min %.1f med %.1f max %.1f\n", K, dm, us.front(), us[us.size() / 2],
                    us.back());
    }
    svkt::shutdown();
    return 0;
}
