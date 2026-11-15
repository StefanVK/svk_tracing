// Reproduces fiber-table metadata loss: alive fibers whose metadata cannot be looked up.
#include <svkt/svkt.hpp>

#include "core.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace svkt::detail;

static int check_alive(const char* what, std::vector<std::unique_ptr<svkt::Fiber>>& alive) {
    int unknown = 0;
    for (auto& f : alive) {
        TrackInfo ti = lookup_track(*G(), f->track_id());
        if (!ti.known) ++unknown;
    }
    std::printf("%-40s alive %zu, metadata unknown %d, stats().fibers %u\n", what, alive.size(), unknown,
                svkt::stats().fibers);
    return unknown;
}

int main(int argc, char** argv) {
    const int churn_threads = argc > 1 ? std::atoi(argv[1]) : 4;
    const int churn_per_thread = argc > 2 ? std::atoi(argv[2]) : 20000;
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.tiers = {{8ull << 20, svkt::Level::Detail}};
    svkt::init(cfg);

    // Phase 1: a "spawner" thread keeps 300 long-lived fibers, churned one at a time (like a session pool),
    // while worker threads create and destroy short-lived fibers (like per-request tasks).
    std::vector<std::unique_ptr<svkt::Fiber>> alive;
    int sid = 0;
    for (int i = 0; i < 300; ++i) alive.push_back(std::make_unique<svkt::Fiber>("session " + std::to_string(sid++)));
    check_alive("initial", alive);
    std::atomic<bool> stop{false};
    std::vector<std::thread> th;
    for (int k = 0; k < churn_threads; ++k)
        th.emplace_back([&, k] {
            for (int i = 0; i < churn_per_thread && !stop.load(); ++i) {
                svkt::Fiber f("task " + std::to_string(k) + "/" + std::to_string(i));
                SVKT_FIBER_ZONE(f, "work");
            }
        });
    // spawner: replace one session every iteration
    for (int r = 0; r < 20000; ++r) {
        alive[static_cast<size_t>(r % 300)] = std::make_unique<svkt::Fiber>("session " + std::to_string(sid++));
        SVKT_FIBER_ZONE(*alive[static_cast<size_t>(r % 300)], "rx");
    }
    for (auto& t : th) t.join();
    const int u1 = check_alive("after churn", alive);
    // new fibers created now: do they get a table entry?
    std::vector<std::unique_ptr<svkt::Fiber>> fresh;
    for (int i = 0; i < 100; ++i) fresh.push_back(std::make_unique<svkt::Fiber>("fresh " + std::to_string(i)));
    const int u2 = check_alive("fresh fibers created after churn", fresh);
    std::printf("RESULT %s\n", (u1 || u2) ? "METADATA LOST FOR ALIVE FIBERS" : "ok");
    if (argc > 3) std::printf("save %s: %d\n", argv[3], svkt::save(argv[3]) ? 1 : 0);
    svkt::shutdown();
    return 0;
}
