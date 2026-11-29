// Lock-free chunk handoff and the latency rules of the shared pool (DESIGN 1.3): free stack and
// closed list under concurrency, drain order, chunk switches that never wait for a descheduled
// pool-lock holder (bounded spin, R2 backoff), validated listings of writing chunks (stale slot
// publication), close_writing reentrancy, bulk users never parking (R1), the service timer.
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "snapshot.hpp"
#include "test_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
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
using namespace svkt::detail;
namespace rec = svkt::detail::rec;

namespace {

constexpr uint32_t kChunk = 4096;

svkt::Config pool_config() {
    svkt::Config c = test_config();
    c.process_name = "svkt_pool_test";
    c.chunk_size = kChunk;
    c.tiers = {
        {96 * kChunk, svkt::Level::Detail}, {32 * kChunk, svkt::Level::Normal}, {32 * kChunk, svkt::Level::Important}};
    c.reserve_chunks = 16;
    c.max_threads = 64;
    return c;
}

void ensure_init() {
    static bool done = svkt::init(pool_config());
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(svkt::is_active()));
}

constinit svkt::SourceLoc g_locs[4] = {
    {"p0", "f", "test_pool.cpp", 1, 0, svkt::Level::Detail},
    {"p1", "f", "test_pool.cpp", 2, 0, svkt::Level::Normal},
    {"p2", "f", "test_pool.cpp", 3, 0, svkt::Level::Important},
    {"p3", "f", "test_pool.cpp", 4, 0, svkt::Level::Critical},
};

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// Quiescent accounting: every chunk is free or attributed to exactly one tier (limbo empty).
// (Callers pause the service; a pass that was running when it was paused holds a chunk in no tier:
// wait until the service loop has started two more iterations.)
void wait_service_pass_done() {
    Global& g = *G();
    const uint64_t v = g.svc_passes.load();
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (g.svc.running.load() && g.svc_passes.load() < v + 2 && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void check_accounting() {
    Global& g = *G();
    wait_service_pass_done();
    service_run_once();                   // frees limbo chunks nobody pins
    std::lock_guard<PoolMutex> lk(g.mu);  // drains the closed list
    EXPECT_EQ(g.fl.closed_head.load(), kNone);
    EXPECT_EQ(g.limbo_head, kNone);
    uint32_t used = 0;
    for (uint32_t k = 0; k < g.ntiers; ++k) used += g.tiers[k].count.load();
    EXPECT_EQ(used + g.fl.free_count.load(), g.nchunks);
    // the free stack really holds free_count chunks, all Free
    uint32_t n = 0;
    for (uint32_t i = static_cast<uint32_t>(g.fl.free_head.load()); i != kNone && n <= g.nchunks;
         i = g.chunks[i].link.load()) {
        EXPECT_EQ(g.chunks[i].state.load(), ChunkState::Free);
        ++n;
    }
    EXPECT_EQ(n, g.fl.free_count.load());
}

// Writes records on the calling thread until it has switched chunks `switches` times; returns the
// chunks it closed, in close order.
std::vector<uint32_t> write_switches(int switches, int level = 3) {
    ThreadSlot* t = current_slot();
    std::vector<uint32_t> closed;
    if (!t) return closed;
    uint32_t cur = t->chunk.load();
    for (int i = 0; static_cast<int>(closed.size()) < switches && i < 1000000; ++i) {
        svkt_test::instant_args(g_locs[level], "i", i);
        const uint32_t now_c = t->chunk.load();
        if (now_c != cur) {
            if (cur != kNone) closed.push_back(cur);
            cur = now_c;
        }
    }
    return closed;
}

// A thread holding the pool lock (like a bulk user descheduled by the OS while holding it).
class LockHolder {
public:
    explicit LockHolder(Global& g, int hold_ms) : g_(g) {
        t_ = std::thread([this, hold_ms] {
            g_.mu.lock_bulk();
            held_.store(true);
            const auto until = Clock::now() + std::chrono::milliseconds(hold_ms);
            while (Clock::now() < until && !stop_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            g_.mu.unlock();
            released_at_ = Clock::now();  // (after the unlock: any later try finds the lock free)
            released_.store(true);
        });
        while (!held_.load()) std::this_thread::yield();
    }
    ~LockHolder() { join(); }
    void release() { stop_.store(true); }
    void join() {
        if (t_.joinable()) t_.join();
    }
    bool released() const { return released_.load(); }
    Clock::time_point released_at() const { return released_at_; }

private:
    Global& g_;
    std::thread t_;
    std::atomic<bool> held_{false}, stop_{false}, released_{false};
    Clock::time_point released_at_{};
};

// Fills the pool (service paused) until the free stack is empty: every further chunk switch must
// recycle on the application thread.
void exhaust_free_stack() {
    Global& g = *G();
    std::thread([&] {
        for (int i = 0; i < 400000 && g.fl.free_count.load() != 0; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
        for (int i = 0; i < 20000; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
    }).join();
    SVKT_THROW_ON_FAILURE(EXPECT_EQ(g.fl.free_count.load(), 0));
}

// Waits until the service thread has started `n` more loop iterations.
void wait_service_passes(uint64_t n) {
    Global& g = *G();
    const uint64_t v = g.svc_passes.load();
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (g.svc_passes.load() < v + n && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

}  // namespace

// reset_slow_path_stats() under the running service does not read as a huge chunk rate (CONC-2)
TEST(Pool, ResetSlowPathStatsUnderTheRunningServiceDoesNotReadAsAHugeChunkRateCONC2) {
    ensure_init();
    // It needs a service thread that has seen only a low chunk rate (its peak-rate memory is ~10 s, local to the
    // thread): shutdown + init starts a new one, whatever earlier test cases in this process wrote.
    svkt::shutdown();
    ASSERT_TRUE(svkt::init(pool_config()));
    service_pause(false);
    Global& g = *G();
    const uint32_t cap = g.nchunks / 16;
    ASSERT_GT(cap, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the idle period backs off to 16 ms
    std::thread([] { write_switches(1); }).join();                // switch_count > 0 at a low rate
    wait_service_passes(3);                                       // the service has read it
    if (slow_path_stats().headroom >= cap) {
        GTEST_SKIP() << "headroom already at its cap";
    }
    ASSERT_GT(g.switch_count.load(), 0);
    reset_slow_path_stats();
    wait_service_passes(3);
    // Before the fix the pass after the reset computed 0 - N (unsigned wrap) switches: the peak rate
    // pinned the headroom at its cap (and the period at 1 ms) for ~10 s.
    EXPECT_LT(slow_path_stats().headroom, cap);
}

// chunk switches do not need the pool lock while the free stack is non-empty; close order = FIFO order
TEST(Pool, ChunkSwitchesDoNotNeedThePoolLockWhileTheFreeStackIsNonEmptyCloseOrderFIFOOrder) {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    ASSERT_GE(g.fl.free_count.load(), 8);
    std::atomic<int> phase{0};
    std::vector<uint32_t> closed;
    uint64_t dropped = 0, track = 0;
    uint64_t sw0 = 0, sw1 = 0;
    std::thread w([&] {
        ThreadSlot* t = current_slot();  // attach (takes the pool lock) before the lock is held
        track = t->ctx.track.load();
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        const uint64_t d0 = t->n_dropped_no_chunk.load();
        sw0 = g.switch_count.load();
        closed = write_switches(5);
        sw1 = g.switch_count.load();
        dropped = t->n_dropped_no_chunk.load() - d0;
        phase = 3;
        while (phase.load() != 4) std::this_thread::yield();  // exit (pool lock) only after the hold
    });
    while (phase.load() != 1) std::this_thread::yield();
    {
        LockHolder hold(g, 20000);
        phase = 2;
        const auto t0 = Clock::now();
        while (phase.load() != 3 && ms_since(t0) < 15000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_EQ(phase.load(), 3);  // finished while the lock was held
        EXPECT_FALSE(hold.released());
        hold.release();
    }
    // The next acquisition drains them into the tier-0 FIFO in close order (checked below, before
    // the writer exits and closes its current chunk too).
    std::vector<uint32_t> order;
    bool seq_increasing = true, owners_ok = true;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.fl.closed_head.load(), kNone);
        uint64_t last_seq = 0;
        for (uint32_t c = g.tiers[0].head; c != kNone; c = g.chunks[c].next) {
            if (g.chunks[c].close_seq <= last_seq) seq_increasing = false;
            last_seq = g.chunks[c].close_seq;
            if (std::find(closed.begin(), closed.end(), c) != closed.end()) {
                if (g.chunks[c].owner_track.load() != track || g.chunks[c].state.load() != ChunkState::Closed)
                    owners_ok = false;
                order.push_back(c);
            }
        }
    }
    phase = 4;
    w.join();
    EXPECT_GE(sw1 - sw0, 5);
    EXPECT_EQ(dropped, 0);
    ASSERT_EQ(closed.size(), 5);
    EXPECT_TRUE(seq_increasing);
    EXPECT_TRUE(owners_ok);
    EXPECT_EQ(order, closed);
    check_accounting();
    service_pause(false);
}

// concurrent lock-free closes are drained in per-thread order; the drain cost is O(chunks closed)
TEST(Pool, ConcurrentLockFreeClosesAreDrainedInPerThreadOrderTheDrainCostIsOChunksClosed) {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    constexpr int kThreads = 4, kSwitches = 3;
    ASSERT_GE(g.fl.free_count.load(), kThreads * kSwitches + kThreads);
    std::atomic<int> attached{0}, wrote{0};
    std::atomic<bool> go{false}, leave{false};
    std::vector<std::vector<uint32_t>> closed(kThreads);
    std::vector<uint64_t> tracks(kThreads);
    std::vector<std::thread> ts;
    for (int i = 0; i < kThreads; ++i)
        ts.emplace_back([&, i] {
            tracks[i] = current_slot()->ctx.track.load();
            attached.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            closed[i] = write_switches(kSwitches);
            wrote.fetch_add(1);
            while (!leave.load()) std::this_thread::yield();  // exit (pool lock) only after the measurement
        });
    while (attached.load() != kThreads) std::this_thread::yield();
    reset_slow_path_stats();
    uint64_t hold_us = 0;
    {
        LockHolder hold(g, 20000);
        go = true;
        while (wrote.load() != kThreads) std::this_thread::yield();
        hold.release();
        hold.join();
        // The first acquisition after the hold drains all of them.
        const auto t0 = Clock::now();
        g.mu.lock();
        g.mu.unlock();
        hold_us = static_cast<uint64_t>(ms_since(t0) * 1000.0);
    }
    const SlowPathStats st = slow_path_stats();
    SVKT_NOTE("drained " << st.drain_max << " chunks in one acquisition (" << hold_us << " us incl. the lock)");
    EXPECT_GE(st.drain_max, static_cast<uint32_t>(kThreads * kSwitches));
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        std::map<uint64_t, std::vector<uint32_t>> fifo_by_owner;
        for (uint32_t c = g.tiers[0].head; c != kNone; c = g.chunks[c].next)
            fifo_by_owner[g.chunks[c].owner_track.load()].push_back(c);
        for (int i = 0; i < kThreads; ++i) {
            std::vector<uint32_t> mine;
            for (uint32_t c : fifo_by_owner[tracks[i]])
                if (std::find(closed[i].begin(), closed[i].end(), c) != closed[i].end()) mine.push_back(c);
            EXPECT_EQ(mine, closed[i]);
        }
    }
    leave = true;
    for (auto& t : ts) t.join();
    check_accounting();
    service_pause(false);
}

// chunk switch never waits for a descheduled pool-lock holder; failed switches back off (R2)
TEST(PoolPerf, ChunkSwitchNeverWaitsForADescheduledPoolLockHolderFailedSwitchesBackOffR2) {
    // The free stack is empty (service paused, pool full), so every chunk switch has to recycle on
    // the application thread and needs the pool lock, which another thread holds for 200 ms
    // (a bulk user descheduled by the OS). Every event must return quickly (dropped and counted),
    // and the thread must not spin for the lock on every event: after a failed switch it backs off.
    ensure_init();
    service_pause(true);
    // A maintenance pass started before the pause (previous test case) would still be running,
    // blocked on the holder, and after the release would win most single tries of the backed-off
    // writer with its stream of short holds (bulk users do not see a single try as a waiter).
    wait_service_pass_done();
    Global& g = *G();
    exhaust_free_stack();
    const SlowPathStats st0 = slow_path_stats();
    const svkt::Stats s0 = svkt::stats();
    std::atomic<int> phase{0};
    double max_emit_us = 0, slow_sum_us = 0, hold_ms = 0, last_drop_after_release_ms = -1;
    Clock::time_point last_drop_start{};  // start of the last dropped emit
    uint64_t events_during_hold = 0, drops_during_hold = 0;
    std::thread w([&] {
        ThreadSlot* t = current_slot();
        svkt_test::instant_args(g_locs[3], "i", -1);
        phase = 1;
        while (phase.load() < 2) std::this_thread::yield();
        phase = 3;
        const auto t_start = Clock::now();
        bool released_seen = false;
        Clock::time_point t_rel{};
        for (int i = 0;; ++i) {
            const uint64_t d0 = t->n_dropped_no_chunk.load(std::memory_order_relaxed);
            const auto a = Clock::now();
            svkt_test::instant_args(g_locs[i % 4], "i", i);
            const auto b = Clock::now();
            const bool dropped = t->n_dropped_no_chunk.load(std::memory_order_relaxed) != d0;
            if (dropped) last_drop_start = a;
            const double us = std::chrono::duration<double, std::micro>(b - a).count();
            if (!released_seen) {
                max_emit_us = std::max(max_emit_us, us);
                if (us > 20.0) slow_sum_us += us;
                ++events_during_hold;
                drops_during_hold += dropped;
                if (phase.load() == 4) {
                    released_seen = true;
                    t_rel = Clock::now();
                    hold_ms = std::chrono::duration<double, std::milli>(t_rel - t_start).count();
                }
            } else {
                if (dropped) last_drop_after_release_ms = std::chrono::duration<double, std::milli>(b - t_rel).count();
                if (b - t_rel > std::chrono::milliseconds(30)) break;
            }
            // ~2 us between events (an application doing work between events)
            const auto until = Clock::now() + std::chrono::microseconds(2);
            while (Clock::now() < until) {
            }
        }
    });
    while (phase.load() != 1) std::this_thread::yield();
    Clock::time_point released_at{};
    {
        LockHolder hold(g, 200);
        phase = 2;
        hold.join();
        released_at = hold.released_at();
        phase = 4;
    }
    w.join();
    // R2 makes no spin inside the backoff window, but still one single try per switch: the drops
    // end as soon as the holder has released the lock, not when the (up to 2 ms) window ends.
    const double drop_start_after_release_us =
        std::chrono::duration<double, std::micro>(last_drop_start - released_at).count();
    const SlowPathStats st1 = slow_path_stats();
    const svkt::Stats s1 = svkt::stats();
    SVKT_NOTE("hold " << hold_ms << " ms: " << events_during_hold << " events, " << drops_during_hold
                      << " dropped, max emit " << max_emit_us << " us, time in slow emits " << slow_sum_us / 1000.0
                      << " ms; lock timeouts " << st1.lock_timeouts - st0.lock_timeouts << ", backoff drops "
                      << st1.backoff_drops - st0.backoff_drops << ", last drop " << last_drop_after_release_ms
                      << " ms after release (dropped emit started " << drop_start_after_release_us << " us after it)");
    SVKT_PERF_EXPECT_LT(max_emit_us, 5000.0);
    SVKT_PERF_EXPECT_LT(slow_sum_us, 0.10 * hold_ms * 1000.0);  // duty cycle of spinning for the lock <= 10%
    EXPECT_GT(st1.lock_timeouts, st0.lock_timeouts);
    EXPECT_GT(st1.backoff_drops, st0.backoff_drops);
    EXPECT_GT(s1.events_dropped_no_chunk, s0.events_dropped_no_chunk);
    EXPECT_GT(drops_during_hold, 0);
    SVKT_PERF_EXPECT_LT(last_drop_after_release_ms, 5.0);  // recording resumes within the backoff bound
    // No emit that started after the release is dropped (50 us of slack for clock reads).
    SVKT_PERF_EXPECT_LT(drop_start_after_release_us, 50.0);
    check_accounting();
    service_pause(false);
}

// free stack: concurrent pop / push never hands one chunk to two threads (lock-free stress)
TEST(Pool, FreeStackConcurrentPopPushNeverHandsOneChunkToTwoThreadsLockFreeStress) {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    const uint64_t secs = stress_seconds(2);
    std::vector<std::atomic<uint32_t>> owner(g.nchunks);
    for (auto& o : owner) o.store(0);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> dup{0}, ops{0};
    std::vector<std::thread> ts;
    for (uint32_t id = 1; id <= 4; ++id)
        ts.emplace_back([&, id] {
            std::vector<uint32_t> held;
            uint64_t n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const uint32_t c = pop_free(g);
                if (c != kNone) {
                    uint32_t expect = 0;
                    if (!owner[c].compare_exchange_strong(expect, id)) dup.fetch_add(1);
                    held.push_back(c);
                }
                if (c == kNone || held.size() > 3) {
                    for (uint32_t h : held) {
                        owner[h].store(0);
                        if ((n++ & 1) == 0) {
                            free_push(g, h);  // exclusive owner, header untouched (still Free)
                        } else {
                            std::lock_guard<PoolMutex> lk(g.mu);
                            push_free_locked(g, h);
                        }
                    }
                    held.clear();
                }
                ops.fetch_add(1, std::memory_order_relaxed);
            }
            for (uint32_t h : held) {
                owner[h].store(0);
                free_push(g, h);
            }
        });
    // Concurrently: a writer closing / opening chunks lock-free, and lock acquisitions draining.
    std::thread writer([&] {
        for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
    });
    std::thread drainer([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            g.mu.lock();
            g.mu.unlock();
            service_run_once();
        }
    });
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    stop = true;
    for (auto& t : ts) t.join();
    writer.join();
    drainer.join();
    SVKT_NOTE(ops.load() << " pop/push operations in " << secs << " s");
    EXPECT_EQ(dup.load(), 0);
    check_accounting();
    service_pause(false);
}

// a slot naming a chunk its owner closed, that was recycled and re-opened by another writer, is not listed
TEST(Pool, ASlotNamingAChunkItsOwnerClosedThatWasRecycledAndReOpenedByAnotherWriterIsNotListed) {
    // Writer A is preempted between the closed-list push and the unpublish of ThreadSlot::chunk
    // (test hook). Meanwhile its chunk X is drained, recycled and re-opened by writer B without the
    // lock. Listings must not attribute X to A (the streamer would stream B's chunk as A's).
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    static std::atomic<std::thread::id> armed{};
    static std::atomic<int> parked{0};
    static std::atomic<uint32_t> parked_idx{kNone};
    static std::atomic<bool> unpark{false};
    armed = std::thread::id{};
    parked = 0;
    unpark = false;
    g_close_test_hook.store(+[](uint32_t idx) {
        if (armed.load() != std::this_thread::get_id()) return;
        parked_idx = idx;
        parked = 1;
        while (!unpark.load()) std::this_thread::yield();
    });
    uint64_t ta = 0;
    uint32_t a_slot = 0;
    std::thread a([&] {
        ThreadSlot* t = current_slot();
        ta = t->ctx.track.load();
        a_slot = t->index;
        for (int i = 0; i < 20; ++i)
            svkt_test::instant_args(g_locs[0], "a", 1000000 + i);  // Detail: unqualified for tier 1
        armed = std::this_thread::get_id();
        flush_current_thread();  // parks inside close_writing
    });
    while (!parked.load()) std::this_thread::yield();
    const uint32_t x = parked_idx.load();
    ASSERT_NE(x, kNone);
    {
        std::lock_guard<PoolMutex> lk(g.mu);  // drains X into the tier-0 FIFO
        EXPECT_EQ(g.chunks[x].state.load(), ChunkState::Closed);
        EXPECT_EQ(g.slots[a_slot].chunk.load(), x);  // stale publication
    }
    // Recycle tier 0 up to and including X (the others are returned to the free stack first).
    bool x_freed = false;
    for (int i = 0; i < 1000 && !x_freed; ++i) {
        uint32_t freed = kNone;
        const ReclaimResult r = reclaim_step(g, 0, Wait::Block, &freed);
        if (r == ReclaimResult::Failed) break;
        if (r != ReclaimResult::Freed) continue;
        if (freed == x) x_freed = true;
        else {
            std::lock_guard<PoolMutex> lk(g.mu);
            push_free_locked(g, freed);
        }
    }
    ASSERT_TRUE(x_freed);
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        push_free_locked(g, x);  // top of the free stack
    }
    // Writer B attaches: pops X and re-opens it without the lock.
    std::atomic<int> b_phase{0};
    uint64_t tb = 0;
    std::thread b([&] {
        ThreadSlot* t = current_slot();
        tb = t->ctx.track.load();
        for (int i = 0; i < 20; ++i) svkt_test::instant_args(g_locs[3], "b", 2000000 + i);
        EXPECT_EQ(t->chunk.load(), x);
        b_phase = 1;
        while (b_phase.load() != 2) std::this_thread::yield();
    });
    while (b_phase.load() != 1) std::this_thread::yield();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.slots[a_slot].chunk.load(), x);  // A still parked: stale
        uint32_t gen = 0;
        uint64_t owner = 0;
        EXPECT_EQ(writing_chunk_locked(g, a_slot, &gen, &owner), kNone);
        const uint32_t b_slot = static_cast<uint32_t>(tb & (kMaxThreadsLimit - 1));
        EXPECT_EQ(writing_chunk_locked(g, b_slot, &gen, &owner), x);
        EXPECT_EQ(owner, tb);
    }
    int listed_x = 0;
    for (const ChunkRef& r : list_writing(g)) listed_x += r.idx == x;
    EXPECT_EQ(listed_x, 1);  // once (for B), not twice
    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    size_t b_recs = 0, misattributed = 0;
    for (const auto& ch : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            rec::PayloadReader pr(v.payload, v.payload_len);
            rec::Item it;
            while (pr.next(it))
                if (it.tag == rec::TagArg && it.str == "b") {
                    ++b_recs;
                    if (v.src != tb) ++misattributed;
                }
        }
    }
    EXPECT_EQ(b_recs, 20);
    EXPECT_EQ(misattributed, 0);
    unpark = true;
    a.join();
    b_phase = 2;
    b.join();
    g_close_test_hook.store(nullptr);
    check_accounting();
    service_pause(false);
}

// a recording signal handler inside close_writing is dropped as reentrant (no double push)
TEST(Pool, ARecordingSignalHandlerInsideCloseWritingIsDroppedAsReentrantNoDoublePush) {
    ensure_init();
    service_pause(true);
    static std::atomic<std::thread::id> armed{};
    static std::atomic<int> calls{0};
    armed = std::thread::id{};
    calls = 0;
    g_close_test_hook.store(+[](uint32_t) {
        if (armed.load() != std::this_thread::get_id()) return;
        calls.fetch_add(1);
        svkt_test::instant_args(g_locs[3], "sig", 1);  // "signal handler" recording right now
    });
    uint64_t reentrant = 0;
    std::thread([&] {
        ThreadSlot* t = current_slot();
        for (int i = 0; i < 10; ++i) svkt_test::instant_args(g_locs[3], "i", i);
        const uint64_t r0 = t->n_dropped_reentrant.load();
        armed = std::this_thread::get_id();
        flush_current_thread();
        armed = std::thread::id{};
        reentrant = t->n_dropped_reentrant.load() - r0;
        for (int i = 0; i < 10; ++i) svkt_test::instant_args(g_locs[3], "i", i);  // new chunk, fine
    }).join();
    g_close_test_hook.store(nullptr);
    EXPECT_EQ(calls.load(), 1);
    EXPECT_EQ(reentrant, 1);
    check_accounting();  // a double push would make the closed list cyclic (the drain would hang)
    service_pause(false);
}

namespace {
constinit svkt::SourceLoc g_reg_outer{"reg outer", "f", "test_pool.cpp", 10, 0, svkt::Level::Critical};
constinit svkt::SourceLoc g_reg_inner{"reg inner", "f", "test_pool.cpp", 11, 0, svkt::Level::Critical};
}  // namespace

// a recording signal handler inside a location registration records under the fallback location
TEST(Pool, ARecordingSignalHandlerInsideALocationRegistrationRecordsUnderTheFallbackLocation) {
    // First use of a site takes the location table's mutex (loc_id_slow). A handler that interrupts that and
    // records at a site of its own never used before must not lock the mutex again (not recursive: a hang).
    ensure_init();
    Global& g = *G();
    ASSERT_NE(g.reentrant_loc, 0);
    ASSERT_NE(g.reentrant_loc, g.overflow_loc);
    LocEntry le;
    ASSERT_TRUE(get_loc(g, g.reentrant_loc, le));
    EXPECT_EQ(std::string(le.name), "<svkt: site first used in a signal handler>");
    static std::atomic<std::thread::id> armed{};
    static std::atomic<int> calls{0};
    armed = std::thread::id{};
    calls = 0;
    g_loc_reg_test_hook.store(+[] {
        if (armed.load() != std::this_thread::get_id() || calls.fetch_add(1) != 0) return;
        svkt::detail::instant(g_reg_inner, nullptr);  // "signal handler" recording right now, at a new site
    });
    uint64_t track = 0;
    bool done = false;
    std::thread th([&] {
        if (!current_slot()) return;  // attached first: the registration below is the only slow path
        track = current_track();
        armed = std::this_thread::get_id();
        svkt::detail::instant(g_reg_outer, nullptr);
        armed = std::thread::id{};
        done = true;
    });
    // A hang (the bug) would block this join: ctest's timeout reports it.
    th.join();
    g_loc_reg_test_hook.store(nullptr);
    ASSERT_TRUE(done);
    EXPECT_EQ(calls.load(), 1);
    const uint32_t outer_id = g_reg_outer.id.load();
    EXPECT_NE(outer_id, 0);
    EXPECT_NE(outer_id, g.reentrant_loc);
    EXPECT_EQ(g_reg_inner.id.load(), 0);  // the fallback is not cached: a later use registers the site
    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    int outer_recs = 0, fallback_recs = 0;
    for (const auto& ch : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            if (v.src != track || v.kind != static_cast<uint8_t>(svkt::proto::Rec::Instant)) continue;
            outer_recs += v.loc == outer_id;
            fallback_recs += v.loc == g.reentrant_loc;
        }
    }
    EXPECT_EQ(outer_recs, 1);
    EXPECT_EQ(fallback_recs, 1);
    svkt::detail::instant(g_reg_inner, nullptr);  // an ordinary use now
    EXPECT_NE(g_reg_inner.id.load(), 0);
    EXPECT_NE(g_reg_inner.id.load(), g.reentrant_loc);
}

// bulk users (service, snapshot) sleep-poll instead of parking on a lock an application thread holds (R1)
TEST(Pool, BulkUsersServiceSnapshotSleepPollInsteadOfParkingOnALockAnApplicationThreadHoldsR1) {
    ensure_init();
    service_pause(false);
    Global& g = *G();
    const uint64_t parks0 = g.mu.parks();
    const uint64_t sleeps0 = g.mu.bulk_sleeps();
    std::atomic<bool> held{false}, done{false};
    std::thread app([&] {
        // an application thread holding the pool lock and a tier mutex (its copy step), descheduled
        while (!g.mu.try_lock()) {
        }
        g.tiers[1].mu.lock();
        held = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        g.tiers[1].mu.unlock();
        g.mu.unlock();
    });
    while (!held.load()) std::this_thread::yield();
    std::thread snap([&] {
        Snapshot s;
        EXPECT_TRUE(take_snapshot(s));
        done = true;
    });
    service_run_once();  // bulk path on this thread too
    snap.join();
    app.join();
    EXPECT_TRUE(done.load());
    EXPECT_GT(g.mu.bulk_sleeps(), sleeps0);
    EXPECT_EQ(g.mu.parks(), parks0);  // only lock() may park; nobody used it here
}

// service thread: idle polling backs off, a writer that runs low needs no wake-up syscall
TEST(Pool, ServiceThreadIdlePollingBacksOffAWriterThatRunsLowNeedsNoWakeUpSyscall) {
    ensure_init();
    service_pause(false);
    Global& g = *G();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let the period back off
    const uint64_t p0 = g.svc_passes.load();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint64_t idle = g.svc_passes.load() - p0;
    SVKT_NOTE("idle service passes per second: " << idle);
    EXPECT_LT(idle, 100);
    // A sustained chunk rate is served from the free stack (report; timing-dependent).
    reset_slow_path_stats();
    std::thread([] {
        const auto until = Clock::now() + std::chrono::milliseconds(500);
        for (int i = 0; Clock::now() < until; ++i) {
            svkt_test::instant_args(g_locs[i % 4], "i", i);
            if ((i & 63) == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }).join();
    const SlowPathStats st = slow_path_stats();
    SVKT_NOTE("500 ms writer: " << st.switches << " switches, " << st.self_recycles << " self-recycles, headroom "
                                << st.headroom << ", max switch " << st.max_switch_ns / 1000.0 << " us");
    EXPECT_GT(st.switches, 0);
}

namespace {
// Slot name, read under the pool lock (as lookup_track does).
std::string slot_name(Global& g, uint32_t idx) {
    std::lock_guard<PoolMutex> lk(g.mu);
    return std::string(g.slots[idx].name);
}

// Turns the opt-in non-parking implicit attach on for one test case (default: off).
struct NeverWaitAttach {
    NeverWaitAttach() { g_attach_never_waits.store(true); }
    ~NeverWaitAttach() { g_attach_never_waits.store(false); }
    NeverWaitAttach(const NeverWaitAttach&) = delete;
    NeverWaitAttach& operator=(const NeverWaitAttach&) = delete;
};
}  // namespace

// by default a thread's first event waits for a busy pool lock and is recorded, not dropped (CA-1)
TEST(Pool, ByDefaultAThreadsFirstEventWaitsForABusyPoolLockAndIsRecordedNotDroppedCA1) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    ASSERT_FALSE(g_attach_never_waits.load());
    {
        std::lock_guard<PoolMutex> lk(g.mu);
    }  // retire pending exits of earlier threads
    const svkt::Stats s0 = svkt::stats();
    std::atomic<bool> started{false}, done{false};
    std::thread w;
    uint64_t t_held = 0;
    uint32_t idx = kNone;
    {
        LockHolder hold(g, 5000);
        w = std::thread([&] {
            started = true;
            svkt_test::instant_args(g_locs[3], "first", 1);
            if (ThreadSlot* t = current_slot()) idx = t->index;  // attached by the event
            done = true;
        });
        while (!started.load()) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        EXPECT_FALSE(done.load());  // still waiting for the lock (not dropped after a short spin)
        t_held = svkt::detail::now();
        hold.release();
    }
    w.join();
    const svkt::Stats s1 = svkt::stats();
    EXPECT_TRUE(done.load());
    ASSERT_NE(idx, kNone);
    {
        // t_create is sampled under the lock, after the wait (Streamer::start's t_create rule).
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_GT(g.slots[idx].t_create.load(), t_held);
    }
    EXPECT_EQ(s1.events_dropped_no_chunk, s0.events_dropped_no_chunk);
    EXPECT_GE(s1.events_written - s0.events_written, 1);
    service_pause(false);
}

// ~Fiber on a thread without a slot never parks on a busy pool lock, also with the waiting default (7)
TEST(Pool, FiberOnAThreadWithoutASlotNeverParksOnABusyPoolLockAlsoWithTheWaitingDefault7) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    ASSERT_FALSE(g_attach_never_waits.load());
    auto f = std::make_unique<svkt::Fiber>("pool-fiber");
    ASSERT_TRUE(svkt::detail::fiber_enter(*f));
    svkt_test::instant_args(g_locs[3], "in fiber", 1);  // a record: ~Fiber writes a FiberEnd
    svkt::detail::fiber_leave();
    const uint64_t lost0 = g.fiber_meta_lost.load();
    const uint64_t parks0 = g.mu.parks();
    const uint32_t threads0 = g.active_threads.load();
    double destroy_ms = 0;
    {
        LockHolder hold(g, 5000);
        std::thread([&] {
            const auto t0 = Clock::now();
            f.reset();  // this thread has no slot: ~Fiber's attach must not wait for the holder
            destroy_ms = ms_since(t0);
        }).join();
        EXPECT_FALSE(hold.released());
        hold.release();
    }
    SVKT_NOTE("~Fiber with the pool lock held took " << destroy_ms << " ms");
    EXPECT_LT(destroy_ms, 1000.0);
    EXPECT_EQ(g.fiber_meta_lost.load(), lost0 + 1);  // its FiberEnd is counted as lost
    EXPECT_EQ(g.mu.parks(), parks0);
    EXPECT_EQ(g.active_threads.load(), threads0);
    service_pause(false);
}

// g_attach_never_waits: inside the attach backoff each event tries once; attach right after the release
TEST(Pool, GAttachNeverWaitsInsideTheAttachBackoffEachEventTriesOnceAttachRightAfterTheRelease) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    NeverWaitAttach never_wait;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
    }  // retire pending exits of earlier threads
    const uint32_t threads0 = g.active_threads.load();
    std::atomic<int> phase{0};
    bool attached_first = true, attached_second = false;
    g.mu.lock();
    std::thread w([&] {
        svkt_test::instant_args(g_locs[3], "first", 1);  // spins 50 us, fails: 200 us backoff
        attached_first = g.active_threads.load() > threads0;
        phase = 1;
        while (phase.load() != 2) {
        }
        // Inside the backoff window (unless this thread was descheduled for 200 us): one try, which
        // finds the lock free and attaches. Before: the event was dropped without a try.
        svkt_test::instant_args(g_locs[3], "second", 2);
        attached_second = g.active_threads.load() > threads0;
    });
    while (phase.load() != 1) {
    }
    g.mu.unlock();
    phase = 2;
    w.join();
    EXPECT_FALSE(attached_first);
    EXPECT_TRUE(attached_second);
    service_pause(false);
}

// a thread's first event never parks on a busy pool lock: dropped and counted, attach after the release (5a)
TEST(PoolPerf, AThreadsFirstEventNeverParksOnABusyPoolLockDroppedAndCountedAttachAfterTheRelease5a) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    NeverWaitAttach never_wait;  // opt-in (default: the implicit attach waits)
    {
        std::lock_guard<PoolMutex> lk(g.mu);
    }  // retire pending exits of earlier threads
    const svkt::Stats s0 = svkt::stats();
    const uint32_t threads0 = g.active_threads.load();
    const uint64_t parks0 = g.mu.parks();
    std::atomic<int> phase{0};
    double max_us = 0;
    int during = 0, after = 0;
    bool attached = false;
    std::thread w;
    {
        LockHolder hold(g, 5000);
        w = std::thread([&] {
            for (; during < 50; ++during) {
                const auto a = Clock::now();
                svkt_test::instant_args(g_locs[3], "first", during);
                max_us = std::max(max_us, std::chrono::duration<double, std::micro>(Clock::now() - a).count());
                const auto until = Clock::now() + std::chrono::microseconds(20);
                while (Clock::now() < until) {
                }
            }
            phase = 1;
            while (phase.load() != 2) std::this_thread::yield();
            // After the release: attaches once its backoff (<= 2 ms) has expired.
            const auto t0 = Clock::now();
            while (!attached && ms_since(t0) < 2000) {
                svkt_test::instant_args(g_locs[3], "after", after++);
                attached = g.active_threads.load() > threads0;
            }
            for (int i = 0; i < 10; ++i) svkt_test::instant_args(g_locs[3], "attached", i);
            phase = 3;
            while (phase.load() != 4) std::this_thread::yield();
        });
        while (phase.load() != 1) std::this_thread::yield();
        EXPECT_EQ(g.active_threads.load(), threads0);  // no slot while the lock was held
        hold.release();
    }
    const svkt::Stats s1 = svkt::stats();
    phase = 2;
    while (phase.load() != 3) std::this_thread::yield();
    const svkt::Stats s2 = svkt::stats();
    phase = 4;
    w.join();
    SVKT_NOTE("50 events during the hold: max " << max_us << " us each; attached after " << after << " more events");
    SVKT_PERF_EXPECT_LT(max_us, 5000.0);  // before: the first event parked until the holder released the lock
    EXPECT_EQ(g.mu.parks(), parks0);
    EXPECT_EQ(s1.events_dropped_no_chunk - s0.events_dropped_no_chunk, 50);  // every event accounted
    EXPECT_TRUE(attached);
    EXPECT_GE(s2.events_written - s1.events_written, 10);
    service_pause(false);
}

// set_thread_name never parks on a busy pool lock: applied at the next chunk switch or at exit (5b)
TEST(PoolPerf, SetThreadNameNeverParksOnABusyPoolLockAppliedAtTheNextChunkSwitchOrAtExit5b) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    const uint64_t parks0 = g.mu.parks();
    std::atomic<int> phase{0};
    uint32_t idx = 0;
    double rename_us = 0;
    bool pending_after_rename = false;
    int switches_needed = 0;
    std::thread w([&] {
        ThreadSlot* t = current_slot();
        idx = t->index;
        svkt::set_thread_name("rename-a");  // lock free: applied at once
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        const auto a = Clock::now();
        svkt::set_thread_name("rename-b");  // the lock is held: deferred
        rename_us = std::chrono::duration<double, std::micro>(Clock::now() - a).count();
        pending_after_rename = t->name_pending != 0;
        phase = 3;
        while (phase.load() != 4) std::this_thread::yield();
        while (t->name_pending && switches_needed < 1000) {  // applied at a chunk switch (one try each)
            write_switches(1);
            ++switches_needed;
        }
        phase = 5;
        while (phase.load() != 6) std::this_thread::yield();
        svkt::set_thread_name("rename-c");  // deferred again; then the thread exits with the lock free
        phase = 7;
        while (phase.load() != 8) std::this_thread::yield();
    });
    while (phase.load() != 1) std::this_thread::yield();
    EXPECT_EQ(slot_name(g, idx), "rename-a");
    uint32_t ver0 = 0;
    {
        LockHolder hold(g, 5000);
        phase = 2;
        while (phase.load() != 3) std::this_thread::yield();
        hold.release();
    }
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(std::string(g.slots[idx].name), "rename-a");  // not applied yet
        ver0 = g.slots[idx].name_version;
    }
    phase = 4;
    while (phase.load() != 5) std::this_thread::yield();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(std::string(g.slots[idx].name), "rename-b");
        EXPECT_EQ(g.slots[idx].name_version, ver0 + 1);
    }
    {
        LockHolder hold(g, 5000);
        phase = 6;
        while (phase.load() != 7) std::this_thread::yield();
        hold.release();
    }
    phase = 8;
    w.join();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.slots[idx].state.load(), SlotState::Exited);
        EXPECT_EQ(std::string(g.slots[idx].name), "rename-c");  // applied by the exit
    }
    SVKT_NOTE("deferred rename took " << rename_us << " us, applied after " << switches_needed << " chunk switches");
    EXPECT_TRUE(pending_after_rename);
    SVKT_PERF_EXPECT_LT(rename_us, 5000.0);  // before: parked until the holder released the lock
    EXPECT_GE(switches_needed, 1);
    EXPECT_LT(switches_needed, 1000);
    EXPECT_EQ(g.mu.parks(), parks0);
    service_pause(false);
}

// a thread exiting while the pool lock is held returns at once; the next acquisition retires its slot (5c)
TEST(Pool, AThreadExitingWhileThePoolLockIsHeldReturnsAtOnceTheNextAcquisitionRetiresItsSlot5c) {
    ensure_init();
    service_pause(true);
    wait_service_pass_done();
    Global& g = *G();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
    }  // retire pending exits of earlier threads
    const uint32_t threads0 = g.active_threads.load();
    std::atomic<int> phase{0};
    uint32_t idx = 0;
    uint64_t track = 0, last_seq = 0;
    double exit_ms = 0;
    uint32_t epoch0 = 0;
    uint64_t t_held = 0;
    std::thread w([&] {
        ThreadSlot* t = current_slot();  // attach before the hold
        idx = t->index;
        track = t->ctx.track.load();
        for (int i = 0; i < 100; ++i) svkt_test::instant_args(g_locs[3], "x", i);
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        for (int i = 0; i < 10; ++i) svkt_test::instant_args(g_locs[3], "y", i);
        svkt::set_thread_name("exiting-d");  // deferred (lock held): handed off with the slot
        last_seq = t->seq;
        phase = 3;
    });
    while (phase.load() != 1) std::this_thread::yield();
    {
        LockHolder hold(g, 20000);
        phase = 2;
        while (phase.load() != 3) std::this_thread::yield();
        const auto t0 = Clock::now();
        w.join();
        exit_ms = ms_since(t0);
        EXPECT_FALSE(hold.released());
        EXPECT_EQ(g.slots[idx].state.load(), SlotState::Active);  // handed off, not retired yet
        epoch0 = g.slot_epoch.load();
        t_held = svkt::detail::now();  // after the exit, during the hold (CA-2: like Streamer::start)
        hold.release();
    }
    {
        std::lock_guard<PoolMutex> lk(g.mu);  // the next acquisition retires it
        const ThreadSlot& s = g.slots[idx];
        EXPECT_EQ(s.state.load(), SlotState::Exited);
        EXPECT_EQ(s.ctx.track.load(), track);
        EXPECT_EQ(s.seq, last_seq);
        EXPECT_NE(s.t_exit, 0);
        // Sampled by the retiring holder, under the lock: later than any earlier hold's now(), so
        // the streamer's 't_exit <= hist_start means exited before the connection' holds.
        EXPECT_GT(s.t_exit, t_held);
        EXPECT_EQ(std::string(s.name), "exiting-d");
        EXPECT_EQ(g.fl.exit_pending_head.load(), kNone);
        bool queued = false;
        for (uint32_t k = 0; k < g.exited_count; ++k) queued |= g.exited_q[(g.exited_head + k) % g.max_threads] == idx;
        EXPECT_TRUE(queued);  // reusable
        EXPECT_EQ(g.slot_epoch.load(), epoch0 + 1);
    }
    EXPECT_EQ(g.active_threads.load(), threads0);
    EXPECT_EQ(svkt::stats().threads, threads0);
    SVKT_NOTE("exit with the pool lock held took " << exit_ms << " ms (join)");
    EXPECT_LT(exit_ms, 1000.0);
    check_accounting();  // the thread's last chunk reached the tier-0 FIFO
    service_pause(false);
}

// Shuts the library down and re-initializes it repeatedly (init() keeps the first config: the test cases
// after it find it active as before).
// shutdown / init cycles: the service stops promptly every time, no busy loop, no handle leak
TEST(PoolPerf, ShutdownInitCyclesTheServiceStopsPromptlyEveryTimeNoBusyLoopNoHandleLeak) {
    ensure_init();
    Global& g = *G();
#if defined(_WIN32)
    DWORD h0 = 0, h1 = 0;
    GetProcessHandleCount(GetCurrentProcess(), &h0);
#endif
    double worst_ms = 0;
    for (int i = 0; i < 20; ++i) {
        const auto t0 = Clock::now();
        svkt::shutdown();
        worst_ms = std::max(worst_ms, ms_since(t0));
        EXPECT_FALSE(g.svc.running.load());
        ASSERT_TRUE(svkt::init(pool_config()));
        svkt_test::instant_args(g_locs[3], "cycle", i);
    }
    SVKT_NOTE("slowest shutdown: " << worst_ms << " ms");
    SVKT_PERF_EXPECT_LT(worst_ms, 50.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const uint64_t p0 = g.svc_passes.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_LT(g.svc_passes.load() - p0, 50);  // no busy loop after restarts (16 ms idle period)
#if defined(_WIN32)
    GetProcessHandleCount(GetCurrentProcess(), &h1);
    SVKT_NOTE("handles before " << h0 << ", after " << h1);
    EXPECT_LE(h1, h0 + 4);
#endif
    EXPECT_TRUE(svkt::is_active());
}
