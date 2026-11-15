// Fiber churn like the soak's IO layer: 4 threads, each creating ~800 fibers/s with lifetimes of 5 ms..1.5 s,
// ~75 alive per thread. Periodically checks how many ALIVE fibers have no metadata (lookup_track unknown).
#include <svkt/svkt.hpp>

#include "core.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace svkt::detail;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    const double secs = argc > 1 ? std::atof(argv[1]) : 20;
    const int nthreads = argc > 2 ? std::atoi(argv[2]) : 4;
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.tiers = {{16ull << 20, svkt::Level::Detail}};
    svkt::init(cfg);
    std::mutex mu;
    std::vector<std::pair<uint64_t, std::string>> alive_snapshot;
    std::atomic<uint64_t> created{0}, unknown_alive{0}, checked_alive{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> th;
    for (int k = 0; k < nthreads; ++k)
        th.emplace_back([&, k] {
            std::mt19937 rng(k + 1);
            std::uniform_int_distribution<int> life_ms(5, 1500);
            std::multimap<Clock::time_point, std::unique_ptr<svkt::Fiber>> live;
            int id = 0;
            auto next_check = Clock::now() + std::chrono::seconds(2);
            while (!stop.load()) {
                // ~800 creations per second
                for (int i = 0; i < 8; ++i) {
                    auto f = std::make_unique<svkt::Fiber>("session " + std::to_string(k) + "/" + std::to_string(id++));
                    {
                        SVKT_FIBER_ZONE(*f, "rx");
                    }
                    live.emplace(Clock::now() + std::chrono::milliseconds(life_ms(rng)), std::move(f));
                    created.fetch_add(1);
                }
                while (!live.empty() && live.begin()->first <= Clock::now()) live.erase(live.begin());
                if (Clock::now() >= next_check) {
                    next_check += std::chrono::seconds(2);
                    for (auto& [t, f] : live) {
                        TrackInfo ti = lookup_track(*G(), f->track_id());
                        checked_alive.fetch_add(1);
                        if (!ti.known) unknown_alive.fetch_add(1);
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    const auto t0 = Clock::now();
    while (std::chrono::duration<double>(Clock::now() - t0).count() < secs) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::printf("t=%4.0f s created %8llu alive(stats) %5u checked-alive %8llu UNKNOWN-alive %8llu\n",
                    std::chrono::duration<double>(Clock::now() - t0).count(), (unsigned long long)created.load(),
                    svkt::stats().fibers, (unsigned long long)checked_alive.load(),
                    (unsigned long long)unknown_alive.load());
        std::fflush(stdout);
    }
    stop.store(true);
    for (auto& t : th) t.join();
    svkt::shutdown();
    return 0;
}
