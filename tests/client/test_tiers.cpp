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
#include <map>
#include <set>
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
        c.tiers = {{16 * kChunk, svkt::Level::Detail}, {8 * kChunk, svkt::Level::Normal}, {8 * kChunk, svkt::Level::Important}};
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
        c.count[k] = g.tiers[k].count;
        c.budget[k] = g.tiers[k].budget;
    }
    c.free_count = g.free_count;
    c.nchunks = g.nchunks;
    c.ntiers = g.ntiers;
    return c;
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
    service_run_once();
    const TierCounts c = counts();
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
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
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
    // copy outrun by the next tier's cut. Not checked: snapshots during which an application
    // thread dropped a chunk without demotion (overload, counted in chunks_dropped), or during
    // which tier 1 turned over completely (the snapshot cannot keep up with the recycler then).
    ensure_init();
    service_pause(false);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> wtrack{0};
    static constinit svkt::SourceLoc warm{"warm", "f", "test_tiers.cpp", 10, 0, svkt::Level::Normal};
    std::thread w([&] {
        { svkt::Zone z(warm); }  // seq 1 (Normal); then Detail = even, Normal = odd seqs
        wtrack = current_track();
        while (!stop.load(std::memory_order_relaxed)) {
            // ~1 us per pair: the reserve keeps up, tier 1 (680 Normal records) lasts ~1.4 ms
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(16);
            for (int i = 0; i < 16; ++i) {
                { svkt::Zone z(g_locs[0]); }
                { svkt::Zone z(g_locs[1]); }
            }
            while (std::chrono::steady_clock::now() < until) {
            }
        }
    });
    while (!wtrack.load()) std::this_thread::yield();
    const uint64_t src = wtrack.load();
    uint64_t snaps = 0, checked = 0, holey = 0;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < t_end) {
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
        for (size_t i = 1; i < seqs.size(); ++i) {
            if (seqs[i] - seqs[i - 1] != 2) {
                ++holey;
                if (holey <= 3)
                    MESSAGE("snapshot " << snaps << ": Normal records missing after seq " << seqs[i - 1] << " (next "
                                        << seqs[i] << "), chunks_missed " << s.chunks_missed);
                break;
            }
        }
    }
    stop = true;
    w.join();
    MESSAGE("snapshots " << snaps << ", checked " << checked << ", with holes " << holey);
    CHECK(checked > 0);
    CHECK(holey == 0);
}
