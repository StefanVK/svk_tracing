// Round 4 regressions: flow point dedupe of late points within one ingest, the model's data generation (lazy flow
// binding), per-track memory of many short-lived tracks.
#include "builder.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <string>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

Builder r4_preamble() {
    Builder b;
    b.hello(1, 1.0, "r4-domain");
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    b.str(1, "stage");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    return b;
}

SourceId r4_ingest(TraceModel& m, const Builder& b, SourceId s = kNone) {
    if (s == kNone) s = m.add_manual_source("r4");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest_all();
    return s;
}

const Track& r4_track(const TraceModel& m, uint64_t id) {
    const Track* t = m.find_track(0, id);
    SVKT_THROW_ON_FAILURE(EXPECT_NE(t, nullptr));
    return *t;
}

}  // namespace

// r4: distinct late flow steps closer than the tolerance in one ingest are all kept
TEST(ModelR4, R4DistinctLateFlowStepsCloserThanTheToleranceInOneIngestAreAllKept) {
    const uint64_t F = P::make_flow_id(1, 7), G = P::make_flow_id(1, 8);
    Builder b = r4_preamble();
    b.begin_events(100);
    b.flow(2, G, 5000);  // newest flow point on the track
    b.end_events();
    // A later message with earlier points (a fiber's records reaching the consumer through several OS threads'
    // chunks, or history after a reconnect): distinct steps of one flow, 100 ns apart.
    b.begin_events(100);
    for (uint64_t i = 0; i < 5; ++i) b.flow(2, F, 1000 + i * 100);
    b.end_events();
    TraceModel m;
    const SourceId src = r4_ingest(m, b);
    EXPECT_EQ(m.flow_chain_size(F), 5);
    EXPECT_EQ(m.flow_chain(F).size(), 5);

    // Re-sent copies of stored points are still dropped: exact, and a late copy within the tolerance. (Re-sent data
    // follows a HistoryBegin, which starts a new ingest epoch; see test_model_r5.cpp.)
    Builder r;
    r.history_begin(0);
    r.begin_events(100);
    r.flow(2, F, 1100);
    r.flow(2, F, 1300 + 40);
    r.end_events();
    r.history_end();
    r4_ingest(m, r, src);
    EXPECT_EQ(m.flow_chain_size(F), 5);
    // An exact copy of a point staged in the same ingest is dropped too (3000: late, but not near a stored step).
    Builder e;
    e.begin_events(100);
    e.flow(2, F, 3000);
    e.flow(2, F, 3000);
    e.end_events();
    r4_ingest(m, e, src);
    EXPECT_EQ(m.flow_chain_size(F), 6);
}

// r4: late instants carrying flow steps keep their flow points
TEST(ModelR4, R4LateInstantsCarryingFlowStepsKeepTheirFlowPoints) {
    const uint64_t F = P::make_flow_id(1, 7), G = P::make_flow_id(1, 8);
    Builder b = r4_preamble();
    b.begin_events(100);
    b.flow(2, G, 5000);
    b.end_events();
    b.begin_events(100);
    for (int64_t i = 0; i < 5; ++i) b.instant(1, 1, 0, 1000 + uint64_t(i) * 100, {{2, F}}, {TestArg::I(1, i)});
    b.end_events();
    TraceModel m;
    r4_ingest(m, b);
    EXPECT_EQ(r4_track(m, 100).instants().size(), 5);
    EXPECT_EQ(m.flow_chain_size(F), 5);
}

// r4: data_generation changes when data that can rebind flows is merged, not when idle
TEST(ModelR4, R4DataGenerationChangesWhenDataThatCanRebindFlowsIsMergedNotWhenIdle) {
    const uint64_t F = P::make_flow_id(1, 9);
    Builder b = r4_preamble();
    b.begin_events(100);
    b.flow(2, F, 2000, 0);  // binds to the depth-0 zone around it, which arrives later
    b.zone(1, 0, 1, 0, 3000, 4000);
    b.end_events();
    TraceModel m;
    const SourceId src = r4_ingest(m, b);
    ASSERT_EQ(m.flow_chain(F).size(), 1);
    EXPECT_FALSE(m.flow_chain(F)[0].bound);
    const uint64_t g0 = m.data_generation();
    m.ingest();
    m.ingest();
    EXPECT_EQ(m.data_generation(), g0);  // nothing new: cached results stay valid

    Builder c;
    c.begin_events(100);
    c.zone(1, 0, 1, 0, 1000, 2500);  // late zone (merged out of order)
    c.end_events();
    const uint32_t size_before = m.flow_chain_size(F);
    r4_ingest(m, c, src);
    EXPECT_EQ(m.flow_chain_size(F), size_before);  // the chain did not grow ...
    EXPECT_TRUE(m.flow_chain(F)[0].bound);         // ... but its binding changed
    EXPECT_NE(m.data_generation(), g0);
    const uint64_t g1 = m.data_generation();
    m.ingest();
    EXPECT_EQ(m.data_generation(), g1);
    m.flush_pending();
    EXPECT_NE(m.data_generation(), g1);
    const uint64_t g2 = m.data_generation();
    m.clear();
    EXPECT_NE(m.data_generation(), g2);
}

// r4: many short-lived tracks cost little model memory, and eviction releases their storage
TEST(ModelR4, R4ManyShortLivedTracksCostLittleModelMemoryAndEvictionReleasesTheirStorage) {
    // A coroutine IO layer / thread-per-request server: every fiber or thread is its own track with a few zones.
    constexpr uint64_t kTracks = 20000, kZones = 5;
    Builder b = r4_preamble();
    for (uint64_t f = 0; f < kTracks; ++f) {
        const uint64_t id = 1000 + f;
        const uint64_t t0 = 10000 + f * 1000;
        b.track(id, P::TrackKind::Fiber, "task", 0, 100);
        b.begin_events(id);
        for (uint64_t z = 0; z < kZones; ++z) b.zone(1, 0, 1, 0, t0 + z * 100, t0 + z * 100 + 50);
        b.instant(1, 1, 0, t0 + 60);
        b.end_events();
        b.track_end(id, t0 + (kZones - 1) * 100 + 50);  // with its last zone (an end after all data waits)
    }
    TraceModel m;
    const SourceId src = r4_ingest(m, b);
    ASSERT_EQ(m.tracks().size(), kTracks + 1);
    ASSERT_EQ(m.total_zones(), kTracks * kZones);
    const size_t mem = m.memory_usage();
    const double per_track = double(mem) / double(kTracks);
    SVKT_NOTE("model memory per short-lived track: " << per_track << " bytes (" << kZones << " zones, 1 instant)");
    // 5 zones and an instant are ~200 bytes of data; the first-block reservations used to add ~2.3 KiB per track.
    // (~1500 since the per-track tables - track pointers, cached sizes - are counted too.)
    EXPECT_LT(per_track, 1600.0);
    EXPECT_EQ(m.memory_usage(), m.memory_usage_walk());

    // Ended fibers are evicted completely and retired; what is left per track is the Track object until its slot
    // is reused.
    m.evict_to(0);
    EXPECT_EQ(m.total_zones(), 0);
    EXPECT_EQ(m.tracks_retired(), kTracks);
    EXPECT_EQ(m.retired_slots(), kTracks);
    const double floor_per_track = double(m.memory_usage()) / double(kTracks);
    SVKT_NOTE("model memory per track after evicting everything: " << floor_per_track << " bytes");
    EXPECT_LT(floor_per_track, 900.0);
    EXPECT_LT(floor_per_track, per_track * 0.75);
    EXPECT_EQ(m.memory_usage(), m.memory_usage_walk());

    // The next fibers reuse the retired slots: the track count stays bounded by the tracks that hold data (a
    // coroutine-heavy application creates thousands of fibers per second).
    Builder b2;
    for (uint64_t f = 0; f < kTracks; ++f) {
        const uint64_t id = 100000 + f;
        const uint64_t t0 = 10000 + kTracks * 1000 + f * 1000;
        b2.track(id, P::TrackKind::Fiber, "task2", 0, 100);
        b2.begin_events(id);
        for (uint64_t z = 0; z < kZones; ++z) b2.zone(1, 0, 1, 0, t0 + z * 100, t0 + z * 100 + 50);
        b2.end_events();
        b2.track_end(id, t0 + (kZones - 1) * 100 + 50);
    }
    r4_ingest(m, b2, src);
    EXPECT_EQ(m.tracks().size(), kTracks + 1);
    EXPECT_EQ(m.retired_slots(), 0);
    EXPECT_EQ(m.total_zones(), kTracks * kZones);
    ASSERT_NE(m.find_track(0, 100000), nullptr);
    EXPECT_EQ(m.find_track(0, 100000)->name, "task2");
    EXPECT_FALSE(m.find_track(0, 100000)->retired());
    EXPECT_EQ(m.find_track(0, 1000), nullptr);
    EXPECT_EQ(m.memory_usage(), m.memory_usage_walk());
}

// r4: under a budget, a steady stream of short-lived fibers keeps memory and the track count bounded
TEST(ModelR4, R4UnderABudgetASteadyStreamOfShortLivedFibersKeepsMemoryAndTheTrackCountBounded) {
    // A coroutine-heavy application under load: thousands of fibers per second, each a track of its own with a few
    // Normal zones, run by a thread (FiberSlice zones there, which low eviction steps keep) and ended. Their tracks
    // used to stay forever (~0.9 KB each after eviction): the budget was exceeded by empty tracks alone after a few
    // minutes, and every eviction step visited all of them.
    ModelOptions o;
    o.budget_without_live = true;  // (the budget is enforced while live; a manual source stands in here)
    TraceModel m(o);
    const SourceId src = m.add_manual_source("fibers");
    Builder pre = r4_preamble();
    m.feed(src, 0, pre.out.data(), pre.out.size());
    constexpr uint64_t kPerRound = 2000, kRounds = 30, kRoundNs = 1000000000, kDt = kRoundNs / kPerRound;
    uint64_t next_id = 1u << 20;
    size_t budget = 0;
    for (uint64_t round = 0; round < kRounds; ++round) {
        Builder b;
        for (uint64_t f = 0; f < kPerRound; ++f) {
            const uint64_t id = next_id++;
            const uint64_t t0 = 10000 + round * kRoundNs + f * kDt;
            b.track(id, P::TrackKind::Fiber, "request", 0, 100);
            b.begin_events(id);
            for (uint64_t z = 0; z < 3; ++z) b.zone(P::kLevelNormal, 0, 1, 0, t0 + z * 100, t0 + z * 100 + 50);
            // Every third fiber logs an Important message: the stream's series names the fiber until the step
            // that empties the fiber evicts it too (after the fiber was visited: review finding, it was never
            // retired then).
            if (f % 3 == 0) b.message(t0 + 10, "request failed", 0, P::kLevelImportant);
            b.end_events();
            b.begin_events(100);
            b.fiber_slice(id, 0, t0, t0 + 300);
            b.end_events();
            b.track_end(id, t0 + 300);
        }
        const size_t before = m.memory_usage();
        m.feed(src, 0, b.out.data(), b.out.size());
        m.ingest_all();
        if (round == 2) {
            budget = (m.memory_usage() - before) * 5 / 2;  // about two and a half rounds
            m.set_memory_budget(budget);
        }
        if (round < 2) continue;
        SCOPED_TRACE(::testing::Message() << "round " << round);
        // ingest() checks the budget at most every 200 ms unless a pass is in progress: keep calling it.
        const uint64_t deadline = monotonic_ns() + 5'000'000'000ull;
        while (m.memory_usage() > budget && monotonic_ns() < deadline) m.ingest(IngestBudget{8.0, ~0ull});
        EXPECT_LE(m.memory_usage(), budget);
    }
    SVKT_NOTE("tracks " << m.tracks().size() << ", retired " << m.tracks_retired() << ", free slots "
                        << m.retired_slots() << ", budget " << (budget >> 10) << " KiB");
    // What is held spans a few rounds: the slots of the others were reused.
    EXPECT_LT(m.tracks().size(), kPerRound * 8);
    EXPECT_GT(m.tracks_retired(), kPerRound * (kRounds - 8));
    EXPECT_EQ(m.memory_usage(), m.memory_usage_walk());
    std::string why;
    EXPECT_TRUE(m.check_flows(&why)) << why;
    m.end_manual_source(src);
}
