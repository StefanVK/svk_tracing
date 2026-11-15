// Tiers and demotion (DESIGN 1.5) with a tiny pool: tier contents/levels, budgets, per-thread
// time-disjointness, TierCoverage, app-thread recycling with the service paused, and a
// concurrent multi-thread run with saves.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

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
    REQUIRE(done);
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

TEST_CASE("demotion with the service paused: app thread recycles, tiers hold qualifying levels") {
    ensure_init();
    service_pause(true);
    const svkt::Stats before = svkt::stats();
    uint64_t my_track = 0;
    constexpr int kEvents = 40000;
    std::thread t([&] {
        svkt::set_thread_name("tier-writer");
        my_track = current_slot()->ctx.track.load();
        for (int i = 0; i < kEvents; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
    });
    t.join();
    service_run_once();
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) {
        INFO("tier " << k);
        CHECK(c.count[k] <= c.budget[k]);
    }
    // accounting: every chunk is either free or attributed to exactly one tier
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    CHECK(used + c.free_count == c.nchunks);

    Snapshot s;
    REQUIRE(take_snapshot(s));
    const uint8_t min_level[3] = {0, 1, 2};
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> range;  // tier -> (min,max) end time
    std::map<uint32_t, std::map<uint8_t, int>> levels;
    std::map<uint32_t, std::vector<int64_t>> idx;
    bool bad_level = false;
    for (const auto& ch : s.chunks) {
        const uint8_t* p = ch.bytes.data();
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            REQUIRE(rec::decode(p + off, ch.bytes.size() - off, ch.owner_track, v));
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
    CHECK_FALSE(bad_level);
    REQUIRE(range.count(0));
    REQUIRE(range.count(1));
    REQUIRE(range.count(2));
    // per-thread time-disjointness: tier 2 (oldest) < tier 1 < tier 0 (newest)
    CHECK(range[2].second <= range[1].first);
    CHECK(range[1].second <= range[0].first);
    CHECK(levels[0][0] > 0);
    CHECK(levels[1][1] > 0);
    CHECK(levels[1].count(0) == 0);
    CHECK(levels[2][2] > 0);
    CHECK(levels[2][3] > 0);
    CHECK(levels[2].count(1) == 0);
    // tier 0 holds the most recent events, contiguous, ending with the last one written
    REQUIRE(!idx[0].empty());
    CHECK(idx[0].back() == kEvents - 1);
    for (size_t i = 1; i < idx[0].size(); ++i) CHECK(idx[0][i] == idx[0][i - 1] + 1);
    // every tier holds increasing indices (FIFO demotion, single writer)
    for (auto& kv : idx)
        for (size_t i = 1; i < kv.second.size(); ++i) CHECK(kv.second[i] > kv.second[i - 1]);
    // coverage
    bool cov1 = false, cov2 = false;
    for (const auto& ci : s.coverage) {
        if (ci.src != my_track) continue;
        CHECK(ci.t_first <= ci.t_last);
        if (ci.tier == 1) {
            cov1 = true;
            CHECK(ci.min_level == 1);
            CHECK(ci.discarded > 0);
            CHECK(ci.t_last <= range[0].first);
        }
        if (ci.tier == 2) {
            cov2 = true;
            CHECK(ci.min_level == 2);
            CHECK(ci.discarded > 0);
        }
    }
    CHECK(cov1);
    CHECK(cov2);
    const svkt::Stats after = svkt::stats();
    CHECK(after.events_demoted > before.events_demoted);
    CHECK(after.events_discarded > before.events_discarded);
    CHECK(after.events_dropped_no_chunk == before.events_dropped_no_chunk);  // self-recycling never failed

    // The same data through save(): TierCoverage messages and valid file
    File f = save_and_load("tiers.svkt");
    CHECK(f.errors.empty());
    int fc = 0;
    for (const auto& cv : f.coverage)
        if (cv.src == my_track) ++fc;
    CHECK(fc >= 3);
    service_pause(false);
}

TEST_CASE("concurrent writers + background demotion + saves keep budgets and valid output") {
    ensure_init();
    service_pause(false);
    std::atomic<bool> stop{false};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&, t] {
            int64_t i = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                SVKT_ZONE_L("cw_outer", svkt::Level::Important);
                for (int k = 0; k < 8; ++k) {
                    SVKT_ZONE_NAMED_L(z, "cw_inner", svkt::Level::Detail);
                    z.arg("t", t).arg("i", i++);
                }
                SVKT_INSTANT_L("cw_normal", svkt::Level::Normal);
            }
        });
    }
    int saves = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < deadline) {
        File f = save_and_load("cw.svkt");
        ++saves;
        CHECK(f.errors.empty());
        CHECK(f.undefined_refs == 0);
        // cw_outer (Important) zones survive into tier 2; check nesting per track
        std::map<std::pair<uint64_t, uint16_t>, std::vector<std::pair<uint64_t, uint64_t>>> lanes;
        for (const auto& z : f.zones) lanes[{z.track, z.depth}].push_back({z.t0, z.t1});
        bool overlap = false;
        for (auto& kv : lanes) {
            std::sort(kv.second.begin(), kv.second.end());
            for (size_t i = 1; i < kv.second.size(); ++i)
                if (kv.second[i].first < kv.second[i - 1].second) overlap = true;
        }
        CHECK_FALSE(overlap);
    }
    stop.store(true);
    for (auto& t : ts) t.join();
    // The service thread holds a chunk it is recycling (in no tier, not free) during a pass: let
    // its current pass finish before checking the accounting.
    quiesce_service();
    service_run_once();
    const TierCounts c = counts();
    service_pause(false);
    for (uint32_t k = 0; k < c.ntiers; ++k) CHECK(c.count[k] <= c.budget[k]);
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    CHECK(used + c.free_count == c.nchunks);
    const svkt::Stats st = svkt::stats();
    MESSAGE("saves " << saves << " written " << st.events_written << " demoted " << st.events_demoted << " discarded "
                     << st.events_discarded << " dropped_no_chunk " << st.events_dropped_no_chunk);
    CHECK(saves >= 2);
}

TEST_CASE("all-qualifying chunks move whole to the next tier (no copy) and stay in order") {
    ensure_init();
    service_pause(true);
    service_run_once();
    const svkt::Stats before = svkt::stats();
    uint64_t my_track = 0;
    constexpr int kEvents = 6000;
    std::thread t([&] {
        my_track = current_slot()->ctx.track.load();
        for (int i = 0; i < kEvents; ++i) svkt::detail::instant_args(g_locs[1], "i", i);  // Normal only
    });
    t.join();
    service_run_once();
    Snapshot s;
    REQUIRE(take_snapshot(s));
    int moved_chunks = 0;
    std::map<uint32_t, std::vector<int64_t>> idx;
    for (const auto& ch : s.chunks) {
        rec::View v;
        bool mine = false;
        for (size_t off = 0; off < ch.bytes.size();) {
            REQUIRE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            if (v.src != my_track) continue;
            mine = true;
            idx[ch.tier].push_back(arg_i(v));
            CHECK((v.raw_flags & rec::kHasSrc) == (ch.owner_track ? 0 : rec::kHasSrc));
        }
        if (mine && ch.tier == 1 && ch.owner_track == my_track) ++moved_chunks;
    }
    CHECK(moved_chunks > 0);  // tier-1 chunks that are former tier-0 chunks (owner kept)
    REQUIRE(!idx[0].empty());
    REQUIRE(!idx[1].empty());
    CHECK(idx[1].back() < idx[0].front());
    for (auto& kv : idx)
        for (size_t i = 1; i < kv.second.size(); ++i) CHECK(kv.second[i] == kv.second[i - 1] + 1);
    const svkt::Stats after = svkt::stats();
    CHECK(after.events_demoted > before.events_demoted);
    // Normal-only chunks leaving tier 1 have no record qualifying for tier 2 (Important): they are
    // discarded in O(1); the coverage bookkeeping must still report them.
    bool cov2 = false;
    for (const auto& ci : s.coverage)
        if (ci.src == my_track && ci.tier == 2) {
            cov2 = true;
            CHECK(ci.discarded > 0);
            CHECK(ci.t_first <= ci.t_last);
        }
    CHECK(cov2);
    CHECK(after.events_discarded > before.events_discarded);
    service_pause(false);
}

TEST_CASE("application threads never block on tier mutexes (overload fallback drops oldest data)") {
    ensure_init();
    service_pause(true);
    Global& g = *G();
    const uint64_t dropped_before = g.chunks_dropped.load();
    // Simulate a long-running demotion: hold every tier mutex while a writer overflows the pool.
    for (uint32_t k = 1; k < g.ntiers; ++k) g.tiers[k].mu.lock();
    std::atomic<bool> finished{false};
    std::thread t([&] {
        for (int i = 0; i < 20000; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
        finished.store(true);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool done_while_locked = finished.load();
    for (uint32_t k = g.ntiers; k-- > 1;) g.tiers[k].mu.unlock();
    t.join();
    CHECK(done_while_locked);
    CHECK(g.chunks_dropped.load() > dropped_before);
    service_run_once();
    const TierCounts c = counts();
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    CHECK(used + c.free_count == c.nchunks);
    File f = save_and_load("fallback.svkt");
    CHECK(f.errors.empty());
    service_pause(false);
}

TEST_CASE("sparse chunks of short-lived threads are compacted into the next tier, not moved whole") {
    ensure_init();
    service_pause(true);
    service_run_once();
    constexpr int kThreads = 200;
    constexpr int64_t kBase = 7000000;
    for (int i = 0; i < kThreads; ++i) {
        // one Normal record per thread: its chunk is closed (nearly empty) when the thread exits
        std::thread([i] { svkt::detail::instant_args(g_locs[1], "i", kBase + i); }).join();
    }
    service_run_once();
    Snapshot s;
    REQUIRE(take_snapshot(s));
    std::set<int64_t> found;
    for (const auto& ch : s.chunks) {
        rec::View v;
        for (size_t off = 0; off < ch.bytes.size();) {
            REQUIRE(rec::decode(ch.bytes.data() + off, ch.bytes.size() - off, ch.owner_track, v));
            off += v.size;
            const int64_t a = arg_i(v);
            if (a >= kBase && a < kBase + kThreads) found.insert(a);
        }
    }
    // tier 0 keeps 16 chunks (16 records); tier 1 (8 chunks of 4 KiB) has room for all the others
    // once they are compacted. Moving the sparse chunks whole kept only ~8 of them.
    CHECK(found.size() >= static_cast<size_t>(kThreads - 8));
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) CHECK(c.count[k] <= c.budget[k]);
    service_pause(false);
}

TEST_CASE("an empty chunk pinned by a reader is never freed or reused by its exiting owner") {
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
    REQUIRE(ref.idx != kNone);
    step = 2;
    a.join();  // closes the empty, pinned chunk
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.chunks[ref.idx].generation.load() == ref.gen);
        CHECK(g.chunks[ref.idx].state != ChunkState::Free);
    }
    // Other threads attach and record (each takes a free chunk; LIFO would hand out the pinned one).
    for (int i = 0; i < 4; ++i) {
        std::thread([] {
            for (int k = 0; k < 10; ++k) svkt::detail::instant_args(g_locs[3], "i", k);
        }).join();
    }
    // The rest of copy_chunk(): the pinned chunk still holds nothing.
    const uint32_t n = g.chunks[ref.idx].committed.load(std::memory_order_acquire);
    CHECK(n == 0);
    CHECK(g.chunks[ref.idx].generation.load() == ref.gen);
    unpin_chunk(g, ref.idx);
    // The empty chunk is recycled normally afterwards (budgets hold).
    service_run_once();
    const TierCounts c = counts();
    for (uint32_t k = 0; k < c.ntiers; ++k) CHECK(c.count[k] <= c.budget[k]);
}

TEST_CASE("snapshots under concurrent demotion have no silent holes inside the retained history") {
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
    // snapshot cannot keep up with the recycler then).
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
            svkt::Zone z(warm);
        }  // seq 1 (Normal); then Detail = even, Normal = odd seqs
        wtrack = current_track();
        while (!stop.load(std::memory_order_relaxed)) {
            // ~1 us per pair: the reserve keeps up, tier 1 (680 Normal records) lasts ~1.4 ms
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(period_us.load());
            for (int i = 0; i < 16; ++i) {
                {
                    svkt::Zone z(g_locs[0]);
                }
                {
                    svkt::Zone z(g_locs[1]);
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
        REQUIRE(take_snapshot(s));
        const uint64_t dropped1 = slow_path_stats().chunks_dropped;
        const bool turned_over = g.tiers[1].removed.load() - removed0 >= g.tiers[1].budget;
        ++snaps;
        std::vector<uint64_t> seqs;
        for_each_record(s, [&](const rec::View& v) {
            if (v.src == src && v.level >= 1) seqs.push_back(v.seq);
        });
        if (dropped0 != dropped1 || turned_over || seqs.size() < 2) continue;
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
                    MESSAGE("snapshot " << snaps << ": Normal record " << q << " missing (between " << seqs[i - 1]
                                        << " and " << seqs[i] << "), not accounted; chunks_missed " << s.chunks_missed);
                break;
            }
        }
    }
    stop = true;
    w.join();
    g_loss_test_hook.store(nullptr);
    MESSAGE("snapshots " << snaps << ", checked " << checked << ", with unaccounted holes " << holey
                         << ", missing but accounted Normal records " << missing_accounted << ", writer period "
                         << period_us.load() << " us per 32 zones");
    CHECK(checked > 0);
    CHECK(holey == 0);
}

TEST_CASE("a pinned FIFO head is demoted at once (no wait under the tier mutex) and reused only after unpin") {
    ensure_init();
    service_pause(true);
    service_run_once();
    Global& g = *G();
    // Mixed Detail/Normal chunks in tier 0: recycling one copies its Normal records to tier 1.
    std::thread([] {
        for (int i = 0; i < 3000; ++i) svkt::detail::instant_args(g_locs[i % 2], "i", i);
    }).join();
    uint32_t head;
    uint32_t gen;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        head = g.tiers[0].head;
        REQUIRE(head != kNone);
        gen = g.chunks[head].generation.load();
        REQUIRE((g.chunks[head].levels & 1u) != 0);  // not all-qualifying: no whole move
    }
    ChunkInfo info;
    REQUIRE(pin_chunk(g, head, gen, &info));  // a reader is copying the head
    const uint32_t committed = g.chunks[head].committed.load();
    std::vector<uint8_t> before(chunk_data(g, head), chunk_data(g, head) + committed);
    const uint64_t demoted0 = g.events_demoted.load();
    uint32_t freed = kNone;
    const auto t0 = std::chrono::steady_clock::now();
    const ReclaimResult r = reclaim_step(g, 0, Wait::Block, &freed);
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("reclaim_step with a pinned head took " << us << " us");
    CHECK(r == ReclaimResult::Deferred);
    CHECK(freed == kNone);
    CHECK(g.events_demoted.load() > demoted0);  // its Normal records went to tier 1
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.tiers[0].head != head);
        CHECK(g.chunks[head].state == ChunkState::Recycling);
        CHECK(g.chunks[head].generation.load() != gen);  // no new pin
        CHECK(g.limbo_head == head);
    }
    // The reader's copy is unaffected: same bytes, same committed count.
    CHECK(g.chunks[head].committed.load(std::memory_order_acquire) == committed);
    CHECK(std::memcmp(before.data(), chunk_data(g, head), committed) == 0);
    // The tier-1 mutex is not held by anyone (application threads only try it).
    CHECK(g.tiers[1].mu.try_lock());
    g.tiers[1].mu.unlock();
    // Still pinned: maintenance keeps it in limbo; once unpinned it is freed.
    service_run_once();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.limbo_head == head);
    }
    unpin_chunk(g, head);
    service_run_once();
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        CHECK(g.limbo_head == kNone);
        CHECK(g.chunks[head].state == ChunkState::Free);
    }
    const TierCounts c = counts();
    uint32_t used = 0;
    for (uint32_t k = 0; k < c.ntiers; ++k) used += c.count[k];
    CHECK(used + c.free_count == c.nchunks);
    File f = save_and_load("limbo.svkt");
    CHECK(f.errors.empty());
    service_pause(false);
}

TEST_CASE("TierCoverage never claims history that aged out of the last tier, and tier ranges do not overlap") {
    ensure_init();
    service_pause(false);
    uint64_t w0 = 0;
    std::thread([&] {
        w0 = current_track();
        for (int i = 0; i < 3000; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
        w0 = current_track();
    }).join();
    REQUIRE(w0 != 0);
    // Push everything of w0 out of every tier (this thread records; the pool is 128 KiB).
    auto w0_records = [&](const Snapshot& s) {
        size_t n = 0;
        for_each_record(s, [&](const rec::View& v) { n += v.src == w0; });
        return n;
    };
    Snapshot s;
    for (int round = 0; round < 200; ++round) {
        for (int i = 0; i < 5000; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
        REQUIRE(take_snapshot(s));
        if (w0_records(s) == 0) break;
    }
    REQUIRE(w0_records(s) == 0);
    for (const auto& ci : s.coverage) {
        CHECK(ci.t_first <= ci.t_last);
        if (ci.src == w0)
            FAIL_CHECK("coverage for a thread with no retained record: tier " << int(ci.tier) << " [" << ci.t_first
                                                                              << ", " << ci.t_last << "]");
    }
    // Per thread, older tiers cover older time: ranges of different tiers do not overlap.
    std::map<uint64_t, std::map<uint8_t, std::pair<uint64_t, uint64_t>>> per;
    for (const auto& ci : s.coverage) per[ci.src][ci.tier] = {ci.t_first, ci.t_last};
    for (const auto& kv : per)
        for (const auto& a : kv.second)
            for (const auto& b : kv.second)
                if (a.first < b.first) {
                    INFO("src " << kv.first << " tier " << int(a.first) << " vs " << int(b.first));
                    CHECK(a.second.first >= b.second.second);
                }
}

TEST_CASE("TierCoverage stays consistent with the copied data when demotion runs during the snapshot") {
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
        for (int i = 0; i < 20000; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
    }).join();
    REQUIRE(w != 0);
    service_run_once();  // every tier within budget; the writer's newest chunks are in tier 0
    static std::atomic<int> hook_runs{0};
    hook_runs = 0;
    g_snapshot_test_hook.store(+[] {
        // Another thread records enough to push tier 0 over budget; maintenance then demotes the
        // oldest tier-0 chunks (the writer's) into tier 1, discarding their Detail records.
        std::thread([] {
            for (int i = 0; i < 500; ++i) svkt::detail::instant_args(g_locs[i % 4], "i", i);
        }).join();
        service_run_once();
        hook_runs.fetch_add(1);
    });
    Snapshot s;
    const bool ok = take_snapshot(s);
    g_snapshot_test_hook.store(nullptr);
    REQUIRE(ok);
    REQUIRE(hook_runs.load() == 1);
    std::map<uint8_t, std::pair<uint64_t, uint64_t>> cov;  // tier -> range
    std::map<uint8_t, uint8_t> cov_min;
    std::string desc;
    for (const auto& ci : s.coverage) {
        if (ci.src != w) continue;
        CHECK(ci.t_first <= ci.t_last);
        cov[ci.tier] = {ci.t_first, ci.t_last};
        cov_min[ci.tier] = ci.min_level;
        desc += "tier " + std::to_string(ci.tier) + " [" + std::to_string(ci.t_first) + ", " +
                std::to_string(ci.t_last) + "]; ";
    }
    INFO("coverage: " << desc);
    REQUIRE(cov.count(0));
    REQUIRE(cov.count(1));
    for (const auto& a : cov)
        for (const auto& b : cov)
            if (a.first < b.first) {
                INFO("tier " << int(a.first) << " vs " << int(b.first));
                CHECK(a.second.first >= b.second.second);
            }
    size_t bad = 0, records = 0;
    for_each_record(s, [&](const rec::View& v) {
        if (v.src != w) return;
        ++records;
        const uint64_t t = rec::end_time(v);
        for (const auto& c : cov)
            if (t >= c.second.first && t <= c.second.second && v.level < cov_min[c.first]) ++bad;
    });
    CHECK(records > 0);
    CHECK(bad == 0);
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
            svkt::detail::instant_args(g_locs[i % 4], "i", base + i);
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

TEST_CASE(
    "discard ranges applied without the pool lock (app thread past its spin budget) never let coverage over-claim") {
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
        REQUIRE(take_snapshot(s));
        bad += coverage_overclaims(s, w, kBase, &desc);
        for (const auto& ci : s.coverage) with_cov += ci.src == w.track && ci.tier == 1;
    }
    g_try_fail_mask.store(0);
    MESSAGE(steps << " application-thread demotions out of tier 1, " << with_cov << " snapshots with tier-1 coverage");
    CHECK(steps > 0);
    CHECK(g.cov_unlocked_updates.load() > unl0);
    CHECK(with_cov > 0);
    INFO(desc);
    CHECK(bad == 0);
    service_pause(false);
}

TEST_CASE("a snapshot does not wait for an in-flight multi-source recycle, and its coverage never claims that chunk") {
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
        REQUIRE(head != kNone);
        REQUIRE(g.chunks[head].owner_track.load() == 0);  // demotion chunk: several sources
        gen = g.chunks[head].generation.load();
    }
    // End time of the newest record of w in the head (gone once it is recycled).
    uint64_t head_tmax = 0;
    {
        std::vector<uint8_t> buf(kChunk);
        ChunkInfo info;
        const uint32_t n = copy_chunk(g, ChunkRef{head, gen}, 0, buf.data(), &info);
        REQUIRE(n != kNone);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            REQUIRE(rec::decode(buf.data() + off, n - off, 0, v));
            off += v.size;
            if (v.src == w.track) head_tmax = std::max(head_tmax, rec::end_time(v));
        }
    }
    REQUIRE(head_tmax != 0);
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
    REQUIRE(ok);
    REQUIRE(r == ReclaimResult::Freed);
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        push_free_locked(g, freed);
    }
    MESSAGE("snapshot with a recycle in flight: " << ms << " ms");
    size_t claims = 0;
    for (const auto& ci : s.coverage)
        if (ci.src == w.track && ci.t_first <= head_tmax) {
            ++claims;
            MESSAGE("tier " << int(ci.tier) << " [" << ci.t_first << ", " << ci.t_last
                            << "] reaches into the recycled chunk (<= " << head_tmax << ")");
        }
    CHECK(claims == 0);
    std::string desc;
    CHECK(coverage_overclaims(s, w, kBase, &desc) == 0);
    INFO(desc);
    service_pause(false);
}
