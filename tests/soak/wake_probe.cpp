// Attribution check for the camera-thread outliers: 4 threads wake at 60 fps (like the soak cameras) and time
// either SVKT_FRAME or an equivalent non-svkt region right after waking (alternating frames).
#include <svkt/svkt.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
volatile uint64_t g_sink = 0;
std::atomic<uint64_t> n_svkt{0}, n_base{0}, o100_svkt{0}, o100_base{0}, o1_svkt{0}, o1_base{0};

int main(int argc, char** argv) {
    const double secs = argc > 1 ? std::atof(argv[1]) : 120;
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    svkt::init(cfg);
    std::atomic<bool> stop{false};
    std::vector<std::thread> th;
    for (int c = 0; c < 4; ++c)
        th.emplace_back([&, c] {
            svkt::set_thread_name("cam " + std::to_string(c));
            const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / 60.0));
            auto next = Clock::now();
            uint64_t k = 0;
            while (!stop.load()) {
                std::this_thread::sleep_until(next);
                next += period;
                const bool use_svkt = (k++ & 1) == 0;
                const auto a = Clock::now();
                if (use_svkt) {
                    SVKT_FRAME("cam");
                } else {
                    for (int i = 0; i < 60; ++i) g_sink = g_sink + static_cast<uint64_t>(i);
                }
                const uint64_t ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - a).count());
                (use_svkt ? n_svkt : n_base).fetch_add(1);
                if (ns > 100000) (use_svkt ? o100_svkt : o100_base).fetch_add(1);
                if (ns > 1000000) (use_svkt ? o1_svkt : o1_base).fetch_add(1);
                for (int z = 0; z < 20; ++z) {
                    SVKT_ZONE("work");
                    for (int i = 0; i < 2000; ++i) g_sink = g_sink + static_cast<uint64_t>(i);
                }
            }
        });
    std::this_thread::sleep_for(std::chrono::duration<double>(secs));
    stop.store(true);
    for (auto& t : th) t.join();
    std::printf("after wake: SVKT_FRAME n %llu >100us %llu >1ms %llu | non-svkt region n %llu >100us %llu >1ms %llu\n",
                (unsigned long long)n_svkt.load(), (unsigned long long)o100_svkt.load(),
                (unsigned long long)o1_svkt.load(), (unsigned long long)n_base.load(),
                (unsigned long long)o100_base.load(), (unsigned long long)o1_base.load());
    svkt::shutdown();
    return 0;
}
