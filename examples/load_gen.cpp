// load_gen: a paced high-rate producer for viewer / reader load testing.
//
//   svkt_example_load_gen [--seconds N] [--port P] [--rate EVENTS_PER_S] [--workers THREADS] [--important-every N]
//                         [--fiber-every N] [--no-discovery]
//
// E.g. the viewer under 200k events/s with a memory budget (the status bar shows the frame time):
//   svkt_example_load_gen --port 47611 --seconds 0 --no-discovery
//   svkt_viewer --connect 127.0.0.1:47611 --no-discovery --memory-budget-mb 200
//
// Each worker thread emits trees of nested static zones (depth 3: 1 tree + 3 stage + 6 step + 1 tail = 11 zones per
// tree) with args on the root, a flow from each tree's root to the same tree's "tail" zone (same thread), a plot
// sample per tree and a message every 1000 trees, paced so that all workers together write about --rate events per
// second (default 200000). With --important-every N, every Nth tree runs inside an Important zone with args and a
// flow point of its own. With --fiber-every N, every Nth tree runs in a fiber of its own that ends with it (a
// coroutine / request layer: thousands of short-lived fiber tracks per second, as in a coroutine-heavy application
// under load).
#include <svkt/coro.hpp>  // FiberScope (--fiber-every)
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kEventsPerTree = 12;  // 11 zones + 1 plot sample (approximate: the flow and the messages are not counted)

// --important-every N: every Nth tree runs inside an Important zone with args and a flow of its own (0 = none). Such
// zones outlive the Normal ones between the viewer's eviction horizons, with their payloads and flow points.
uint64_t g_important_every = 0;
uint64_t g_fiber_every = 0;  // --fiber-every N: every Nth tree in a short-lived fiber of its own (0 = none)

void tree(int index, uint64_t done) {
    const uint64_t fid = svkt::new_flow_id();
    SVKT_ZONE("tree").args("n", done, "worker", index).flow_begin(fid);
    for (int a = 0; a < 3; ++a) {
        SVKT_ZONE("stage");
        for (int b = 0; b < 2; ++b) {
            SVKT_ZONE("step");
        }
    }
    {
        SVKT_ZONE("tail").flow_end(fid);
    }
}

void worker(int index, double trees_per_s) {
    svkt::set_thread_name("load " + std::to_string(index));
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    uint64_t done = 0;
    while (!example::stop_flag().load(std::memory_order_relaxed)) {
        const double due = std::chrono::duration<double>(clk::now() - t0).count() * trees_per_s;
        if (double(done) >= due) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        for (; double(done) < due; ++done) {
            if (g_important_every != 0 && done % g_important_every == 0) {
                const uint64_t ifid = svkt::new_flow_id();
                SVKT_ZONE("important tree", svkt::Level::Important)
                    .args("n", done, "note", "kept longer")
                    .flow_begin(ifid);
                tree(index, done);
            } else if (g_fiber_every != 0 && done % g_fiber_every == 0) {
                svkt::Fiber fiber("request");
                svkt::FiberScope scope(fiber);
                tree(index, done);
            } else {
                tree(index, done);
            }
            SVKT_PLOT("load backlog", due - double(done));
            if (done % 1000 == 0)
                SVKT_MESSAGEF(svkt::Level::Normal, "worker %d: %llu trees", index, (unsigned long long)done);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    double rate = 200000;
    // Strip our own options before the shared parser sees them.
    std::vector<char*> rest{argv[0]};
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--rate") && i + 1 < argc) rate = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--important-every") && i + 1 < argc)
            g_important_every = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--fiber-every") && i + 1 < argc)
            g_fiber_every = std::strtoull(argv[++i], nullptr, 10);
        else rest.push_back(argv[i]);
    }
    example::Options o;
    o.workers = 4;
    if (!example::parse(int(rest.size()), rest.data(), o,
                        " [--rate EVENTS_PER_S] [--workers N] [--important-every N] [--fiber-every N]"))
        return 0;
    example::install_ctrl_c();
    svkt::init(example::make_config(o, "load_gen"));
    example::print_startup("load_gen");
    const int n = std::max(1, o.workers);
    const double trees_per_s = rate / kEventsPerTree / n;
    std::vector<std::thread> threads;
    for (int i = 0; i < n; ++i) threads.emplace_back(worker, i, trees_per_s);
    example::run_for(o.seconds);
    for (auto& t : threads) t.join();
    example::print_stats();
    example::save_and_report(o.save);
    svkt::shutdown();
    return 0;
}
