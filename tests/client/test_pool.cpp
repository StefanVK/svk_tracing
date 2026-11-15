// Lock-free chunk handoff and the latency rules of the shared pool (DESIGN 1.3): free stack and
// closed list under concurrency, drain order, chunk switches that never wait for a descheduled
// pool-lock holder (bounded spin, R2 backoff), validated listings of writing chunks (stale slot
// publication), close_writing reentrancy, bulk users never parking (R1), the service timer.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core.hpp"
#include "snapshot.hpp"
#include "test_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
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
    REQUIRE(done);
    REQUIRE(svkt::is_active());
}

constinit svkt::SourceLoc g_locs[4] = {
    {"p0", "f", "test_pool.cpp", 1, 0, svkt::Level::Detail},
    {"p1", "f", "test_pool.cpp", 2, 0, svkt::Level::Normal},
    {"p2", "f", "test_pool.cpp", 3, 0, svkt::Level::Important},
    {"p3", "f", "test_pool.cpp", 4, 0, svkt::Level::Critical},
};

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// SVKT_STRESS_SECONDS overrides the duration of the stress tests (long sanitizer runs).
uint64_t stress_seconds(uint64_t dflt) {
    long v = 0;
#if defined(_MSC_VER)
    char* e = nullptr;
    size_t len = 0;
    if (_dupenv_s(&e, &len, "SVKT_STRESS_SECONDS") == 0 && e) {
        v = std::strtol(e, nullptr, 10);
        std::free(e);
    }
#else
    if (const char* e = std::getenv("SVKT_STRESS_SECONDS")) v = std::strtol(e, nullptr, 10);
#endif
    return v > 0 ? static_cast<uint64_t>(v) : dflt;
}

// Quiescent accounting: every chunk is free or attributed to exactly one tier (limbo empty).
// (Callers pause the service; a pass that was running when it was paused holds a chunk in no tier:
// wait until the service loop has started two more iterations.)
void wait_service_pass_done() {
    Global& g = *G();
    const uint64_t v = g.svc_passes.load();
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (g.svc_running.load() && g.svc_passes.load() < v + 2 && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void check_accounting() {
    Global& g = *G();
    wait_service_pass_done();
    service_run_once();                   // frees limbo chunks nobody pins
    std::lock_guard<PoolMutex> lk(g.mu);  // drains the closed list
    CHECK(g.fl.closed_head.load() == kNone);
    CHECK(g.limbo_head == kNone);
    uint32_t used = 0;
    for (uint32_t k = 0; k < g.ntiers; ++k) used += g.tiers[k].count.load();
    CHECK(used + g.fl.free_count.load() == g.nchunks);
    // the free stack really holds free_count chunks, all Free
    uint32_t n = 0;
    for (uint32_t i = static_cast<uint32_t>(g.fl.free_head.load()); i != kNone && n <= g.nchunks;
         i = g.chunks[i].link.load()) {
        CHECK(g.chunks[i].state.load() == ChunkState::Free);
        ++n;
    }
    CHECK(n == g.fl.free_count.load());
}

// Writes records on the calling thread until it has switched chunks `switches` times; returns the
// chunks it closed, in close order.
std::vector<uint32_t> write_switches(int switches, int level = 3) {
    ThreadSlot* t = current_slot();
    std::vector<uint32_t> closed;
    if (!t) return closed;
    uint32_t cur = t->chunk.load();
    for (int i = 0; static_cast<int>(closed.size()) < switches && i < 1000000; ++i) {
        svkt::detail::instant_args(g_locs[level], "i", i);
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
        for (int i = 0; i < 400000 && g.fl.free_count.load() != 0; ++i)
            svkt::detail::instant_args(g_locs[i % 4], "i", i);
        for (int i = 0; i < 20000; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
    }).join();
    REQUIRE(g.fl.free_count.load() == 0);
}

}  // namespace

TEST_CASE("chunk switches do not need the pool lock while the free stack is non-empty; close order = FIFO order") {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    REQUIRE(g.fl.free_count.load() >= 8);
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
        CHECK(phase.load() == 3);  // finished while the lock was held
        CHECK_FALSE(hold.released());
        hold.release();
    }
    // The next acquisition drains them into the tier-0 FIFO in close order (checked below, before
    // the writer exits and closes its current chunk too).
    std::vector<uint32_t> order;
    bool seq_increasing = true, owners_ok = true;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.fl.closed_head.load() == kNone);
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
    CHECK(sw1 - sw0 >= 5);
    CHECK(dropped == 0);
    REQUIRE(closed.size() == 5);
    CHECK(seq_increasing);
    CHECK(owners_ok);
    CHECK(order == closed);
    check_accounting();
    service_pause(false);
}

TEST_CASE("concurrent lock-free closes are drained in per-thread order; the drain cost is O(chunks closed)") {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    constexpr int kThreads = 4, kSwitches = 3;
    REQUIRE(g.fl.free_count.load() >= kThreads * kSwitches + kThreads);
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
    MESSAGE("drained " << st.drain_max << " chunks in one acquisition (" << hold_us << " us incl. the lock)");
    CHECK(st.drain_max >= static_cast<uint32_t>(kThreads * kSwitches));
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        std::map<uint64_t, std::vector<uint32_t>> fifo_by_owner;
        for (uint32_t c = g.tiers[0].head; c != kNone; c = g.chunks[c].next)
            fifo_by_owner[g.chunks[c].owner_track.load()].push_back(c);
        for (int i = 0; i < kThreads; ++i) {
            std::vector<uint32_t> mine;
            for (uint32_t c : fifo_by_owner[tracks[i]])
                if (std::find(closed[i].begin(), closed[i].end(), c) != closed[i].end()) mine.push_back(c);
            CHECK(mine == closed[i]);
        }
    }
    leave = true;
    for (auto& t : ts) t.join();
    check_accounting();
    service_pause(false);
}

TEST_CASE("chunk switch never waits for a descheduled pool-lock holder; failed switches back off (R2)") {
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
        svkt::detail::instant_args(g_locs[3], "i", -1);
        phase = 1;
        while (phase.load() < 2) std::this_thread::yield();
        phase = 3;
        const auto t_start = Clock::now();
        bool released_seen = false;
        Clock::time_point t_rel{};
        for (int i = 0;; ++i) {
            const uint64_t d0 = t->n_dropped_no_chunk.load(std::memory_order_relaxed);
            const auto a = Clock::now();
            svkt::detail::instant_args(g_locs[i % 4], "i", i);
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
    MESSAGE("hold " << hold_ms << " ms: " << events_during_hold << " events, " << drops_during_hold
                    << " dropped, max emit " << max_emit_us << " us, time in slow emits " << slow_sum_us / 1000.0
                    << " ms; lock timeouts " << st1.lock_timeouts - st0.lock_timeouts << ", backoff drops "
                    << st1.backoff_drops - st0.backoff_drops << ", last drop " << last_drop_after_release_ms
                    << " ms after release (dropped emit started " << drop_start_after_release_us << " us after it)");
    CHECK(max_emit_us < 5000.0);
    CHECK(slow_sum_us < 0.10 * hold_ms * 1000.0);  // duty cycle of spinning for the lock <= 10%
    CHECK(st1.lock_timeouts > st0.lock_timeouts);
    CHECK(st1.backoff_drops > st0.backoff_drops);
    CHECK(s1.events_dropped_no_chunk > s0.events_dropped_no_chunk);
    CHECK(drops_during_hold > 0);
    CHECK(last_drop_after_release_ms < 5.0);  // recording resumes within the backoff bound
    // No emit that started after the release is dropped (50 us of slack for clock reads).
    CHECK(drop_start_after_release_us < 50.0);
    check_accounting();
    service_pause(false);
}

TEST_CASE("free stack: concurrent pop / push never hands one chunk to two threads (lock-free stress)") {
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
        for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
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
    MESSAGE(ops.load() << " pop/push operations in " << secs << " s");
    CHECK(dup.load() == 0);
    check_accounting();
    service_pause(false);
}

TEST_CASE("a slot naming a chunk its owner closed, that was recycled and re-opened by another writer, is not listed") {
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
            svkt::detail::instant_args(g_locs[0], "a", 1000000 + i);  // Detail: unqualified for tier 1
        armed = std::this_thread::get_id();
        flush_current_thread();  // parks inside close_writing
    });
    while (!parked.load()) std::this_thread::yield();
    const uint32_t x = parked_idx.load();
    REQUIRE(x != kNone);
    {
        std::lock_guard<PoolMutex> lk(g.mu);  // drains X into the tier-0 FIFO
        CHECK(g.chunks[x].state.load() == ChunkState::Closed);
        CHECK(g.slots[a_slot].chunk.load() == x);  // stale publication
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
    REQUIRE(x_freed);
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
        for (int i = 0; i < 20; ++i) svkt::detail::instant_args(g_locs[3], "b", 2000000 + i);
        CHECK(t->chunk.load() == x);
        b_phase = 1;
        while (b_phase.load() != 2) std::this_thread::yield();
    });
    while (b_phase.load() != 1) std::this_thread::yield();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.slots[a_slot].chunk.load() == x);  // A still parked: stale
        uint32_t gen = 0;
        uint64_t owner = 0;
        CHECK(writing_chunk_locked(g, a_slot, &gen, &owner) == kNone);
        const uint32_t b_slot = static_cast<uint32_t>(tb & (kMaxThreadsLimit - 1));
        CHECK(writing_chunk_locked(g, b_slot, &gen, &owner) == x);
        CHECK(owner == tb);
    }
    int listed_x = 0;
    for (const ChunkRef& r : list_writing(g)) listed_x += r.idx == x;
    CHECK(listed_x == 1);  // once (for B), not twice
    Snapshot s;
    REQUIRE(take_snapshot(s));
    size_t b_recs = 0, misattributed = 0;
    for (const auto& ch : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            REQUIRE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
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
    CHECK(b_recs == 20);
    CHECK(misattributed == 0);
    unpark = true;
    a.join();
    b_phase = 2;
    b.join();
    g_close_test_hook.store(nullptr);
    check_accounting();
    service_pause(false);
}

TEST_CASE("a recording signal handler inside close_writing is dropped as reentrant (no double push)") {
    ensure_init();
    service_pause(true);
    static std::atomic<std::thread::id> armed{};
    static std::atomic<int> calls{0};
    armed = std::thread::id{};
    calls = 0;
    g_close_test_hook.store(+[](uint32_t) {
        if (armed.load() != std::this_thread::get_id()) return;
        calls.fetch_add(1);
        svkt::detail::instant_args(g_locs[3], "sig", 1);  // "signal handler" recording right now
    });
    uint64_t reentrant = 0;
    std::thread([&] {
        ThreadSlot* t = current_slot();
        for (int i = 0; i < 10; ++i) svkt::detail::instant_args(g_locs[3], "i", i);
        const uint64_t r0 = t->n_dropped_reentrant.load();
        armed = std::this_thread::get_id();
        flush_current_thread();
        armed = std::thread::id{};
        reentrant = t->n_dropped_reentrant.load() - r0;
        for (int i = 0; i < 10; ++i) svkt::detail::instant_args(g_locs[3], "i", i);  // new chunk, fine
    }).join();
    g_close_test_hook.store(nullptr);
    CHECK(calls.load() == 1);
    CHECK(reentrant == 1);
    check_accounting();  // a double push would make the closed list cyclic (the drain would hang)
    service_pause(false);
}

TEST_CASE("bulk users (service, snapshot) sleep-poll instead of parking on a lock an application thread holds (R1)") {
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
        CHECK(take_snapshot(s));
        done = true;
    });
    service_run_once();  // bulk path on this thread too
    snap.join();
    app.join();
    CHECK(done.load());
    CHECK(g.mu.bulk_sleeps() > sleeps0);
    CHECK(g.mu.parks() == parks0);  // only lock() may park; nobody used it here
}

TEST_CASE("service thread: idle polling backs off, a writer that runs low needs no wake-up syscall") {
    ensure_init();
    service_pause(false);
    Global& g = *G();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let the period back off
    const uint64_t p0 = g.svc_passes.load();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint64_t idle = g.svc_passes.load() - p0;
    MESSAGE("idle service passes per second: " << idle);
    CHECK(idle < 100);
    // A sustained chunk rate is served from the free stack (report; timing-dependent).
    reset_slow_path_stats();
    std::thread([] {
        const auto until = Clock::now() + std::chrono::milliseconds(500);
        for (int i = 0; Clock::now() < until; ++i) {
            svkt::detail::instant_args(g_locs[i % 4], "i", i);
            if ((i & 63) == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }).join();
    const SlowPathStats st = slow_path_stats();
    MESSAGE("500 ms writer: " << st.switches << " switches, " << st.self_recycles << " self-recycles, headroom "
                              << st.headroom << ", max switch " << st.max_switch_ns / 1000.0 << " us");
    CHECK(st.switches > 0);
}

// Last: shuts the library down and re-initializes it repeatedly.
TEST_CASE("shutdown / init cycles: the service stops promptly every time, no busy loop, no handle leak") {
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
        CHECK_FALSE(g.svc_running.load());
        REQUIRE(svkt::init(pool_config()));
        svkt::detail::instant_args(g_locs[3], "cycle", i);
    }
    MESSAGE("slowest shutdown: " << worst_ms << " ms");
    CHECK(worst_ms < 50.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const uint64_t p0 = g.svc_passes.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(g.svc_passes.load() - p0 < 50);  // no busy loop after restarts (16 ms idle period)
#if defined(_WIN32)
    GetProcessHandleCount(GetCurrentProcess(), &h1);
    MESSAGE("handles before " << h0 << ", after " << h1);
    CHECK(h1 <= h0 + 4);
#endif
    CHECK(svkt::is_active());
}
