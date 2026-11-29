// Verifies that recording performs no heap allocation after init (all threads, including the
// background service thread doing demotion), by replacing the global operator new.
#include "svkt_gtest.hpp"

#include "test_common.hpp"

#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

namespace {
std::atomic<bool> g_counting{false};
std::atomic<uint64_t> g_allocs{0};

void* do_alloc(std::size_t n) {
    if (g_counting.load(std::memory_order_relaxed)) g_allocs.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* do_alloc_aligned(std::size_t n, std::size_t al) {
    if (g_counting.load(std::memory_order_relaxed)) g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
#if defined(_MSC_VER)
    void* p = _aligned_malloc(n, al);
#else
    n = (n + al - 1) / al * al;
    void* p = std::aligned_alloc(al, n);
#endif
    if (!p) throw std::bad_alloc();
    return p;
}
void do_free_aligned(void* p) {
#if defined(_MSC_VER)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
}  // namespace

void* operator new(std::size_t n) { return do_alloc(n); }
void* operator new[](std::size_t n) { return do_alloc(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return do_alloc(n);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try {
        return do_alloc(n);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t n, std::align_val_t al) { return do_alloc_aligned(n, static_cast<std::size_t>(al)); }
void* operator new[](std::size_t n, std::align_val_t al) { return do_alloc_aligned(n, static_cast<std::size_t>(al)); }
void* operator new(std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept {
    try {
        return do_alloc_aligned(n, static_cast<std::size_t>(al));
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept {
    try {
        return do_alloc_aligned(n, static_cast<std::size_t>(al));
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { do_free_aligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { do_free_aligned(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { do_free_aligned(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { do_free_aligned(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { do_free_aligned(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { do_free_aligned(p); }

namespace {

void workload(int t, int iterations, svkt::Fiber& fiber, const char* dyn_name) {
    for (int i = 0; i < iterations; ++i) {
        SVKT_ZONE("na_static");
        {
            SVKT_ZONE_NAMED(z, "na_named");
            z.arg("i", i).arg("t", t).arg("s", "string value").arg("d", 1.25).flow_begin(svkt::new_flow_id());
            z.arg("rs", std::string_view(dyn_name)).name(dyn_name);
        }
        {
            SVKT_ZONE("na_chained", svkt::Color{0x40a0ff})
                .args("i", i, "t", t, "s", "string value", "d", 1.25, "rs", std::string_view(dyn_name))
                .flow_begin(svkt::new_flow_id())
                .severity(svkt::Severity::Warning);
        }
        {
            SVKT_ZONE("").name(std::string_view(dyn_name));
        }
        {
            SVKT_ZONE("na_lazy").name([&] { return std::string_view(dyn_name); });
        }
        SVKT_ZONE("na_detail", svkt::Level::Detail);
        SVKT_INSTANT("na_instant").args("k", i);
        SVKT_WARN("na_warn").args("k", i, "s", std::string_view(dyn_name)).flow_end(12345);
        SVKT_PLOT("na_plot", i);
        SVKT_PLOT("", i).name(std::string_view(dyn_name));
        if ((i & 63) == 0) SVKT_MESSAGEF(svkt::Level::Important, "message %d from %d", i, t);
        SVKT_FRAME("na_frame");
        SVKT_FLOW_STEP(12345);
        {
            SVKT_FIBER_ZONE(fiber, "na_fiber_zone");
        }
    }
}

}  // namespace

// no heap allocation on the recording path after init (incl. demotion)
TEST(NoAlloc, NoHeapAllocationOnTheRecordingPathAfterInitInclDemotion) {
    svkt::Config c = svkt_test::test_config();
    c.chunk_size = 4096;
    c.tiers = {{32 * 4096, svkt::Level::Detail}, {16 * 4096, svkt::Level::Normal}, {16 * 4096, svkt::Level::Important}};
    c.reserve_chunks = 4;
    ASSERT_TRUE(svkt::init(c));

    constexpr int kThreads = 4;
    std::vector<svkt::Fiber*> fibers;
    for (int t = 0; t < kThreads; ++t) fibers.push_back(new svkt::Fiber("na fiber"));
    std::atomic<int> warmed{0};
    std::atomic<bool> go{false}, done_flag{false};
    std::atomic<int> finished{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            svkt::register_thread("na-worker");
            workload(t, 10, *fibers[static_cast<size_t>(t)], "na_dyn");  // registers all locs, attaches the thread
            warmed.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            workload(t, 30000, *fibers[static_cast<size_t>(t)], "na_dyn");
            finished.fetch_add(1);
            while (!done_flag.load()) std::this_thread::yield();
        });
    }
    while (warmed.load() < kThreads) std::this_thread::yield();
    const svkt::Stats before = svkt::stats();
    g_counting.store(true);
    go.store(true);
    while (finished.load() < kThreads) std::this_thread::yield();
    // give the service thread time to demote in the background while counting
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
    g_counting.store(false);
    done_flag.store(true);
    for (auto& t : ts) t.join();
    const svkt::Stats after = svkt::stats();
    EXPECT_EQ(g_allocs.load(), 0);
    // Events dropped for lack of a chunk (the background demotion falls behind on a loaded machine) took the
    // recording path too: the window covers them.
    const uint64_t written = after.events_written - before.events_written;
    const uint64_t dropped = after.events_dropped_no_chunk - before.events_dropped_no_chunk;
    EXPECT_GT(written + dropped, 1000000);
    EXPECT_GT(after.events_demoted, before.events_demoted);  // demotion ran during the window
    SVKT_NOTE("allocations during window: " << g_allocs.load() << ", events: " << written << " (+" << dropped
                                            << " dropped), demoted: " << after.events_demoted - before.events_demoted);
    for (auto* f : fibers) delete f;
}
