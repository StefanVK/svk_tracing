// Tiers and demotion (DESIGN 1.5) with a tiny pool: tier contents/levels, budgets, per-thread
// time-disjointness, TierCoverage, app-thread recycling with the service paused, and a
// concurrent multi-thread run with saves.
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "snapshot.hpp"
#include "test_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace svkt_test;
using namespace svkt::detail;
namespace proto = svkt::proto;

namespace {

constexpr uint32_t kChunk = 4096;

void ensure_init() {
    static bool done = [] {
        svkt::Config c = test_config();
        c.process_name = "svkt_tiers_test";
        c.chunk_size = kChunk;
        c.tiers = {{16 * kChunk, svkt::Level::Detail},
                   {8 * kChunk, svkt::Level::Normal},
                   {8 * kChunk, svkt::Level::Important}};
        c.reserve_chunks = 4;
        c.max_threads = 16;
        return svkt::init(c);
    }();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
}

constinit svkt::SourceLoc g_locs[4] = {
    {"lv0", "f", "test_tiers.cpp", 1, 0, svkt::Level::Detail},
    {"lv1", "f", "test_tiers.cpp", 2, 0, svkt::Level::Normal},
    {"lv2", "f", "test_tiers.cpp", 3, 0, svkt::Level::Important},
    {"lv3", "f", "test_tiers.cpp", 4, 0, svkt::Level::Critical},
};

struct TierCounts {
    uint32_t count[kMaxTiers], budget[kMaxTiers], free_count, nchunks, ntiers;
};
TierCounts counts() {
    Global& g = *G();
    std::lock_guard<svkt::detail::PoolMutex> lk(g.mu);
    TierCounts c{};
    for (uint32_t k = 0; k < g.ntiers; ++k) {
        c.count[k] = g.tiers[k].count.load();
        c.budget[k] = g.tiers[k].budget;
    }
    c.free_count = g.fl.free_count.load();
    c.nchunks = g.nchunks;
    c.ntiers = g.ntiers;
    return c;
}

// Pauses background maintenance and waits until a pass that was running has finished (the
// service loop counts its iterations; a pass that started before the pause ends before the next
// iteration is counted).
void quiesce_service() {
    service_pause(true);
    Global& g = *G();
    const uint64_t v = g.svc_passes.load();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (g.svc_passes.load() < v + 2 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

int64_t arg_i(const rec::View& v) {
    rec::PayloadReader pr(v.payload, v.payload_len);
    rec::Item it;
    while (pr.next(it))
        if (it.tag == rec::TagArg && it.str == "i") return static_cast<int64_t>(it.u);
    return -1;
}

}  // namespace

// demotion with the service paused: app thread recycles, tiers hold qualifying levels
TEST(Tiers, DemotionWithTheServicePausedAppThreadRecyclesTiersHoldQualifyingLevels) {
    ensure_init();
    service_pause(true);
    const svkt::Stats before = svkt::stats();
    uint64_t my_track = 0;
    constexpr int kEvents = 40000;
    std::thread t([&] {
        svkt::set_thread_name("tier-writer");
        my_track = current_slot()->ctx.track.load();
        for (int i = 0; i < kEvents; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
    });
    t.join();
    service_run_once();
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) {
        SCOPED_TRACE(::testing::Message() << "tier " << k);
        EXPECT_LE(c.count[k], c.budget[k]);
    }
    // accounting: every chunk is either free or attributed to exactly one tier
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    EXPECT_EQ(used + c.free_count, c.nchunks);

    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    const uint8_t min_level[3] = {0, 1, 2};
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> range;  // tier -> (min,max) end time
    std::map<uint32_t, std::map<uint8_t, int>> levels;
    std::map<uint32_t, std::vector<int64_t>> idx;
    bool bad_level = false;
    for (const auto& ch : s.chunks) {
        const uint8_t* p = ch.bytes.data();
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(p + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            if (v.src != my_track) continue;
            if (v.level < min_level[ch.tier]) bad_level = true;
            auto& r = range.try_emplace(ch.tier, ~0ull, 0ull).first->second;
            r.first = std::min(r.first, v.t1);
            r.second = std::max(r.second, v.t1);
            levels[ch.tier][v.level]++;
            idx[ch.tier].push_back(arg_i(v));
        }
    }
    EXPECT_FALSE(bad_level);
    ASSERT_TRUE(range.count(0));
    ASSERT_TRUE(range.count(1));
    ASSERT_TRUE(range.count(2));
    // per-thread time-disjointness: tier 2 (oldest) < tier 1 < tier 0 (newest)
    EXPECT_LE(range[2].second, range[1].first);
    EXPECT_LE(range[1].second, range[0].first);
    EXPECT_GT(levels[0][0], 0);
    EXPECT_GT(levels[1][1], 0);
    EXPECT_EQ(levels[1].count(0), 0);
    EXPECT_GT(levels[2][2], 0);
    EXPECT_GT(levels[2][3], 0);
    EXPECT_EQ(levels[2].count(1), 0);
    // tier 0 holds the most recent events, contiguous, ending with the last one written
    ASSERT_FALSE(idx[0].empty());
    EXPECT_EQ(idx[0].back(), kEvents - 1);
    for (size_t i = 1; i < idx[0].size(); ++i) EXPECT_EQ(idx[0][i], idx[0][i - 1] + 1);
    // every tier holds increasing indices (FIFO demotion, single writer)
    for (auto& kv : idx)
        for (size_t i = 1; i < kv.second.size(); ++i) EXPECT_GT(kv.second[i], kv.second[i - 1]);
    // coverage
    bool cov1 = false, cov2 = false;
    for (const auto& ci : s.coverage) {
        if (ci.src != my_track) continue;
        EXPECT_LE(ci.t_first, ci.t_last);
        if (ci.tier == 1) {
            cov1 = true;
            EXPECT_EQ(ci.min_level, 1);
            EXPECT_GT(ci.discarded, 0);
            EXPECT_LE(ci.t_last, range[0].first);
        }
        if (ci.tier == 2) {
            cov2 = true;
            EXPECT_EQ(ci.min_level, 2);
            EXPECT_GT(ci.discarded, 0);
        }
    }
    EXPECT_TRUE(cov1);
    EXPECT_TRUE(cov2);
    const svkt::Stats after = svkt::stats();
    EXPECT_GT(after.events_demoted, before.events_demoted);
    EXPECT_GT(after.events_discarded, before.events_discarded);
    EXPECT_EQ(after.events_dropped_no_chunk, before.events_dropped_no_chunk);  // self-recycling never failed

    // The same data through save(): TierCoverage messages and valid file
    File f = save_and_load("tiers.svkt");
    EXPECT_TRUE(f.errors.empty());
    int fc = 0;
    for (const auto& cv : f.coverage)
        if (cv.src == my_track) ++fc;
    EXPECT_GE(fc, 3);
    service_pause(false);
}

// concurrent writers + background demotion + saves keep budgets and valid output
TEST(Tiers, ConcurrentWritersBackgroundDemotionSavesKeepBudgetsAndValidOutput) {
    ensure_init();
    service_pause(false);
    std::atomic<bool> stop{false};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&, t] {
            int64_t i = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                SVKT_ZONE("cw_outer", svkt::Level::Important);
                for (int k = 0; k < 8; ++k) {
                    SVKT_ZONE("cw_inner", svkt::Level::Detail).arg("t", t).arg("i", i++);
                }
                SVKT_INSTANT("cw_normal", svkt::Level::Normal);
            }
        });
    }
    int saves = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < deadline) {
        File f = save_and_load("cw.svkt");
        ++saves;
        EXPECT_TRUE(f.errors.empty());
        EXPECT_EQ(f.undefined_refs, 0);
        // cw_outer (Important) zones survive into tier 2; check nesting per track
        std::map<std::pair<uint64_t, uint16_t>, std::vector<std::pair<uint64_t, uint64_t>>> lanes;
        for (const auto& z : f.zones) lanes[{z.track, z.depth}].push_back({z.t0, z.t1});
        bool overlap = false;
        for (auto& kv : lanes) {
            std::sort(kv.second.begin(), kv.second.end());
            for (size_t i = 1; i < kv.second.size(); ++i)
                if (kv.second[i].first < kv.second[i - 1].second) overlap = true;
        }
        EXPECT_FALSE(overlap);
    }
    stop.store(true);
    for (auto& t : ts) t.join();
    // The service thread holds a chunk it is recycling (in no tier, not free) during a pass: let
    // its current pass finish before checking the accounting.
    quiesce_service();
    service_run_once();
    const TierCounts c = counts();
    service_pause(false);
    for (uint32_t k = 0; k < c.ntiers; ++k) EXPECT_LE(c.count[k], c.budget[k]);
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    EXPECT_EQ(used + c.free_count, c.nchunks);
    const svkt::Stats st = svkt::stats();
    SVKT_NOTE("saves " << saves << " written " << st.events_written << " demoted " << st.events_demoted << " discarded "
                       << st.events_discarded << " dropped_no_chunk " << st.events_dropped_no_chunk);
    EXPECT_GE(saves, 2);
}

// all-qualifying chunks move whole to the next tier (no copy) and stay in order
TEST(Tiers, AllQualifyingChunksMoveWholeToTheNextTierNoCopyAndStayInOrder) {
    ensure_init();
    service_pause(true);
    service_run_once();
    const svkt::Stats before = svkt::stats();
    uint64_t my_track = 0;
    constexpr int kEvents = 6000;
    std::thread t([&] {
        my_track = current_slot()->ctx.track.load();
        for (int i = 0; i < kEvents; ++i) svkt_test::instant_args(g_locs[1], "i", i);  // Normal only
    });
    t.join();
    service_run_once();
    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    int moved_chunks = 0;
    std::map<uint32_t, std::vector<int64_t>> idx;
    for (const auto& ch : s.chunks) {
        rec::View v;
        bool mine = false;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            if (v.src != my_track) continue;
            mine = true;
            idx[ch.tier].push_back(arg_i(v));
            EXPECT_EQ((v.raw_flags & rec::kHasSrc), (ch.owner_track ? 0 : rec::kHasSrc));
        }
        if (mine && ch.tier == 1 && ch.owner_track == my_track) ++moved_chunks;
    }
    EXPECT_GT(moved_chunks, 0);  // tier-1 chunks that are former tier-0 chunks (owner kept)
    ASSERT_FALSE(idx[0].empty());
    ASSERT_FALSE(idx[1].empty());
    EXPECT_LT(idx[1].back(), idx[0].front());
    for (auto& kv : idx)
        for (size_t i = 1; i < kv.second.size(); ++i) EXPECT_EQ(kv.second[i], kv.second[i - 1] + 1);
    const svkt::Stats after = svkt::stats();
    EXPECT_GT(after.events_demoted, before.events_demoted);
    // Normal-only chunks leaving tier 1 have no record qualifying for tier 2 (Important): they are
    // discarded in O(1); the coverage bookkeeping must still report them.
    bool cov2 = false;
    for (const auto& ci : s.coverage)
        if (ci.src == my_track && ci.tier == 2) {
            cov2 = true;
            EXPECT_GT(ci.discarded, 0);
            EXPECT_LE(ci.t_first, ci.t_last);
        }
    EXPECT_TRUE(cov2);
    EXPECT_GT(after.events_discarded, before.events_discarded);
    service_pause(false);
}

// application threads never block on tier mutexes (overload fallback drops oldest data)
TEST(Tiers, ApplicationThreadsNeverBlockOnTierMutexesOverloadFallbackDropsOldestData) {
    ensure_init();
    service_pause(true);
    Global& g = *G();
    const uint64_t dropped_before = g.chunks_dropped.load();
    // Simulate a long-running demotion: hold every tier mutex while a writer overflows the pool.
    for (uint32_t k = 1; k < g.ntiers; ++k) g.tiers[k].mu.lock();
    std::atomic<bool> finished{false};
    std::thread t([&] {
        for (int i = 0; i < 20000; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
        finished.store(true);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool done_while_locked = finished.load();
    for (uint32_t k = g.ntiers; k-- > 1;) g.tiers[k].mu.unlock();
    t.join();
    EXPECT_TRUE(done_while_locked);
    EXPECT_GT(g.chunks_dropped.load(), dropped_before);
    service_run_once();
    const TierCounts c = counts();
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    EXPECT_EQ(used + c.free_count, c.nchunks);
    File f = save_and_load("fallback.svkt");
    EXPECT_TRUE(f.errors.empty());
    service_pause(false);
}

// sparse chunks of short-lived threads are compacted into the next tier, not moved whole
TEST(Tiers, SparseChunksOfShortLivedThreadsAreCompactedIntoTheNextTierNotMovedWhole) {
    ensure_init();
    service_pause(true);
    service_run_once();
    constexpr int kThreads = 200;
    constexpr int64_t kBase = 7000000;
    for (int i = 0; i < kThreads; ++i) {
        // one Normal record per thread: its chunk is closed (nearly empty) when the thread exits
        std::thread([i] { svkt_test::instant_args(g_locs[1], "i", kBase + i); }).join();
        // The service step after every thread keeps the free reserve, so the demotions are the service's.
        // Left to the threads' own chunk switches (pool exhausted, where an application thread may drop a chunk
        // instead of demoting it), how many records were kept depended on what earlier test cases had left in
        // the pool: first in a process, only ~35.
        service_run_once();
    }
    service_run_once();
    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    std::set<int64_t> found;
    for (const auto& ch : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            const int64_t a = arg_i(v);
            if (a >= kBase && a < kBase + kThreads) found.insert(a);
        }
    }
    // tier 0 keeps 16 chunks (16 records); tier 1 (8 chunks of 4 KiB) has room for all the others
    // once they are compacted. Moving the sparse chunks whole kept only ~8 of them.
    EXPECT_GE(found.size(), static_cast<size_t>(kThreads - 8));
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) EXPECT_LE(c.count[k], c.budget[k]);
    service_pause(false);
}

// an empty chunk pinned by a reader is never freed or reused by its exiting owner
TEST(Tiers, AnEmptyChunkPinnedByAReaderIsNeverFreedOrReusedByItsExitingOwner) {
    // A thread that attached without recording (register_thread, Fiber creation, new_flow_id)
    // exits while a reader (snapshot / streamer) has its empty writing chunk pinned, between
    // pin_chunk() and copy_chunk()'s committed load. The chunk must not be reused meanwhile:
    // another thread's records would be copied and decoded as the exited thread's.
    ensure_init();
    Global& g = *G();
    std::atomic<int> step{0};
    uint64_t track_a = 0;
    std::thread a([&] {
        svkt::register_thread("pinned-empty owner");
        track_a = current_track();
        step = 1;
        while (step.load() != 2) std::this_thread::yield();
    });
    while (step.load() != 1) std::this_thread::yield();
    ChunkRef ref{kNone, 0};
    ChunkInfo info;
    for (const ChunkRef& r : list_writing(g)) {
        ChunkInfo ci;
        if (!pin_chunk(g, r.idx, r.gen, &ci)) continue;
        if (ci.owner_track == track_a && ref.idx == kNone) {
            ref = r;
            info = ci;
            continue;  // keep this one pinned
        }
        unpin_chunk(g, r.idx);
    }
    ASSERT_NE(ref.idx, kNone);
    step = 2;
    a.join();  // closes the empty, pinned chunk
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.chunks[ref.idx].generation.load(), ref.gen);
        EXPECT_NE(g.chunks[ref.idx].state, ChunkState::Free);
    }
    // Other threads attach and record (each takes a free chunk; LIFO would hand out the pinned one).
    for (int i = 0; i < 4; ++i) {
        std::thread([] {
            for (int k = 0; k < 10; ++k) svkt_test::instant_args(g_locs[3], "i", k);
        }).join();
    }
    // The rest of copy_chunk(): the pinned chunk still holds nothing.
    const uint32_t n = g.chunks[ref.idx].committed.load(std::memory_order_acquire);
    EXPECT_EQ(n, 0);
    EXPECT_EQ(g.chunks[ref.idx].generation.load(), ref.gen);
    unpin_chunk(g, ref.idx);
    // The empty chunk is recycled normally afterwards (budgets hold).
    service_run_once();
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) EXPECT_LE(c.count[k], c.budget[k]);
}

// snapshots under concurrent demotion have no silent holes inside the retained history
TEST(Tiers, SnapshotsUnderConcurrentDemotionHaveNoSilentHolesInsideTheRetainedHistory) {
    // One writer alternates Detail and Normal zones; tier 1 keeps Normal, tier 2 Important only,
    // so tier-0 chunks are copied record by record into tier 1 and tier-1 chunks are discarded.
    // In every snapshot, the writer's Normal records must form one contiguous seq range: no
    // records lost while a demotion was in flight (tier 1's demotion chunk copied too early), and
    // no hole behind a pinned chunk that the recycler skipped, no records demoted out of order, no
    // copy outrun by the next tier's cut. Missing records are allowed only if they are accounted
    // by identity (g_loss_test_hook): events the writer dropped at a chunk switch (no chunk within
    // its switch budget, events_dropped_no_chunk) and qualifying records lost mid-demotion. Not
    // checked: snapshots during which an application thread dropped a chunk without demotion
    // (overload, counted in chunks_dropped), or during which tier 1 turned over completely (the
    // snapshot cannot keep up with the recycler then). A drop takes its chunk out of the pool under
    // the pool lock but reports the records (kind 2) and counts chunks_dropped only afterwards, so
    // after each snapshot the check waits until no recycle is in flight before it reads
    // chunks_dropped (see the next test case).
    ensure_init();
    service_pause(false);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> wtrack{0};
    // Writer period per 16 pairs. A slow build (sanitizers) makes every snapshot slower than tier 1's turnover at
    // the normal pace, so no snapshot could be checked: the pace then halves until snapshots get checked.
    std::atomic<int> period_us{16};
    static constinit svkt::SourceLoc warm{"warm", "f", "test_tiers.cpp", 10, 0, svkt::Level::Normal};
    std::thread w([&] {
        {
            svkt::detail::ZoneN<0> z(warm);
        }  // seq 1 (Normal); then Detail = even, Normal = odd seqs
        wtrack = current_track();
        while (!stop.load(std::memory_order_relaxed)) {
            // ~1 us per pair: the reserve keeps up, tier 1 (680 Normal records) lasts ~1.4 ms
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(period_us.load());
            for (int i = 0; i < 16; ++i) {
                {
                    svkt::detail::ZoneN<0> z(g_locs[0]);
                }
                {
                    svkt::detail::ZoneN<0> z(g_locs[1]);
                }
            }
            while (std::chrono::steady_clock::now() < until) {
            }
        }
    });
    while (!wtrack.load()) std::this_thread::yield();
    const uint64_t src = wtrack.load();
    uint64_t snaps = 0, checked = 0, holey = 0, missing_accounted = 0;
    struct Lost {
        std::mutex mu;
        std::set<std::pair<uint64_t, uint64_t>> seqs;  // (src, 40-bit seq)
    };
    static Lost lost;
    {
        std::lock_guard<std::mutex> lk(lost.mu);
        lost.seqs.clear();
    }
    g_loss_test_hook.store(+[](uint64_t s_, uint64_t q, int) {
        std::lock_guard<std::mutex> lk(lost.mu);
        lost.seqs.insert({s_, q & ((1ull << 40) - 1)});
    });
    auto accounted = [&](uint64_t q) {
        std::lock_guard<std::mutex> lk(lost.mu);
        return lost.seqs.count({src, q}) != 0;
    };
    // At least 2.5 s and 20 checked snapshots (a slow build, e.g. under a sanitizer, skips more
    // snapshots that overlapped a drop or a turnover), at most 60 s.
    const auto t_start = std::chrono::steady_clock::now();
    const auto t_end = t_start + std::chrono::milliseconds(2500);
    const auto t_hard = t_start + std::chrono::seconds(60);
    auto t_pace = t_start + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < t_end || (checked < 20 && std::chrono::steady_clock::now() < t_hard)) {
        if (checked < 20 && std::chrono::steady_clock::now() >= t_pace && period_us.load() < 16384) {
            period_us = period_us.load() * 2;
            t_pace = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        }
        Global& g = *G();
        const uint64_t dropped0 = slow_path_stats().chunks_dropped;
        const uint64_t removed0 = g.tiers[1].removed.load();
        Snapshot s;
        ASSERT_TRUE(take_snapshot(s));
        // A chunk the snapshot lacks may belong to a drop that is still reporting its records. Every
        // recycle counts itself in recycles_in_flight in the pool-lock hold of its take and leaves it
        // (release) after its reports and its chunks_dropped count, so once the counter reads 0 every
        // drop that took a chunk before the snapshot listed the pool has reported it, and one taken
        // during the snapshot shows in dropped1. Bounded wait; a snapshot that never settles is not
        // checked.
        bool settled = false;
        for (const auto t_wait = std::chrono::steady_clock::now() + std::chrono::seconds(1);
             !settled && std::chrono::steady_clock::now() < t_wait;) {
            settled = g.recycles_in_flight.load(std::memory_order_acquire) == 0;
            if (!settled) std::this_thread::yield();
        }
        const uint64_t dropped1 = slow_path_stats().chunks_dropped;
        const bool turned_over = g.tiers[1].removed.load() - removed0 >= g.tiers[1].budget;
        ++snaps;
        std::vector<uint64_t> seqs;
        for_each_record(s, [&](const rec::View& v) {
            if (v.src == src && v.level >= 1) seqs.push_back(v.seq);
        });
        if (!settled || dropped0 != dropped1 || turned_over || seqs.size() < 2) continue;
        ++checked;
        std::sort(seqs.begin(), seqs.end());
        seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
        bool hole = false;
        for (size_t i = 1; i < seqs.size() && !hole; ++i) {
            for (uint64_t q = seqs[i - 1] + 2; q < seqs[i]; q += 2) {
                if (accounted(q)) {
                    ++missing_accounted;
                    continue;
                }
                hole = true;
                ++holey;
                if (holey <= 3)
                    SVKT_NOTE("snapshot " << snaps << ": Normal record " << q << " missing (between " << seqs[i - 1]
                                          << " and " << seqs[i] << "), not accounted; chunks_missed "
                                          << s.chunks_missed);
                break;
            }
        }
    }
    stop = true;
    w.join();
    g_loss_test_hook.store(nullptr);
    SVKT_NOTE("snapshots " << snaps << ", checked " << checked << ", with unaccounted holes " << holey
                           << ", missing but accounted Normal records " << missing_accounted << ", writer period "
                           << period_us.load() << " us per 32 zones");
    EXPECT_GT(checked, 0);
    EXPECT_EQ(holey, 0);
}

// a snapshot taken while a dropped chunk's loss reports are in flight sees the drop in flight
TEST(Tiers, ASnapshotTakenWhileADroppedChunksLossReportsAreInFlightSeesTheDropInFlight) {
    // reclaim_drop unlinks the chunk under the pool lock; its kind-2 reports and the chunks_dropped
    // count follow outside the lock. Here the reporting thread (the writer) is stalled inside the
    // kind-2 run of the first tier-0 chunk it drops, and a snapshot is taken meanwhile: it lacks that
    // chunk's records, some of them not reported yet, with chunks_dropped unchanged. What the test
    // "snapshots under concurrent demotion have no silent holes" relies on: such a snapshot is
    // recognisable (recycles_in_flight != 0 after it), and once the counter is back at 0 the drop is
    // counted and every missing record is reported.
    ensure_init();
    quiesce_service();
    service_run_once();
    struct St {
        std::mutex mu;
        std::set<std::pair<uint64_t, uint64_t>> seqs;  // (src, 40-bit seq)
        std::atomic<uint64_t> track{0};
        std::atomic<uint64_t> rem0{0};
        std::atomic<bool> armed{false};
        std::atomic<int> of_chunk{0};  // kind-2 reports since a tier-0 chunk was dropped
        std::atomic<int> phase{0};     // 1: tier 1's mutex held; 2: not stalled; 3: reporter stalled; 4: go on
        std::atomic<bool> done{false};
    };
    static St st;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.seqs.clear();
    }
    st.track = 0;
    st.armed = false;
    st.of_chunk = 0;
    st.phase = 0;
    st.done = false;
    constexpr int kStallAt = 10;
    g_loss_test_hook.store(+[](uint64_t s_, uint64_t q, int kind) {
        if (kind == 2 && st.armed.load() && s_ == st.track.load() && G()->tiers[0].removed.load() != st.rem0.load() &&
            st.of_chunk.fetch_add(1) == kStallAt) {
            st.phase = 3;  // (the holder releases tier 1's mutex: the snapshot can take its cut)
            while (st.phase.load() != 4) std::this_thread::yield();
        }
        std::lock_guard<std::mutex> lk(st.mu);
        st.seqs.insert({s_, q & ((1ull << 40) - 1)});
    });
    Global& g = *G();
    constexpr int64_t kBase = 79000000;
    constexpr size_t kN = 60000;
    std::thread writer([&] {
        st.track = current_slot()->ctx.track.load();
        size_t written = 0;
        auto emit = [&] {
            const size_t i = written++;
            svkt_test::instant_args(g_locs[i % 2], "i", kBase + static_cast<int64_t>(i));
        };
        while (written < 4000) emit();  // tier 0 overflows into tier 1: D(1) holds this thread's records
        service_run_once();
        std::thread holder([&] {
            std::lock_guard<std::mutex> lk(g.tiers[1].mu);
            st.phase = 1;
            while (st.phase.load() == 1) std::this_thread::yield();
        });
        while (st.phase.load() != 1) std::this_thread::yield();
        st.rem0 = g.tiers[0].removed.load();
        st.armed = true;
        // Only reclaim_drop takes tier 0's chunks now (the service is paused, demotion needs the mutex).
        while (written < kN && g.tiers[0].removed.load() == st.rem0.load()) emit();
        for (int i = 0; i < 200 && written < kN; ++i) emit();
        int one = 1;
        st.phase.compare_exchange_strong(one, 2);  // never stalled: let the holder go
        holder.join();
        st.done = true;
    });
    while (st.phase.load() != 3 && !st.done.load()) std::this_thread::yield();
    const bool stalled = st.phase.load() == 3;
    // Normal records of the writer missing between retained ones and not reported to the hook.
    auto unreported = [&](const Snapshot& s) {
        std::vector<uint64_t> seqs;
        for_each_record(s, [&](const rec::View& v) {
            if (v.src == st.track.load() && v.level == 1) seqs.push_back(v.seq);
        });
        std::sort(seqs.begin(), seqs.end());
        seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
        size_t n = 0;
        std::lock_guard<std::mutex> lk(st.mu);
        for (size_t i = 1; i < seqs.size(); ++i)
            for (uint64_t q = seqs[i - 1] + 2; q < seqs[i]; q += 2) n += st.seqs.count({st.track.load(), q}) == 0;
        return n;
    };
    size_t unrep_mid = 0;
    uint64_t dropped0 = 0, dropped1 = 0;
    uint32_t in_flight = 0;
    bool ok = false;
    if (stalled) {
        dropped0 = slow_path_stats().chunks_dropped;
        Snapshot s;
        ok = take_snapshot(s);
        in_flight = g.recycles_in_flight.load(std::memory_order_acquire);  // after the snapshot, as the test above
        dropped1 = slow_path_stats().chunks_dropped;
        if (ok) unrep_mid = unreported(s);
        st.phase = 4;
    }
    writer.join();
    g_loss_test_hook.store(nullptr);
    ASSERT_TRUE(stalled);
    ASSERT_TRUE(ok);
    SVKT_NOTE("mid-drop snapshot: missing and unreported Normal records "
              << unrep_mid << ", chunks_dropped " << dropped0 << " -> " << dropped1 << ", recycles_in_flight "
              << in_flight);
    EXPECT_GT(unrep_mid, 0);        // the scenario: records gone from the pool, not reported yet
    EXPECT_EQ(dropped0, dropped1);  // ... and chunks_dropped alone does not show it
    EXPECT_EQ(in_flight, 1);        // only the stalled drop (service paused): the snapshot is recognisable
    // Settled: the drop is counted and every record the snapshot lacked was reported.
    EXPECT_EQ(g.recycles_in_flight.load(std::memory_order_acquire), 0);
    EXPECT_GT(slow_path_stats().chunks_dropped, dropped1);
    Snapshot s2;
    ASSERT_TRUE(take_snapshot(s2));
    EXPECT_EQ(unreported(s2), 0);
    service_pause(false);
}

// a pinned FIFO head is demoted at once (no wait under the tier mutex) and reused only after unpin
TEST(Tiers, APinnedFIFOHeadIsDemotedAtOnceNoWaitUnderTheTierMutexAndReusedOnlyAfterUnpin) {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    // Mixed Detail/Normal chunks in tier 0: recycling one copies its Normal records to tier 1.
    uint64_t track = 0;
    std::thread([&] {
        for (int i = 0; i < 3000; ++i) {
            svkt_test::instant_args(g_locs[i % 2], "i", i);
            if (i == 0) track = current_track();
        }
    }).join();
    // Older chunks (of earlier test cases, e.g. Normal-only ones) may still be ahead of them in tier 0: recycle
    // those first, so the head is one of the mixed chunks written above.
    for (int guard = 0; guard < 64; ++guard) {
        {
            std::lock_guard<PoolMutex> lk(g.mu);
            const uint32_t h = g.tiers[0].head;
            if (h == kNone || g.chunks[h].owner_track.load() == track) break;
        }
        uint32_t freed = kNone;
        const ReclaimResult r = reclaim_step(g, 0, Wait::Block, &freed);
        if (r == ReclaimResult::Freed) {
            std::lock_guard<PoolMutex> lk(g.mu);
            push_free_locked(g, freed);
        } else if (r == ReclaimResult::Failed) {
            break;
        }
    }
    uint32_t head;
    uint32_t gen;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        head = g.tiers[0].head;
        ASSERT_NE(head, kNone);
        gen = g.chunks[head].generation.load();
        ASSERT_NE((g.chunks[head].levels & 1u), 0);  // not all-qualifying: no whole move
    }
    ChunkInfo info;
    ASSERT_TRUE(pin_chunk(g, head, gen, &info));  // a reader is copying the head
    const uint32_t committed = g.chunks[head].committed.load();
    std::vector<uint8_t> before(chunk_data(g, head), chunk_data(g, head) + committed);
    const uint64_t demoted0 = g.events_demoted.load();
    uint32_t freed = kNone;
    const auto t0 = std::chrono::steady_clock::now();
    const ReclaimResult r = reclaim_step(g, 0, Wait::Block, &freed);
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    SVKT_NOTE("reclaim_step with a pinned head took " << us << " us");
    EXPECT_EQ(r, ReclaimResult::Deferred);
    EXPECT_EQ(freed, kNone);
    EXPECT_GT(g.events_demoted.load(), demoted0);  // its Normal records went to tier 1
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_NE(g.tiers[0].head, head);
        EXPECT_EQ(g.chunks[head].state, ChunkState::Recycling);
        EXPECT_NE(g.chunks[head].generation.load(), gen);  // no new pin
        EXPECT_EQ(g.limbo_head, head);
    }
    // The reader's copy is unaffected: same bytes, same committed count.
    EXPECT_EQ(g.chunks[head].committed.load(std::memory_order_acquire), committed);
    EXPECT_EQ(std::memcmp(before.data(), chunk_data(g, head), committed), 0);
    // The tier-1 mutex is not held by anyone (application threads only try it).
    EXPECT_TRUE(g.tiers[1].mu.try_lock());
    g.tiers[1].mu.unlock();
    // Still pinned: maintenance keeps it in limbo; once unpinned it is freed.
    service_run_once();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.limbo_head, head);
    }
    unpin_chunk(g, head);
    service_run_once();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        EXPECT_EQ(g.limbo_head, kNone);
        EXPECT_EQ(g.chunks[head].state, ChunkState::Free);
    }
    const TierCounts c = counts();
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    EXPECT_EQ(used + c.free_count, c.nchunks);
    File f = save_and_load("limbo.svkt");
    EXPECT_TRUE(f.errors.empty());
    service_pause(false);
}

// TierCoverage never claims history that aged out of the last tier, and tier ranges do not overlap
TEST(Tiers, TierCoverageNeverClaimsHistoryThatAgedOutOfTheLastTierAndTierRangesDoNotOverlap) {
    ensure_init();
    service_pause(false);
    uint64_t w0 = 0;
    std::thread([&] {
        w0 = current_track();
        for (int i = 0; i < 3000; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
        w0 = current_track();
    }).join();
    ASSERT_NE(w0, 0);
    // Push everything of w0 out of every tier (this thread records; the pool is 128 KiB).
    auto w0_records = [&](const Snapshot& s) {
        size_t n = 0;
        for_each_record(s, [&](const rec::View& v) { n += v.src == w0; });
        return n;
    };
    Snapshot s;
    for (int round = 0; round < 200; ++round) {
        for (int i = 0; i < 5000; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
        ASSERT_TRUE(take_snapshot(s));
        if (w0_records(s) == 0) break;
    }
    ASSERT_EQ(w0_records(s), 0);
    for (const auto& ci : s.coverage) {
        EXPECT_LE(ci.t_first, ci.t_last);
        if (ci.src == w0) {
            ADD_FAILURE() << "coverage for a thread with no retained record: tier " << int(ci.tier) << " ["
                          << ci.t_first << ", " << ci.t_last << "]";
        }
    }
    // Per thread, older tiers cover older time: ranges of different tiers do not overlap.
    std::map<uint64_t, std::map<uint8_t, std::pair<uint64_t, uint64_t>>> per;
    for (const auto& ci : s.coverage) per[ci.src][ci.tier] = {ci.t_first, ci.t_last};
    for (const auto& kv : per)
        for (const auto& a : kv.second)
            for (const auto& b : kv.second)
                if (a.first < b.first) {
                    SCOPED_TRACE(::testing::Message()
                                 << "src " << kv.first << " tier " << int(a.first) << " vs " << int(b.first));
                    EXPECT_GE(a.second.first, b.second.second);
                }
}

// TierCoverage stays consistent with the copied data when demotion runs during the snapshot
TEST(Tiers, TierCoverageStaysConsistentWithTheCopiedDataWhenDemotionRunsDuringTheSnapshot) {
    // A snapshot copies the chunks first and reads the threads' discard bookkeeping afterwards.
    // Demotion that runs in between (simulated deterministically by the test hook) discards
    // records of which the snapshot still holds the tier-0 copy: the coverage must not claim
    // reduced detail over them (no Detail record inside a range with min_level Normal), and the
    // tier ranges of the thread must stay disjoint.
    ensure_init();
    service_pause(true);
    service_run_once();
    uint64_t w = 0;
    std::thread([&] {
        svkt::set_thread_name("cov-skew-writer");
        (void)current_slot();  // attach
        w = current_track();
        for (int i = 0; i < 20000; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
    }).join();
    ASSERT_NE(w, 0);
    service_run_once();  // every tier within budget; the writer's newest chunks are in tier 0
    static std::atomic<int> hook_runs{0};
    hook_runs = 0;
    g_snapshot_test_hook.store(+[] {
        // Another thread records enough to push tier 0 over budget; maintenance then demotes the
        // oldest tier-0 chunks (the writer's) into tier 1, discarding their Detail records.
        std::thread([] {
            for (int i = 0; i < 500; ++i) svkt_test::instant_args(g_locs[i % 4], "i", i);
        }).join();
        service_run_once();
        hook_runs.fetch_add(1);
    });
    Snapshot s;
    const bool ok = take_snapshot(s);
    g_snapshot_test_hook.store(nullptr);
    ASSERT_TRUE(ok);
    ASSERT_EQ(hook_runs.load(), 1);
    std::map<uint8_t, std::pair<uint64_t, uint64_t>> cov;  // tier -> range
    std::map<uint8_t, uint8_t> cov_min;
    std::string desc;
    for (const auto& ci : s.coverage) {
        if (ci.src != w) continue;
        EXPECT_LE(ci.t_first, ci.t_last);
        cov[ci.tier] = {ci.t_first, ci.t_last};
        cov_min[ci.tier] = ci.min_level;
        desc += "tier " + std::to_string(ci.tier) + " [" + std::to_string(ci.t_first) + ", " +
                std::to_string(ci.t_last) + "]; ";
    }
    SCOPED_TRACE(::testing::Message() << "coverage: " << desc);
    ASSERT_TRUE(cov.count(0));
    ASSERT_TRUE(cov.count(1));
    for (const auto& a : cov)
        for (const auto& b : cov)
            if (a.first < b.first) {
                SCOPED_TRACE(::testing::Message() << "tier " << int(a.first) << " vs " << int(b.first));
                EXPECT_GE(a.second.first, b.second.second);
            }
    size_t bad = 0, records = 0;
    for_each_record(s, [&](const rec::View& v) {
        if (v.src != w) return;
        ++records;
        const uint64_t t = rec::end_time(v);
        for (const auto& c : cov)
            if (t >= c.second.first && t <= c.second.second && v.level < cov_min[c.first]) ++bad;
    });
    EXPECT_GT(records, 0);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

namespace {
// Writes `n` events of all four levels on a new thread; returns its track and, per event index, the
// tick bracket of the event and whether it was dropped (no chunk).
struct Written {
    uint64_t track = 0;
    std::vector<std::pair<uint64_t, uint64_t>> when;
    std::vector<uint8_t> dropped;
};
// every_batch: called on the writer thread after every `batch` events with the count written.
template <class Fn>
Written write_bracketed(int n, int64_t base, int batch, Fn&& every_batch) {
    Written w;
    w.when.resize(static_cast<size_t>(n));
    w.dropped.resize(static_cast<size_t>(n));
    std::thread([&] {
        ThreadSlot* t = current_slot();
        w.track = t->ctx.track.load();
        for (int i = 0; i < n; ++i) {
            if (i && i % batch == 0) every_batch(w, static_cast<size_t>(i));
            const uint64_t d0 = t->n_dropped_no_chunk.load();
            const uint64_t a = svkt::now_ticks();
            svkt_test::instant_args(g_locs[i % 4], "i", base + i);
            const uint64_t b = svkt::now_ticks();
            w.when[static_cast<size_t>(i)] = {a, b};
            w.dropped[static_cast<size_t>(i)] = t->n_dropped_no_chunk.load() != d0;
        }
    }).join();
    return w;
}
Written write_bracketed(int n, int64_t base) {
    return write_bracketed(n, base, n + 1, [](const Written&, size_t) {});
}

// TierCoverage must never claim a span over which a record of the thread at the range's
// min_level is missing from the snapshot (not dropped at recording time: that is an accounted gap).
size_t coverage_overclaims(const Snapshot& s, const Written& w, int64_t base, std::string* desc,
                           size_t written = ~size_t{0}) {
    std::set<int64_t> present;
    for_each_record(s, [&](const rec::View& v) {
        if (v.src == w.track) present.insert(arg_i(v) - base);
    });
    size_t bad = 0;
    for (const auto& ci : s.coverage) {
        if (ci.src != w.track) continue;
        for (size_t i = 0; i < w.when.size() && i < written; ++i) {
            const int level = static_cast<int>(i % 4);
            if (level < ci.min_level || w.dropped[i] || present.count(static_cast<int64_t>(i))) continue;
            if (ci.t_first <= w.when[i].first && w.when[i].second <= ci.t_last) {
                if (++bad <= 3 && desc)
                    *desc += "tier " + std::to_string(ci.tier) + " [" + std::to_string(ci.t_first) + ", " +
                             std::to_string(ci.t_last) + "] claims missing level-" + std::to_string(level) +
                             " record " + std::to_string(i) + "; ";
            }
        }
    }
    return bad;
}
}  // namespace

// discard ranges applied without the pool lock (app thread past its spin budget) never let coverage over-claim
TEST(Tiers, DiscardRangesAppliedWithoutThePoolLockAppThreadPastItsSpinBudgetNeverLetCoverageOverClaim) {
    // Application threads demote tier 1's oldest chunk into tier 2 (service paused) and cannot get
    // the pool lock for the discard bookkeeping of the Normal records dropped on entry to tier 2
    // (forced by the test hook; tier 1's own Detail discards were recorded normally). They must
    // apply it anyway: skipping it would leave tier 1's floor at the newest Important record of
    // tier 2, so tier 1 would claim Normal completeness over the Normal records discarded after it.
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    constexpr int64_t kBase = 50000000;
    const Written w = write_bracketed(20000, kBase);
    service_run_once();  // within budget, bookkeeping under the lock
    const uint64_t unl0 = g.cov_unlocked_updates.load();
    size_t bad = 0, steps = 0, with_cov = 0;
    std::string desc;
    g_try_fail_mask.store(TrySiteDiscardFlushDeep);
    for (int k = 0; k < 12; ++k) {
        uint32_t freed = kNone;
        ReclaimResult r = ReclaimResult::Failed;
        std::thread([&] { r = reclaim_step(g, 1, Wait::Try, &freed); }).join();  // a fresh "application thread"
        if (r == ReclaimResult::Freed) {
            ++steps;
            std::lock_guard<PoolMutex> lk(g.mu);
            push_free_locked(g, freed);
        }
        Snapshot s;
        ASSERT_TRUE(take_snapshot(s));
        bad += coverage_overclaims(s, w, kBase, &desc);
        for (const auto& ci : s.coverage) with_cov += ci.src == w.track && ci.tier == 1;
    }
    g_try_fail_mask.store(0);
    SVKT_NOTE(steps << " application-thread demotions out of tier 1, " << with_cov
                    << " snapshots with tier-1 coverage");
    EXPECT_GT(steps, 0);
    EXPECT_GT(g.cov_unlocked_updates.load(), unl0);
    EXPECT_GT(with_cov, 0);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a snapshot does not wait for an in-flight multi-source recycle, and its coverage never claims that chunk
TEST(Tiers, ASnapshotDoesNotWaitForAnInFlightMultiSourceRecycleAndItsCoverageNeverClaimsThatChunk) {
    // R5: the snapshot used to wait (up to 20 ms) for every in-flight recycle before reading the
    // threads' discard / t_lost bookkeeping, and to read it anyway on timeout. A recycler (here the
    // last tier's head, a multi-source chunk, parked by the test hook right after its take) now
    // registers its pending bookkeeping under the pool lock, and the snapshot applies it
    // conservatively instead of waiting.
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    constexpr int64_t kBase = 60000000;
    const Written w = write_bracketed(30000, kBase);
    service_run_once();
    uint32_t head = kNone, gen = 0;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        head = g.tiers[2].head;
        ASSERT_NE(head, kNone);
        ASSERT_EQ(g.chunks[head].owner_track.load(), 0);  // demotion chunk: several sources
        gen = g.chunks[head].generation.load();
    }
    // End time of the newest record of w in the head (gone once it is recycled).
    uint64_t head_tmax = 0;
    {
        std::vector<uint8_t> buf(kChunk);
        ChunkInfo info;
        const uint32_t n = copy_chunk(g, ChunkRef{head, gen}, 0, buf.data(), &info);
        ASSERT_NE(n, kNone);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            ASSERT_TRUE(rec::decode(buf.data() + off, n - off, 0, v));
            off += v.size;
            if (v.src == w.track) head_tmax = std::max(head_tmax, rec::end_time(v));
        }
    }
    ASSERT_NE(head_tmax, 0);
    static std::atomic<int> parked{0};
    static std::atomic<bool> unpark{false};
    parked = 0;
    unpark = false;
    g_recycle_test_hook.store(+[](uint32_t) {
        parked = 1;
        while (!unpark.load()) std::this_thread::yield();
    });
    uint32_t freed = kNone;
    ReclaimResult r = ReclaimResult::Failed;
    std::thread rc([&] { r = reclaim_step(g, 2, Wait::Block, &freed); });
    while (!parked.load()) std::this_thread::yield();
    const auto t0 = std::chrono::steady_clock::now();
    Snapshot s;
    const bool ok = take_snapshot(s);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    unpark = true;
    rc.join();
    g_recycle_test_hook.store(nullptr);
    ASSERT_TRUE(ok);
    ASSERT_EQ(r, ReclaimResult::Freed);
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        push_free_locked(g, freed);
    }
    SVKT_NOTE("snapshot with a recycle in flight: " << ms << " ms");
    size_t claims = 0;
    for (const auto& ci : s.coverage)
        if (ci.src == w.track && ci.t_first <= head_tmax) {
            ++claims;
            SVKT_NOTE("tier " << int(ci.tier) << " [" << ci.t_first << ", " << ci.t_last
                              << "] reaches into the recycled chunk (<= " << head_tmax << ")");
        }
    EXPECT_EQ(claims, 0);
    std::string desc;
    EXPECT_EQ(coverage_overclaims(s, w, kBase, &desc), 0);
    SCOPED_TRACE(desc);
    service_pause(false);
}

namespace {
// State of the writer that takes a snapshot itself and, from g_snapshot_writing_test_hook, fills and
// recycles its copied writing chunk (test below).
struct RecycledWriting {
    static constexpr int64_t kBase = 70000000;
    Written w;
    ThreadSlot* t = nullptr;
    size_t next = 0;
    uint32_t a = kNone, a_gen = 0;  // the writing chunk the snapshot copied
    bool a_recycled = false;
    int hook_runs = 0;
    void emit() {
        const size_t i = next++;
        const uint64_t d0 = t->n_dropped_no_chunk.load();
        const uint64_t ta = svkt::now_ticks();
        svkt_test::instant_args(g_locs[i % 4], "i", kBase + static_cast<int64_t>(i));
        w.when[i] = {ta, svkt::now_ticks()};
        w.dropped[i] = t->n_dropped_no_chunk.load() != d0;
    }
};
RecycledWriting* g_rw = nullptr;
}  // namespace

// a writing chunk recycled during the snapshot does not let tier 0 claim the records it lost
TEST(Tiers, AWritingChunkRecycledDuringTheSnapshotDoesNotLetTier0ClaimTheRecordsItLost) {
    // take_snapshot() copies the threads' writing chunks before it lists tier 0's FIFO. Under
    // overload, a copied writing chunk can fill up, close and be demoted into tier 1 before the
    // listing (the Detail records written after its copy are discarded), while newer chunks of the
    // same thread are listed and copied. The copy must then be aged like the predecessors of any
    // recycled chunk; kept in tier 0, tier 0's coverage spans the discarded records (stress harness
    // tests/stress: "silent hole ... neighbours <seq> (tier 0 src 0) and <seq> (tier 0 src 1)").
    ensure_init();
    service_pause(true);
    service_run_once();
    RecycledWriting rw;
    constexpr size_t kN = 4000;
    rw.w.when.resize(kN);
    rw.w.dropped.resize(kN);
    g_rw = &rw;
    g_snapshot_writing_test_hook.store(+[] {
        RecycledWriting& h = *g_rw;
        Global& gg = *G();
        ++h.hook_runs;
        h.a = h.t->chunk.load();
        h.a_gen = gg.chunks[h.a].generation.load();
        // Fill the copied chunk and close two more chunks of this thread (listed and copied below).
        uint32_t cur = h.a;
        for (int switches = 0; switches < 3 && h.next < h.w.when.size();) {
            h.emit();
            if (h.t->chunk.load() != cur) {
                cur = h.t->chunk.load();
                ++switches;
            }
        }
        // Demote tier 0's oldest chunks until the copied chunk is gone (what the service or an
        // application thread does under overload).
        for (int guard = 0; guard < 256 && gg.chunks[h.a].generation.load() == h.a_gen; ++guard) {
            uint32_t freed = kNone;
            const ReclaimResult r = reclaim_step(gg, 0, Wait::Block, &freed);
            if (r == ReclaimResult::Failed) break;
            if (r == ReclaimResult::Freed) {
                std::lock_guard<PoolMutex> lk(gg.mu);
                push_free_locked(gg, freed);
            }
        }
        h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
    });
    Snapshot s;
    bool ok = false;
    std::thread([&] {
        rw.t = current_slot();
        rw.w.track = rw.t->ctx.track.load();
        while (rw.next < 150) rw.emit();
        service_run_once();  // budgets and free reserve restored; this thread's chunk is half full
        for (int i = 0; i < 20; ++i) rw.emit();
        ok = take_snapshot(s);
        rw.w.when.resize(rw.next);
        rw.w.dropped.resize(rw.next);
    }).join();
    g_snapshot_writing_test_hook.store(nullptr);
    g_rw = nullptr;
    ASSERT_TRUE(ok);
    ASSERT_EQ(rw.hook_runs, 1);
    ASSERT_TRUE(rw.a_recycled);
    // The scenario: newer chunks of the thread were copied from tier 0's FIFO.
    size_t newer = 0;
    for (const SnapChunk& c : s.chunks) {
        if (c.tier != 0 || c.source != 1) continue;
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            ASSERT_TRUE(rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v));
            off += v.size;
            newer += v.src == rw.w.track;
        }
    }
    EXPECT_GT(newer, 0);
    std::string desc;
    const size_t bad = coverage_overclaims(s, rw.w, RecycledWriting::kBase, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

namespace {
// A thread whose writing chunk A the snapshot copied (W) and that then closes A, B and C: listed in
// tier 0 as A, B, C (A at the FIFO head). After the listing, a copy fails:
//  * ListedWritingRecycled: A itself is demoted (its copy fails while no F0 copy was taken yet);
//  * LaterCopyFails: A is pinned (as by another reader) and B, Detail records only, is discarded
//    out of order, so A's F0 copy succeeds and B's fails.
// Either way the W copy of A must be aged with the F0 copies before the failure: kept in tier 0, it
// lets tier 0 claim A's later Detail records and B's, which are gone.
struct ListedWriting {
    enum Mode { ListedWritingRecycled, LaterCopyFails };
    static constexpr int64_t kBase = 71000000;
    Mode mode = ListedWritingRecycled;
    Written w;
    ThreadSlot* t = nullptr;
    size_t next = 0;
    uint32_t a = kNone, a_gen = 0, b = kNone, b_gen = 0;
    bool a_head = false, a_recycled = false, b_recycled = false;
    int writing_runs = 0, listed_runs = 0;
    // detail_only: skips to the next index with level Detail (i % 4 == 0); skipped indices count as
    // never written.
    void emit(bool detail_only) {
        if (detail_only)
            while (next < w.when.size() && next % 4 != 0) w.dropped[next++] = 1;
        if (next >= w.when.size()) return;
        const size_t i = next++;
        const uint64_t d0 = t->n_dropped_no_chunk.load();
        const uint64_t ta = svkt::now_ticks();
        svkt_test::instant_args(g_locs[i % 4], "i", kBase + static_cast<int64_t>(i));
        w.when[i] = {ta, svkt::now_ticks()};
        w.dropped[i] = t->n_dropped_no_chunk.load() != d0;
    }
};
ListedWriting* g_lw = nullptr;

ReclaimResult recycle_tier0_head(Global& gg) {
    uint32_t freed = kNone;
    const ReclaimResult r = reclaim_step(gg, 0, Wait::Block, &freed);
    if (r == ReclaimResult::Freed) {
        std::lock_guard<PoolMutex> lk(gg.mu);
        push_free_locked(gg, freed);
    }
    return r;
}

void run_listed_writing(ListedWriting::Mode mode) {
    ensure_init();
    service_pause(true);
    service_run_once();
    ListedWriting lw;
    lw.mode = mode;
    constexpr size_t kN = 4000;
    lw.w.when.resize(kN);
    lw.w.dropped.resize(kN);
    g_lw = &lw;
    g_snapshot_writing_test_hook.store(+[] {
        ListedWriting& h = *g_lw;
        Global& gg = *G();
        ++h.writing_runs;
        h.a = h.t->chunk.load();
        h.a_gen = gg.chunks[h.a].generation.load();
        // A and B get Detail records only (B: nothing qualifies for tier 1), C all levels.
        uint32_t cur = h.a;
        for (int switches = 0; switches < 3 && h.next < h.w.when.size();) {
            h.emit(switches < 2);
            if (h.t->chunk.load() != cur) {
                cur = h.t->chunk.load();
                if (++switches == 1) {
                    h.b = cur;
                    h.b_gen = gg.chunks[cur].generation.load();
                }
            }
        }
        // The older chunks go: A becomes tier 0's head (listed first).
        for (int guard = 0; guard < 256; ++guard) {
            {
                std::lock_guard<PoolMutex> lk(gg.mu);
                if (gg.tiers[0].head == h.a) break;
            }
            if (recycle_tier0_head(gg) == ReclaimResult::Failed) break;
        }
        std::lock_guard<PoolMutex> lk(gg.mu);
        h.a_head = gg.tiers[0].head == h.a && gg.chunks[h.a].generation.load() == h.a_gen;
    });
    g_snapshot_listed_test_hook.store(+[](uint32_t tier) {
        if (tier != 0) return;
        ListedWriting& h = *g_lw;
        Global& gg = *G();
        ++h.listed_runs;
        if (h.mode == ListedWriting::ListedWritingRecycled) {
            recycle_tier0_head(gg);  // A: demoted, its Detail records discarded
        } else {
            ChunkInfo info;
            if (pin_chunk(gg, h.a, h.a_gen, &info)) {
                recycle_tier0_head(gg);  // skips the pinned head: B is discarded
                unpin_chunk(gg, h.a);
            }
        }
        h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
        h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
    });
    Snapshot s;
    bool ok = false;
    std::thread([&] {
        lw.t = current_slot();
        lw.w.track = lw.t->ctx.track.load();
        while (lw.next < 150) lw.emit(false);
        service_run_once();  // budgets and free reserve restored; this thread's chunk is part full
        for (int i = 0; i < 20; ++i) lw.emit(false);
        ok = take_snapshot(s);
        lw.w.when.resize(lw.next);
        lw.w.dropped.resize(lw.next);
    }).join();
    g_snapshot_writing_test_hook.store(nullptr);
    g_snapshot_listed_test_hook.store(nullptr);
    g_lw = nullptr;
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(ok));
    SVKT_THROW_ON_FAILURE(EXPECT_EQ(lw.writing_runs, 1));
    SVKT_THROW_ON_FAILURE(EXPECT_EQ(lw.listed_runs, 1));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(lw.a_head));
    if (mode == ListedWriting::ListedWritingRecycled) {
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(lw.a_recycled));
    } else {
        SVKT_THROW_ON_FAILURE(EXPECT_FALSE(lw.a_recycled));
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(lw.b_recycled));
    }
    // Newer chunks of the thread (C, D) were copied as tier 0 data.
    size_t newer = 0;
    for (const SnapChunk& c : s.chunks) {
        if (c.tier != 0) continue;
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            SVKT_THROW_ON_FAILURE(
                EXPECT_TRUE(rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)));
            off += v.size;
            newer += v.src == lw.w.track;
        }
    }
    EXPECT_GT(newer, 0);
    std::string desc;
    const size_t bad = coverage_overclaims(s, lw.w, ListedWriting::kBase, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}
}  // namespace

// a listed writing chunk whose own copy fails first (no F0 copy yet) is aged with its W copy
TEST(Tiers, AListedWritingChunkWhoseOwnCopyFailsFirstNoF0CopyYetIsAgedWithItsWCopy) {
    run_listed_writing(ListedWriting::ListedWritingRecycled);
}

// a listed writing chunk is aged with the F0 copies when a later listed chunk fails to copy
TEST(Tiers, AListedWritingChunkIsAgedWithTheF0CopiesWhenALaterListedChunkFailsToCopy) {
    run_listed_writing(ListedWriting::LaterCopyFails);
}

namespace {
// A writer thread that takes a snapshot itself while the snapshot hooks script tier 0 and tier 1
// (tests below). emit(mask): writes the next event whose level (index % 4) is in mask; skipped
// indices count as never written.
struct Scripted {
    int64_t base = 0;
    Written w;
    ThreadSlot* t = nullptr;
    size_t next = 0;
    uint32_t a = kNone, a_gen = 0, b = kNone, b_gen = 0, y = kNone, y_gen = 0;
    ReclaimResult r_a = ReclaimResult::Failed, r_b = ReclaimResult::Failed;
    bool a_head = false, a_moved = false, a_recycled = false, b_recycled = false, y_recycled = false;
    int writing_runs = 0, listed_runs = 0, cut_runs = 0;
    // removed[k] of a tier, as read by a hook (rem1: at the writing hook; rem2: at tier 2's cut hook)
    uint64_t rem1 = 0, rem2 = 0;
    bool rem1_same = false, rem1_changed = false, rem2_changed = false, h_recycled = false;
    static constexpr unsigned kAll = 0xF, kNormal = 1u << 1, kDetail = 1u << 0;
    size_t chunk_first = 0;  // index of the first event written into the thread's current chunk
    size_t a_first = 0;      // chunk_first of A
    size_t b_first = 0;      // chunk_first of B
    bool b_moved = false;
    void emit(unsigned mask) {
        while (next < w.when.size() && !(mask & (1u << (next % 4)))) w.dropped[next++] = 1;
        if (next >= w.when.size()) return;
        const size_t i = next++;
        const uint64_t d0 = t->n_dropped_no_chunk.load();
        const uint32_t c0 = t->chunk.load();
        const uint64_t ta = svkt::now_ticks();
        svkt_test::instant_args(g_locs[i % 4], "i", base + static_cast<int64_t>(i));
        w.when[i] = {ta, svkt::now_ticks()};
        w.dropped[i] = t->n_dropped_no_chunk.load() != d0;
        if (t->chunk.load() != c0) chunk_first = i;  // (a switch puts the event into the new chunk)
    }
    // Writes with masks[s] until the thread switched chunks masks.size() times; A = the chunk
    // writing now, B = the next one.
    void fill(std::initializer_list<unsigned> masks) {
        a_first = chunk_first;
        a = t->chunk.load();
        a_gen = G()->chunks[a].generation.load();
        uint32_t cur = a;
        size_t switches = 0;
        const std::vector<unsigned> m(masks);
        while (switches < m.size() && next < w.when.size()) {
            // Near the end of a chunk, only levels both this chunk's and the next one's masks allow: the
            // event that switches chunks lands in the next chunk, and each chunk holds its mask's
            // levels only.
            unsigned mask = m[switches];
            const bool near_full = G()->chunks[cur].committed.load() + 128 > G()->chunk_size;
            if (near_full && switches + 1 < m.size() && (mask & m[switches + 1])) mask &= m[switches + 1];
            emit(mask);
            if (t->chunk.load() != cur) {
                cur = t->chunk.load();
                if (++switches == 1) {
                    b = cur;
                    b_gen = G()->chunks[cur].generation.load();
                    b_first = chunk_first;
                }
            }
        }
    }
    // Recycles tier 0's oldest chunks until A is the head.
    void a_to_head() {
        Global& gg = *G();
        for (int guard = 0; guard < 256; ++guard) {
            {
                std::lock_guard<PoolMutex> lk(gg.mu);
                if (gg.tiers[0].head == a) break;
            }
            if (recycle_tier0_head(gg) == ReclaimResult::Failed) break;
        }
        std::lock_guard<PoolMutex> lk(gg.mu);
        a_head = gg.tiers[0].head == a && gg.chunks[a].generation.load() == a_gen;
    }
    size_t tier_records(const Snapshot& s, uint8_t tier) const {
        size_t n = 0;
        for (const SnapChunk& c : s.chunks) {
            if (c.tier != tier) continue;
            rec::View v;
            for (size_t off = 0; off < c.bytes.size();) {
                if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
                off += v.size;
                n += v.src == w.track;
            }
        }
        return n;
    }
};
Scripted* g_sc = nullptr;

// Runs the scripted writer: events with pre_mask until pre_switches chunk switches, a service pass,
// 20 more, then the snapshot with the given hooks.
Snapshot run_scripted(Scripted& sc, int64_t base, size_t pre_switches, unsigned pre_mask, void (*writing_hook)(),
                      void (*listed_hook)(uint32_t), void (*cut_hook)(uint32_t) = nullptr) {
    constexpr size_t kN = 40000;
    sc.base = base;
    sc.w.when.resize(kN);
    sc.w.dropped.resize(kN);
    g_sc = &sc;
    g_snapshot_writing_test_hook.store(writing_hook);
    g_snapshot_listed_test_hook.store(listed_hook);
    g_snapshot_cut_test_hook.store(cut_hook);
    Snapshot s;
    bool ok = false;
    std::thread([&] {
        sc.t = current_slot();
        sc.w.track = sc.t->ctx.track.load();
        uint32_t cur = sc.t->chunk.load();
        for (size_t switches = 0; switches < pre_switches && sc.next < kN / 2;) {
            sc.emit(pre_mask);
            if (sc.t->chunk.load() != cur) {
                cur = sc.t->chunk.load();
                ++switches;
            }
        }
        service_run_once();  // budgets and free reserve restored; this thread's chunk is part full
        for (int i = 0; i < 20; ++i) sc.emit(pre_mask);
        ok = take_snapshot(s);
        sc.w.when.resize(sc.next);
        sc.w.dropped.resize(sc.next);
    }).join();
    g_snapshot_writing_test_hook.store(nullptr);
    g_snapshot_listed_test_hook.store(nullptr);
    g_snapshot_cut_test_hook.store(nullptr);
    g_sc = nullptr;
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(ok));
    return s;
}

uint64_t removed_of(uint32_t k) { return G()->tiers[k].removed.load(); }

// Recycles tier k's oldest chunk (service step); true if it left the FIFO.
bool recycle_head(Global& gg, uint32_t k) {
    uint32_t freed = kNone;
    const ReclaimResult r = reclaim_step(gg, k, Wait::Block, &freed);
    if (r == ReclaimResult::Freed) {
        std::lock_guard<PoolMutex> lk(gg.mu);
        push_free_locked(gg, freed);
    }
    return r != ReclaimResult::Failed;
}

// The tier-0 part of the scripts below (as in the test "a copy aged into tier 1 is aged again ..."):
// A (the copied writing chunk), B and C are listed in tier 0 with A at the head; after the listing,
// A and B are demoted, so their copies fail and the W copy of A is aged into tier 1 by the snapshot
// (aged[1]). Their records sit in tier 1 (y: the tier-1 chunk closed meanwhile, if any, and D(1)).
void script_writing_abc() {
    Scripted& h = *g_sc;
    ++h.writing_runs;
    h.rem1 = removed_of(1);  // = the snapshot's base for tier 1 (nothing recycled since it was read)
    h.fill({Scripted::kAll, Scripted::kAll, Scripted::kAll});
    h.a_to_head();
}
void script_demote_ab_after_listing() {
    Scripted& h = *g_sc;
    Global& gg = *G();
    uint32_t tail0 = kNone;
    {
        std::lock_guard<PoolMutex> lk(gg.mu);
        tail0 = gg.tiers[1].tail;
    }
    h.r_a = recycle_tier0_head(gg);
    h.r_b = recycle_tier0_head(gg);
    std::lock_guard<PoolMutex> lk(gg.mu);
    h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
    h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
    if (gg.tiers[1].tail != tail0) {
        h.y = gg.tiers[1].tail;
        h.y_gen = gg.chunks[h.y].generation.load();
    }
}
// Tier 1's cut hook of these scripts: tier 1 removed nothing since the snapshot started, so before the
// fix the aged copy of A survived tier 1's staleness decision (the scenario's precondition).
void script_check_rem1() {
    Scripted& h = *g_sc;
    h.rem1_same = removed_of(1) == h.rem1;
}
}  // namespace

// a writing chunk moved whole into tier 1 before the listing does not let tier 0 claim its successors
TEST(Tiers, AWritingChunkMovedWholeIntoTier1BeforeTheListingDoesNotLetTier0ClaimItsSuccessors) {
    // CIO-R1: the copied writing chunk A (Normal records only) fills, closes and is moved whole into
    // tier 1 (same generation) before tier 0's FIFO is listed; the thread's next chunk B (all levels)
    // is demoted (its Detail records discarded), C is listed and copied. Kept as tier-0 data, the W
    // copy of A would let tier 0 claim Detail completeness across B.
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 72000000, 60, Scripted::kNormal,
        +[] {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.writing_runs;
            h.fill({Scripted::kNormal, Scripted::kAll, Scripted::kAll});
            h.a_to_head();
            h.r_a = recycle_tier0_head(gg);  // A: every record qualifies, moved whole
            h.r_b = recycle_tier0_head(gg);  // B: demoted, its Detail records discarded
            std::lock_guard<PoolMutex> lk(gg.mu);
            h.a_moved = gg.chunks[h.a].generation.load() == h.a_gen && gg.chunks[h.a].tier == 1 &&
                        gg.chunks[h.a].state.load() == ChunkState::Closed;
            h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
        },
        nullptr);
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_EQ(sc.r_a, ReclaimResult::Moved);
    ASSERT_TRUE(sc.a_moved);
    ASSERT_EQ(sc.r_b, ReclaimResult::Freed);
    ASSERT_TRUE(sc.b_recycled);
    EXPECT_GT(sc.tier_records(s, 0), 0);  // C (and the writing chunk) copied as tier-0 data
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a copy aged into tier 1 is aged again when a tier-1 copy fails (tier 1 does not claim tier 2's losses)
TEST(Tiers, ACopyAgedIntoTier1IsAgedAgainWhenATier1CopyFailsTier1DoesNotClaimTier2sLosses) {
    // The W copy of A is aged into tier 1 by the snapshot (A and B are demoted after tier 0's
    // listing, so their copies fail). Their records sit in tier 1 (Y: the tier-1 chunk closed while
    // they were demoted, and D(1)). After tier 1's cut, Y is demoted into tier 2 (Normal records
    // discarded), so its copy fails. Kept in tier 1, the aged copy of A (older than Y's records)
    // would let tier 1 claim Normal completeness over Y's span, while tier 2's range ends before
    // it (stress harness: "silent hole ... lv 1 ... inside tier-1 coverage", tier-2 neighbours).
    // (The aged copy is now dropped at tier 1's cut instead, its source having been recycled, and
    // A's records are taken from Y and D(1), aged with Y in place: see the two tests below that start
    // the same way.)
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 73000000, 2, Scripted::kAll,
        +[] {
            Scripted& h = *g_sc;
            ++h.writing_runs;
            h.fill({Scripted::kAll, Scripted::kAll, Scripted::kAll});
            h.a_to_head();
        },
        +[](uint32_t tier) {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.listed_runs;
            if (tier == 0) {
                uint32_t tail0 = kNone;
                {
                    std::lock_guard<PoolMutex> lk(gg.mu);
                    tail0 = gg.tiers[1].tail;
                }
                h.r_a = recycle_tier0_head(gg);  // A and B demoted: their tier-0 copies fail
                h.r_b = recycle_tier0_head(gg);
                std::lock_guard<PoolMutex> lk(gg.mu);
                h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
                h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
                if (gg.tiers[1].tail != tail0) {
                    h.y = gg.tiers[1].tail;
                    h.y_gen = gg.chunks[h.y].generation.load();
                }
            } else if (tier == 1 && h.y != kNone) {
                for (int guard = 0; guard < 64 && gg.chunks[h.y].generation.load() == h.y_gen; ++guard) {
                    uint32_t freed = kNone;
                    const ReclaimResult r = reclaim_step(gg, 1, Wait::Block, &freed);
                    if (r == ReclaimResult::Failed) break;
                    if (r == ReclaimResult::Freed) {
                        std::lock_guard<PoolMutex> lk(gg.mu);
                        push_free_locked(gg, freed);
                    }
                }
                h.y_recycled = gg.chunks[h.y].generation.load() != h.y_gen;
            }
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_EQ(sc.listed_runs, 3);
    ASSERT_TRUE(sc.a_head);
    ASSERT_TRUE(sc.a_recycled);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_NE(sc.y, kNone);
    ASSERT_TRUE(sc.y_recycled);
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a chunk moved whole into tier 1 after its tier-0 copy does not let tier 0 claim its successors
TEST(Tiers, AChunkMovedWholeIntoTier1AfterItsTier0CopyDoesNotLetTier0ClaimItsSuccessors) {
    // A (Normal records only) and B (all levels) are listed and copied from tier 0. Before
    // tier 1's cut, A is moved whole into tier 1 (same generation) and B is demoted (its Detail
    // records discarded), and tier 1 removes a chunk, so B's copy is stale and B's records are
    // taken from D(1). Kept as tier-0 data, the copy of A (older than B) would let tier 0 claim
    // Detail completeness across B.
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 74000000, 60, Scripted::kNormal,
        +[] {
            Scripted& h = *g_sc;
            ++h.writing_runs;
            h.fill({Scripted::kNormal, Scripted::kAll, Scripted::kAll});
            h.a_to_head();
        },
        nullptr,
        +[](uint32_t tier) {
            if (tier != 1) return;
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.cut_runs;
            h.r_a = recycle_tier0_head(gg);  // A: every record qualifies, moved whole
            h.r_b = recycle_tier0_head(gg);  // B: demoted, its Detail records discarded
            uint32_t head = kNone;
            {
                std::lock_guard<PoolMutex> lk(gg.mu);
                head = gg.tiers[1].head;
            }
            const uint64_t r0 = removed_of(1);
            if (head != h.a) recycle_head(gg, 1);  // tier 1's oldest chunk leaves: B's copy is stale
            h.rem1_changed = removed_of(1) != r0;
            std::lock_guard<PoolMutex> lk(gg.mu);
            h.a_moved = gg.chunks[h.a].generation.load() == h.a_gen && gg.chunks[h.a].tier == 1 &&
                        gg.chunks[h.a].state.load() == ChunkState::Closed;
            h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_EQ(sc.cut_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_EQ(sc.r_a, ReclaimResult::Moved);
    ASSERT_TRUE(sc.a_moved);
    ASSERT_EQ(sc.r_b, ReclaimResult::Freed);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_TRUE(sc.rem1_changed);
    EXPECT_GT(sc.tier_records(s, 0), 0);  // C (and the writing chunk) copied as tier-0 data
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a copy aged into tier 1 does not stay tier-1 data when its successors leave tier 1 after their copy
TEST(Tiers, ACopyAgedIntoTier1DoesNotStayTier1DataWhenItsSuccessorsLeaveTier1AfterTheirCopy) {
    // The W copy of A is aged into tier 1 by the snapshot (A and B are demoted after tier 0's
    // listing, so their copies fail); tier 1 removed nothing, so (formerly) that aged copy
    // survived tier 1's staleness decision while the copies of tier 1 skipped A's records as
    // duplicates. After tier 1's copies (B's records among them) and before tier 2's cut, tier 1
    // turns over into tier 2 (B's Normal records discarded) and tier 2 removes a chunk: tier 1's
    // copies are stale at tier 2's cut and B's records are taken from tier 2. The aged copy of A
    // (older) must not stay in tier 1: tier 1 would claim Normal completeness over B's span (stress
    // harness: "silent hole ... lv 1 ... inside tier-1 coverage", tier-2 demotion-chunk neighbours,
    // tier_order_inversions).
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 76000000, 2, Scripted::kAll, +[] { script_writing_abc(); },
        +[](uint32_t tier) {
            ++g_sc->listed_runs;
            if (tier == 0) script_demote_ab_after_listing();
        },
        +[](uint32_t tier) {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.cut_runs;
            if (tier == 1) {
                script_check_rem1();
                return;
            }
            h.rem2 = removed_of(2);
            // Close D(1) (it holds B's newest records) by demoting tier 0's next chunks into it ...
            uint32_t d1 = kNone, d1_gen = 0;
            {
                std::lock_guard<PoolMutex> lk(gg.mu);
                d1 = gg.tiers[1].demo;
                if (d1 != kNone) d1_gen = gg.chunks[d1].generation.load();
            }
            for (int guard = 0; guard < 64 && d1 != kNone; ++guard) {
                {
                    std::lock_guard<PoolMutex> lk(gg.mu);
                    if (gg.tiers[1].demo != d1) break;
                }
                if (!recycle_head(gg, 0)) break;
            }
            // ... and demote tier 1 into tier 2 up to and including it.
            for (int guard = 0; guard < 64 && d1 != kNone && gg.chunks[d1].generation.load() == d1_gen; ++guard)
                if (!recycle_head(gg, 1)) break;
            h.y_recycled = d1 != kNone && gg.chunks[d1].generation.load() != d1_gen;
            if (removed_of(2) == h.rem2) recycle_head(gg, 2);
            h.rem2_changed = removed_of(2) != h.rem2;
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_EQ(sc.cut_runs, 2);
    ASSERT_TRUE(sc.a_head);
    ASSERT_TRUE(sc.a_recycled);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_TRUE(sc.rem1_same);
    ASSERT_TRUE(sc.y_recycled);
    ASSERT_TRUE(sc.rem2_changed);
    // Per tier, no record of the thread retained in tier 2 is newer than one retained in tier 1.
    uint64_t max2 = 0, min1 = ~0ull;
    for (const SnapChunk& c : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            ASSERT_TRUE(rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v));
            off += v.size;
            if (v.src != sc.w.track) continue;
            if (c.tier == 2) max2 = std::max(max2, v.seq);
            if (c.tier == 1) min1 = std::min(min1, v.seq);
        }
    }
    EXPECT_FALSE((min1 != ~0ull && max2 > min1)) << "tier-2 seq " << max2 << " newer than tier-1 seq " << min1;
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a copy aged into tier 1 is not aged again over records that tier 1 still holds
TEST(Tiers, ACopyAgedIntoTier1IsNotAgedAgainOverRecordsThatTier1StillHolds) {
    // As above, the W copy of A is aged into tier 1 and (formerly) survived tier 1's staleness
    // decision (tier 1 removed nothing) while the copies of tier 1 (D(1), the chunk holding A's
    // records) skip A's records as duplicates. Then tier 1's oldest listed chunk fails to copy.
    // Formerly, the aged copy was aged again there (its Normal records dropped), so A's Normal
    // records were missing from the snapshot although tier 1 holds them, and tier 1's range (from
    // the thread's older tier-1 records listed after the failed chunk) spanned them.
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 77000000, 12, Scripted::kAll, +[] { script_writing_abc(); },
        +[](uint32_t tier) {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.listed_runs;
            if (tier == 0) {
                script_demote_ab_after_listing();
            } else if (tier == 1) {
                uint32_t head = kNone, head_gen = 0;
                {
                    std::lock_guard<PoolMutex> lk(gg.mu);
                    head = gg.tiers[1].head;
                    if (head != kNone) head_gen = gg.chunks[head].generation.load();
                }
                if (head != kNone) recycle_head(gg, 1);  // its copy fails: age_out(1) right at the start
                h.h_recycled = head != kNone && gg.chunks[head].generation.load() != head_gen;
            }
        },
        +[](uint32_t tier) {
            ++g_sc->cut_runs;
            if (tier == 1) script_check_rem1();
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_TRUE(sc.a_recycled);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_TRUE(sc.rem1_same);
    ASSERT_TRUE(sc.h_recycled);
    ASSERT_GE(s.chunks_missed, 3);  // A's and B's tier-0 copies and the recycled tier-1 head's
    // The scenario: tier 1 retains Normal records of the thread older than A's (listed after the
    // failed head), so a tier-1 range from them would span A's.
    bool older_normal = false;
    for (const SnapChunk& c : s.chunks) {
        if (c.tier != 1) continue;
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            ASSERT_TRUE(rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v));
            off += v.size;
            if (v.src == sc.w.track && v.level == 1 && arg_i(v) - sc.base < static_cast<int64_t>(sc.a_first))
                older_normal = true;
        }
    }
    ASSERT_TRUE(older_normal);
    // The thread's Normal records retained anywhere form one contiguous range (A's included).
    std::vector<int64_t> normal;
    for_each_record(s, [&](const rec::View& v) {
        if (v.src == sc.w.track && v.level == 1) normal.push_back(arg_i(v) - sc.base);
    });
    std::sort(normal.begin(), normal.end());
    normal.erase(std::unique(normal.begin(), normal.end()), normal.end());
    size_t missing = 0;
    for (size_t i = 1; i < normal.size(); ++i)
        for (int64_t q = normal[i - 1] + 4; q < normal[i]; q += 4)
            if (!sc.w.dropped[static_cast<size_t>(q)]) ++missing;
    EXPECT_EQ(missing, 0) << missing << " Normal records missing between retained ones";
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a chunk moved whole into tier 1 while tier 1 removed nothing stays tier-0 data with its older neighbours
TEST(Tiers, AChunkMovedWholeIntoTier1WhileTier1RemovedNothingStaysTier0DataWithItsOlderNeighbours) {
    // A (all levels), B (Normal records only, full) and C are listed and copied from tier 0. Before
    // tier 1's cut, A is demoted record by record into D(1) and B is moved whole into tier 1 (same
    // generation); tier 1 removes nothing, so A's copy stays tier-0 data (its records in tier 1 are
    // skipped there as duplicates). B's copy must stay tier-0 data too: re-taken from tier 1 alone,
    // B's records can vanish from the snapshot (here tier 1 is recycled through B before B is
    // copied) while tier 0's range, from A to C, spans them.
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    // Normal-only chunks before A move whole (D(1) is then empty when A is demoted); A holds Detail and
    // Normal records, so its demotion fills D(1) between half and full and B moves whole after it.
    const Snapshot s = run_scripted(
        sc, 79000000, 30, Scripted::kNormal,
        +[] {
            Scripted& h = *g_sc;
            ++h.writing_runs;
            h.fill({Scripted::kDetail | Scripted::kNormal, Scripted::kNormal, Scripted::kAll});
            h.a_to_head();
        },
        +[](uint32_t tier) {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.listed_runs;
            if (tier != 1) return;
            for (int guard = 0; guard < 64 && gg.chunks[h.b].generation.load() == h.b_gen; ++guard)
                if (!recycle_head(gg, 1)) break;
            h.y_recycled = gg.chunks[h.b].generation.load() != h.b_gen;  // B left tier 1 before its copy
        },
        +[](uint32_t tier) {
            if (tier != 1) return;
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.cut_runs;
            const uint64_t r0 = removed_of(1);
            h.r_a = recycle_tier0_head(gg);  // A: demoted (it has Detail records)
            h.r_b = recycle_tier0_head(gg);  // B: every record qualifies, moved whole
            h.rem1_same = removed_of(1) == r0;
            std::lock_guard<PoolMutex> lk(gg.mu);
            h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
            h.b_moved = gg.chunks[h.b].generation.load() == h.b_gen && gg.chunks[h.b].tier == 1 &&
                        gg.chunks[h.b].state.load() == ChunkState::Closed;
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_EQ(sc.cut_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_EQ(sc.r_a, ReclaimResult::Freed);
    ASSERT_TRUE(sc.a_recycled);
    ASSERT_EQ(sc.r_b, ReclaimResult::Moved);
    ASSERT_TRUE(sc.b_moved);
    ASSERT_TRUE(sc.rem1_same);
    ASSERT_TRUE(sc.y_recycled);
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a chunk recycled out of order before tier 1's cut does not let tier 0 claim it between kept copies
TEST(Tiers, AChunkRecycledOutOfOrderBeforeTier1sCutDoesNotLetTier0ClaimItBetweenKeptCopies) {
    // A (all levels), B (Detail records only) and C are listed and copied from tier 0. Before tier
    // 1's cut, a reader has A (the head) pinned while B is discarded (nothing in it qualifies for
    // tier 1, so recycling skips the pinned head), and tier 1 removes a chunk: B's copy is stale and
    // dropped. A's copy, older than B, must not stay tier-0 data next to C's: tier 0 would claim
    // B's discarded Detail records. (It is aged into tier 1, like the predecessors of any chunk
    // recycled out of order.)
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 80000000, 2, Scripted::kAll,
        +[] {
            Scripted& h = *g_sc;
            ++h.writing_runs;
            h.fill({Scripted::kAll, Scripted::kDetail, Scripted::kAll});
            h.a_to_head();
        },
        nullptr,
        +[](uint32_t tier) {
            if (tier != 1) return;
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.cut_runs;
            ChunkInfo info;
            if (pin_chunk(gg, h.a, h.a_gen, &info)) {
                recycle_head(gg, 0);  // skips the pinned head: B is discarded
                unpin_chunk(gg, h.a);
            }
            const uint64_t r0 = removed_of(1);
            recycle_head(gg, 1);
            h.rem1_changed = removed_of(1) != r0;
            h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
            h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_EQ(sc.cut_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_FALSE(sc.a_recycled);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_TRUE(sc.rem1_changed);
    EXPECT_GT(sc.tier_records(s, 0), 0);  // C (and the writing chunk) copied as tier-0 data
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a copy aged into tier 1 whose chunk is still in tier 0 at tier 1's cut is kept as tier-1 data
TEST(Tiers, ACopyAgedIntoTier1WhoseChunkIsStillInTier0AtTier1sCutIsKeptAsTier1Data) {
    // A (all levels) is tier 0's head, pinned by a reader while B (Detail records only) is discarded
    // out of order after tier 0's listing: B's copy fails, so the copies of A are aged into tier 1 by
    // the snapshot. A itself is still in tier 0 at tier 1's cut, so the aged copy is newer than
    // everything listed in tier 1 and is kept: A's records at tier 1's levels are in the snapshot.
    ensure_init();
    service_pause(true);
    service_run_once();
    Scripted sc;
    const Snapshot s = run_scripted(
        sc, 81000000, 2, Scripted::kAll,
        +[] {
            Scripted& h = *g_sc;
            ++h.writing_runs;
            h.fill({Scripted::kAll, Scripted::kDetail, Scripted::kAll});
            h.a_to_head();
        },
        +[](uint32_t tier) {
            Scripted& h = *g_sc;
            Global& gg = *G();
            ++h.listed_runs;
            if (tier != 0) return;
            ChunkInfo info;
            if (pin_chunk(gg, h.a, h.a_gen, &info)) {
                recycle_head(gg, 0);  // skips the pinned head: B is discarded, its copy fails
                unpin_chunk(gg, h.a);
            }
            h.a_recycled = gg.chunks[h.a].generation.load() != h.a_gen;
            h.b_recycled = gg.chunks[h.b].generation.load() != h.b_gen;
        });
    ASSERT_EQ(sc.writing_runs, 1);
    ASSERT_TRUE(sc.a_head);
    ASSERT_FALSE(sc.a_recycled);
    ASSERT_TRUE(sc.b_recycled);
    ASSERT_GT(sc.b_first, sc.a_first);
    std::set<int64_t> in_tier1;
    for (const SnapChunk& c : s.chunks) {
        if (c.tier != 1) continue;
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            ASSERT_TRUE(rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v));
            off += v.size;
            if (v.src == sc.w.track) in_tier1.insert(arg_i(v) - sc.base);
        }
    }
    size_t a_qualifying = 0, a_missing = 0;
    for (size_t i = sc.a_first; i < sc.b_first; ++i) {
        if (i % 4 == 0 || sc.w.dropped[i]) continue;
        ++a_qualifying;
        a_missing += !in_tier1.count(static_cast<int64_t>(i));
    }
    ASSERT_GT(a_qualifying, 0);
    EXPECT_EQ(a_missing, 0);
    std::string desc;
    const size_t bad = coverage_overclaims(s, sc.w, sc.base, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// a tier-0 chunk dropped while tier 1's mutex is held is reported to the loss hook and not claimed
TEST(Tiers, ATier0ChunkDroppedWhileTier1sMutexIsHeldIsReportedToTheLossHookAndNotClaimed) {
    // Item 10 (a): application threads never wait for a tier mutex. While tiers[1].mu is held (here
    // by a helper thread: a service thread descheduled mid-demotion, or a snapshot at its cut), a
    // writer's chunk switch cannot demote and falls back to reclaim_drop, which drops the oldest
    // chunk of the highest non-empty tier FIFO: tier 2's and tier 1's first (D(1) is not in the FIFO
    // and keeps its records), then tier 0's head. That leaves a hole between D(1)'s records of the
    // thread and its newer tier-0 records. It is accounted (chunks_dropped, t_lost: coverage does not
    // claim it) and must be reported by identity to g_loss_test_hook (kind 2): the test "snapshots
    // under concurrent demotion have no silent holes" relies on it (it failed under parallel load
    // with one tier-0 chunk's 64 Normal records missing, chunks_missed 0).
    ensure_init();
    service_pause(true);
    service_run_once();
    struct Lost {
        std::mutex mu;
        std::set<std::pair<uint64_t, uint64_t>> seqs;  // (src, 40-bit seq)
        std::set<std::pair<uint64_t, uint64_t>> kind2;
    };
    static Lost lost;
    {
        std::lock_guard<std::mutex> lk(lost.mu);
        lost.seqs.clear();
        lost.kind2.clear();
    }
    g_loss_test_hook.store(+[](uint64_t s_, uint64_t q, int kind) {
        std::lock_guard<std::mutex> lk(lost.mu);
        lost.seqs.insert({s_, q & ((1ull << 40) - 1)});
        if (kind == 2) lost.kind2.insert({s_, q & ((1ull << 40) - 1)});
    });
    Global& g = *G();
    constexpr int64_t kBase = 78000000;
    constexpr size_t kN = 60000;
    Written w;
    w.when.resize(kN);
    w.dropped.resize(kN);
    size_t written = 0;
    uint64_t drops0 = 0, drops1 = 0, rem0_0 = 0, rem0_1 = 0;
    std::thread([&] {
        ThreadSlot* t = current_slot();
        w.track = t->ctx.track.load();
        auto emit = [&] {
            const size_t i = written++;
            const uint64_t d0 = t->n_dropped_no_chunk.load();
            const uint64_t ta = svkt::now_ticks();
            svkt_test::instant_args(g_locs[i % 4], "i", kBase + static_cast<int64_t>(i));
            w.when[i] = {ta, svkt::now_ticks()};
            w.dropped[i] = t->n_dropped_no_chunk.load() != d0;
        };
        // Tier 0 overflows into tier 1: D(1) holds this thread's records.
        while (written < 4000) emit();
        service_run_once();
        std::atomic<int> phase{0};
        std::thread holder([&] {
            std::lock_guard<std::mutex> lk(g.tiers[1].mu);
            phase = 1;
            while (phase.load() != 2) std::this_thread::yield();
        });
        while (phase.load() != 1) std::this_thread::yield();
        drops0 = slow_path_stats().chunks_dropped;
        rem0_0 = removed_of(0);
        // Only reclaim_drop takes tier 0's chunks now (the service is paused, demotion needs the mutex).
        while (written < kN && removed_of(0) == rem0_0) emit();
        for (int i = 0; i < 20 && written < kN; ++i) emit();
        rem0_1 = removed_of(0);
        drops1 = slow_path_stats().chunks_dropped;
        phase = 2;
        holder.join();
    }).join();
    w.when.resize(written);
    w.dropped.resize(written);
    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    g_loss_test_hook.store(nullptr);
    ASSERT_NE(rem0_1, rem0_0);  // a tier-0 chunk was dropped
    ASSERT_GT(drops1, drops0);
    // Normal records of the thread missing between retained ones: the dropped chunk's (the scenario)
    // and, by identity, reported to the loss hook.
    std::vector<int64_t> normal;
    int64_t seq_off = 0;
    for_each_record(s, [&](const rec::View& v) {
        if (v.src != w.track || v.level != 1) return;
        normal.push_back(arg_i(v) - kBase);
        seq_off = static_cast<int64_t>(v.seq) - (arg_i(v) - kBase);
    });
    std::sort(normal.begin(), normal.end());
    normal.erase(std::unique(normal.begin(), normal.end()), normal.end());
    size_t missing = 0, unaccounted = 0, as_kind2 = 0;
    {
        std::lock_guard<std::mutex> lk(lost.mu);
        for (size_t i = 1; i < normal.size(); ++i)
            for (int64_t q = normal[i - 1] + 4; q < normal[i]; q += 4) {
                if (w.dropped[static_cast<size_t>(q)]) continue;
                ++missing;
                const std::pair<uint64_t, uint64_t> key{w.track, static_cast<uint64_t>(q + seq_off)};
                if (!lost.seqs.count(key)) ++unaccounted;
                if (lost.kind2.count(key)) ++as_kind2;
            }
    }
    SVKT_NOTE("Normal records missing " << missing << ", not reported to the loss hook " << unaccounted
                                        << ", reported as kind 2 " << as_kind2 << ", chunks dropped "
                                        << (drops1 - drops0));
    ASSERT_GT(missing, 0);
    EXPECT_EQ(unaccounted, 0);
    EXPECT_EQ(as_kind2, missing);  // the dropped chunk's records, reported by reclaim_drop
    std::string desc;
    const size_t bad = coverage_overclaims(s, w, kBase, &desc);
    SCOPED_TRACE(desc);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}

// severity survives demotion: warnings and errors (Critical by default) reach the last tier intact
TEST(Tiers, SeveritySurvivesDemotionWarningsAndErrorsCriticalByDefaultReachTheLastTierIntact) {
    // The background service demotes (an application thread that recycles for itself prefers dropping the
    // last tier's oldest chunk, so with the service paused tier 2 may end up empty).
    ensure_init();
    service_pause(false);
    uint64_t my_track = 0;
    constexpr int kEvents = 30000;
    std::thread t([&] {
        svkt::set_thread_name("severity-writer");
        my_track = current_slot()->ctx.track.load();
        for (int i = 0; i < kEvents; ++i) {
            if (i % 10 == 0) SVKT_ERROR("tier_error").args("i", i);
            else if (i % 10 == 5) SVKT_WARN("tier_warn").args("i", i);
            else svkt_test::instant_args(g_locs[0], "i", i);  // Detail, Info
            if (i % 500 == 499) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    t.join();
    service_pause(true);
    service_run_once();

    Snapshot s;
    ASSERT_TRUE(take_snapshot(s));
    std::map<uint32_t, std::map<uint8_t, int>> sev_per_tier;  // tier -> severity -> count
    int wrong = 0;
    for (const auto& ch : s.chunks) {
        const uint8_t* p = ch.bytes.data();
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            ASSERT_TRUE(rec::decode(p + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            if (v.src != my_track) continue;
            const uint8_t sev = static_cast<uint8_t>((v.flags & proto::flags::SeverityMask) >> 4);
            const int64_t i = arg_i(v);
            const uint8_t want_sev = i % 10 == 0 ? 2 : i % 10 == 5 ? 1 : 0;
            const uint8_t want_level = want_sev ? 3 : 0;
            if (sev != want_sev || v.level != want_level) ++wrong;
            sev_per_tier[ch.tier][sev]++;
        }
    }
    EXPECT_EQ(wrong, 0);
    // tier 2 (Important+) holds only the Critical warnings / errors, with their severity
    EXPECT_GT(sev_per_tier[2][2], 0);
    EXPECT_GT(sev_per_tier[2][1], 0);
    EXPECT_EQ(sev_per_tier[2].count(0), 0);
    EXPECT_GT(sev_per_tier[0][0], 0);

    // The same through save(): the encoder keeps the severity bits.
    File f = save_and_load("severity_tiers.svkt");
    EXPECT_TRUE(f.errors.empty());
    int errors = 0, warnings = 0, bad = 0;
    for (const auto& in : f.instants) {
        if (in.track != my_track) continue;
        const std::string n = f.name_of(in);
        if (n == "tier_error") {
            ++errors;
            bad += in.severity != 2 || in.level != 3;
        } else if (n == "tier_warn") {
            ++warnings;
            bad += in.severity != 1 || in.level != 3;
        } else {
            bad += in.severity != 0;
        }
    }
    EXPECT_GT(errors, 0);
    EXPECT_GT(warnings, 0);
    EXPECT_EQ(bad, 0);
    service_pause(false);
}
