// Process metrics thread (DESIGN 1.11): "sys.*" counters, their levels, and the thread's lifecycle.
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "test_common.hpp"

#include <svkt/svkt.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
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
#endif

using namespace svkt_test;
using Clock = std::chrono::steady_clock;

namespace {

svkt::Config metrics_config() {
    svkt::Config c = test_config();
    c.metrics_interval_ms = 20;
    c.metrics_important_ms = 100;
    return c;
}

void ensure_init() {
    static bool done = svkt::init(metrics_config());
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
}

struct Series {
    std::vector<const Counter*> all, important;
    double max = -1e300;
};

std::map<std::string, Series> sys_series(const File& f) {
    std::map<std::string, Series> m;
    for (const Counter& c : f.counters) {
        const std::string n = f.loc_name(c.loc);
        if (n.rfind("sys.", 0) != 0) continue;
        Series& s = m[n];
        s.all.push_back(&c);
        if (c.level == static_cast<uint8_t>(svkt::Level::Important)) s.important.push_back(&c);
        s.max = std::max(s.max, c.value);
    }
    return m;
}

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

}  // namespace

// process metrics: sys.* counters on the metrics thread, Detail with an Important one per period
TEST(MetricsPerf, ProcessMetricsSysCountersOnTheMetricsThreadDetailWithAnImportantOnePerPeriod) {
    ensure_init();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    // Busy CPU on this thread, then 64 MiB more resident memory.
    const auto t0 = Clock::now();
    volatile uint64_t x = 1;
    while (ms_since(t0) < 250) x = x * 6364136223846793005ull + 1;
    // Through a volatile pointer: clang removes an allocation whose stores are never read.
    std::unique_ptr<char[]> mem(new char[64u << 20]);
    volatile char* touch = mem.get();
    for (size_t i = 0; i < (64u << 20); i += 4096) touch[i] = static_cast<char>(i);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    const File f = save_and_load("metrics.svkt");
    ASSERT_TRUE(f.errors.empty());
    const auto m = sys_series(f);
#if defined(_WIN32)
    const char* mem_name = "sys.mem.working_set MiB";
    const std::vector<std::string> names = {
        "sys.mem.working_set MiB",  "sys.mem.private MiB", "sys.cpu %",   "sys.cpu.kernel %",  "sys.machine.cpu %",
        "sys.machine.mem.used MiB", "sys.page_faults /s",  "sys.handles", "sys.io.read MiB/s", "sys.io.write MiB/s"};
#else
    const char* mem_name = "sys.mem.rss MiB";
    const std::vector<std::string> names = {"sys.mem.rss MiB",
                                            "sys.mem.anon MiB",
                                            "sys.cpu %",
                                            "sys.cpu.kernel %",
                                            "sys.machine.cpu %",
                                            "sys.machine.mem.used MiB",
                                            "sys.page_faults /s",
                                            "sys.page_faults.major /s",
                                            "sys.ctx_switches.voluntary /s",
                                            "sys.ctx_switches.involuntary /s",
                                            "sys.threads",
                                            "sys.io.read MiB/s",
                                            "sys.io.write MiB/s"};
#endif
    for (const std::string& n : names) {
        SCOPED_TRACE(::testing::Message() << "n = " << n);
        auto it = m.find(n);
        ASSERT_NE(it, m.end());
        const Series& s = it->second;
        // ~650 ms at 20 ms: about 32 samples, an Important one every 100 ms (rates: an extra record). The
        // counts depend on the metrics thread getting the CPU: under parallel ctest load it was seen with 10-14
        // (2026-11-24, 1 of 3 full runs), so the expected counts are a perf gate and only a floor is a plain check.
        SVKT_PERF_EXPECT_GE(s.all.size(), 15u);
        SVKT_PERF_EXPECT_GE(s.important.size(), 4u);
        EXPECT_GE(s.all.size(), 5);
        EXPECT_GE(s.important.size(), 1);
        EXPECT_LE(s.important.size() * 2, s.all.size());
        for (const Counter* c : s.all) {
            EXPECT_GE(c->value, 0);
            EXPECT_EQ(f.track_name(c->track), "svkt-metrics");
        }
        // In time order per metrics thread (after shutdown / init cycles the file holds the samples of several
        // metrics threads, each on a track of its own).
        std::map<uint64_t, uint64_t> last_t;
        for (const Counter* c : s.all) {
            auto prev = last_t.find(c->track);
            if (prev != last_t.end()) {
                EXPECT_GE(c->t, prev->second);
            }
            last_t[c->track] = c->t;
        }
    }
    // The touched 64 MiB show up (the pool and everything else were resident before the first sample).
    const Series& mem_s = m.at(mem_name);
    const Counter* first = *std::min_element(mem_s.all.begin(), mem_s.all.end(),
                                             [](const Counter* a, const Counter* b) { return a->t < b->t; });
    SCOPED_TRACE(::testing::Message() << "first sample = " << first->value);
    SCOPED_TRACE(::testing::Message() << "mem_s.max = " << mem_s.max);
    EXPECT_GE(mem_s.max - first->value, 48.0);
    // One core busy for 250 ms: some 20 ms window reads well above half a core (Windows counts CPU
    // time in 15.6 ms steps, so single windows read 0 or ~78 %). That needs the busy thread to get its
    // core: a wall-time gate (a loaded machine was seen at 47 %); plainly checked only that it shows.
    SCOPED_TRACE(::testing::Message() << "m.at(\"sys.cpu %\").max = " << m.at("sys.cpu %").max);
    SVKT_PERF_EXPECT_GE(m.at("sys.cpu %").max, 50.0);
    EXPECT_GT(m.at("sys.cpu %").max, 0.0);
    // The machine counts this process too: its busiest window reads at least about as much. Tick granularity
    // differs (per thread vs. per CPU), hence the margin.
    EXPECT_GE(m.at("sys.machine.cpu %").max, 40.0);
    // The machine's used RAM holds at least the 64 MiB this process touched (other processes come and go,
    // so no growth is checked). In MiB: a factor 1024 off either way (bytes, kB, GiB) leaves 64 MiB .. 4 TiB.
    const Series& machine_mem = m.at("sys.machine.mem.used MiB");
    SCOPED_TRACE(::testing::Message() << "machine_mem.max = " << machine_mem.max);
    EXPECT_GE(machine_mem.max, 64.0);
    EXPECT_LT(machine_mem.max, 4.0 * 1024 * 1024);
#if !defined(_WIN32)
    EXPECT_GE(m.at("sys.threads").max, 3);  // main, service, metrics
#endif
    EXPECT_NE(x, 0);
}

// The metrics thread stops with shutdown() and comes back with init(), without leaking slots or handles (and
// the test cases after it find the library active as before).
// shutdown / init cycles: the metrics thread stops promptly and keeps one thread slot
TEST(MetricsPerf, ShutdownInitCyclesTheMetricsThreadStopsPromptlyAndKeepsOneThreadSlot) {
    ensure_init();
    svkt::detail::Global& g = *svkt::detail::G();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const uint32_t threads0 = svkt::stats().threads;
#if defined(_WIN32)
    DWORD h0 = 0, h1 = 0;
    GetProcessHandleCount(GetCurrentProcess(), &h0);
#endif
    double worst_ms = 0;
    for (int i = 0; i < 10; ++i) {
        const auto t0 = Clock::now();
        svkt::shutdown();
        worst_ms = std::max(worst_ms, ms_since(t0));
        EXPECT_FALSE(g.metrics.running.load());
        ASSERT_TRUE(svkt::init(metrics_config()));
        EXPECT_TRUE(g.metrics.running.load());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    SVKT_NOTE("slowest shutdown: " << worst_ms << " ms");
    SVKT_PERF_EXPECT_LT(worst_ms, 50.0);
    // The exited metrics threads released their slots (the hand-off may complete at the next pool
    // lock acquisition: give it a moment).
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (svkt::stats().threads != threads0 && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(svkt::stats().threads, threads0);
#if defined(_WIN32)
    GetProcessHandleCount(GetCurrentProcess(), &h1);
    EXPECT_LE(h1, h0 + 4);
#endif
}
