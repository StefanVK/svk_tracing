// Flow point storage under memory-budget eviction: the flow id table (FlowChainMap, erase), the point store
// (FlowPointStore, slot reuse and block release) and many eviction rounds over a mix of flows, checked with
// TraceModel::check_flows() after every round.
#include "builder.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <cstdint>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace svkt::reader;
using svkt::test::Builder;
namespace P = svkt::proto;

// flow id table: inserts and erases agree with std::unordered_map
TEST(FlowEviction, FlowIdTableInsertsAndErasesAgreeWithStdUnorderedMap) {
    FlowChainMap m;
    std::unordered_map<uint64_t, uint32_t> ref;
    std::mt19937_64 rng(7);
    // Few distinct ids so that probe runs are long and erases shift entries back; sequential, salted and random ids.
    auto id_of = [&](uint64_t k) {
        return k % 3 == 0 ? k : k % 3 == 1 ? (k << 40) ^ 0x5bd1e995 : k * 0x9E3779B97F4A7C15ull;
    };
    for (int round = 0; round < 200000; ++round) {
        const uint64_t id = id_of(rng() % 20000);
        if (rng() % 3 != 0) {
            m[id].count += 1;
            ref[id] += 1;
        } else {
            EXPECT_EQ(m.erase(id), (ref.erase(id) == 1));
        }
        if (round % 20000 == 0) {
            ASSERT_EQ(m.size(), ref.size());
            for (uint64_t k = 0; k < 20000; ++k) {
                const uint64_t q = id_of(k);
                const FlowChainMap::Chain* c = m.find(q);
                auto it = ref.find(q);
                ASSERT_EQ((c != nullptr), (it != ref.end()));
                if (c) {
                    EXPECT_EQ(c->count, it->second);
                }
            }
        }
    }
    for (auto& [id, n] : ref) {
        const FlowChainMap::Chain* c = m.find(id);
        ASSERT_TRUE(c);
        EXPECT_EQ(c->count, n);
    }
    for (auto& [id, n] : ref) EXPECT_TRUE(m.erase(id));
    EXPECT_EQ(m.size(), 0);
}

// flow point store: handles stay, freed slots are reused, empty blocks are released
TEST(FlowEviction, FlowPointStoreHandlesStayFreedSlotsAreReusedEmptyBlocksAreReleased) {
    FlowPointStore s;
    constexpr uint32_t B = FlowPointStore::kBlockPoints;
    std::vector<uint32_t> h;
    for (uint32_t i = 0; i < 3 * B; ++i) {
        FlowPointData p;
        p.flow_id = i;
        h.push_back(s.add(p));
    }
    EXPECT_EQ(h[0], 0);
    EXPECT_EQ(h[B], B);  // sequential while nothing was freed: handle order is append order
    const size_t full = s.memory_bytes();
    // Free the whole first block: released.
    for (uint32_t i = 0; i < B; ++i) s.free(h[i]);
    EXPECT_EQ(s.get(h[0]), nullptr);
    EXPECT_LE(s.memory_bytes() + B * sizeof(FlowPointData), full + 64);  // (+ the free lists' bookkeeping)
    EXPECT_EQ(s.size(), 2 * B);
    // Free a few in the second block; new points take those slots before opening a block.
    s.free(h[B + 5]);
    s.free(h[B + 9]);
    EXPECT_EQ(s.get(h[B + 5]), nullptr);
    FlowPointData q;
    q.flow_id = 0xABC;
    const uint32_t a = s.add(q), b = s.add(q);
    EXPECT_TRUE(((a == h[B + 5] && b == h[B + 9]) || (a == h[B + 9] && b == h[B + 5])));
    ASSERT_TRUE(s.get(a));
    EXPECT_EQ(s.get(a)->flow_id, 0xABC);
    EXPECT_EQ(s.get(h[B + 6])->flow_id, B + 6);
    // Then the released block's number is used again.
    const uint32_t c = s.add(q);
    EXPECT_EQ((c >> FlowPointStore::kSlotBits), 0);
    size_t n = 0;
    s.for_each([&](uint32_t, const FlowPointData&) { ++n; });
    EXPECT_EQ(n, s.size());
}

namespace {

constexpr uint64_t kA = 100, kB = 200, kC = 300;  // tracks: A and B carry zone flows, C a long zone per round

Builder defs() {
    Builder b;
    b.hello(1, 1.0, "flow-evict-domain");
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    b.str(1, "zone");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(kA, P::TrackKind::Thread, "a", 1);
    b.track(kB, P::TrackKind::Thread, "b", 2);
    b.track(kC, P::TrackKind::Thread, "c", 3);
    return b;
}

// One round of data: n trees per track starting at t0, 1000 ns apart. A depth-0 zone (level by k: Detail, Normal,
// Important or Critical) with a depth-1 Detail zone inside; a flow from each A zone to the B zone of the same k;
// standalone steps inside zones, in gaps (no zone) and on instants; track C gets one zone spanning the round (sent at
// its end, so late on that track) with standalone steps inside it.
void round_data(Builder& b, uint64_t round, uint64_t t0, uint64_t n, uint64_t dt = 1000) {
    auto F = [&](uint64_t k) { return P::make_flow_id(1, round * 1000000 + k + 1); };
    const uint64_t S = P::make_flow_id(2, round + 1);  // a long-lived chain of steps, a few per round
    for (uint64_t tr : {kA, kB}) {
        b.begin_events(tr);
        for (uint64_t k = 0; k < n; ++k) {
            const uint64_t t = t0 + k * dt;
            const uint8_t level = uint8_t(k % 4);
            const uint8_t phase = tr == kA ? uint8_t(P::FlowPhase::Begin) : uint8_t(P::FlowPhase::End);
            b.zone(level, 0, 1, 0, t, t + 800, {{phase, F(k)}});
            b.zone(0, 1, 1, 0, t + 100, t + 300);
            if (k % 7 == 0) b.flow(uint8_t(P::FlowPhase::Step), S, t + 500);   // inside the depth-0 zone
            if (k % 11 == 0) b.flow(uint8_t(P::FlowPhase::Step), S, t + 900);  // in a gap: no zone
            if (k % 13 == 0) b.instant(1, 1, 0, t + 950, {{uint8_t(P::FlowPhase::Step), S}});
        }
        b.end_events();
    }
    b.begin_events(kC);
    for (uint64_t k = 0; k < n; k += 97) b.flow(uint8_t(P::FlowPhase::Step), S, t0 + k * dt + 10);
    b.zone(1, 0, 1, 0, t0, t0 + n * dt);
    b.end_events();
}

// Every retained zone with a flows block still has its point on the chain, bound to that zone.
void check_zone_points(const TraceModel& m) {
    for (uint64_t id : {kA, kB}) {
        const Track* t = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(t));
        if (t->lanes().empty()) continue;
        for (const auto& blk : t->lanes()[0].blocks())
            for (const Zone& zz : blk.z) {
                if (!zz.payload) continue;
                const Payload p = m.payload(t->stream, zz.payload);
                for (const auto& f : p.flows) {
                    bool found = false;
                    for (const ResolvedFlowPoint& r : m.flow_chain(f.second))
                        if (r.track == t->index && r.t_local == zz.begin) found = true;
                    EXPECT_TRUE(found) << "zone at " << zz.begin << " lost its flow point";
                }
            }
    }
}

}  // namespace

// flow eviction: many rounds keep chains, indices and the retention rule consistent
TEST(FlowEviction, ManyRoundsKeepChainsIndicesAndTheRetentionRuleConsistent) {
    TraceModel m;
    const SourceId src = m.add_manual_source("rounds");
    Builder b = defs();
    m.feed(src, 0, b.out.data(), b.out.size());
    constexpr uint64_t kN = 3000, kSpan = kN * 1000;
    uint64_t t0 = 1000000;
    uint64_t evicted_before = 0;
    for (uint64_t round = 0; round < 24; ++round, t0 += kSpan) {
        Builder r;
        round_data(r, round, t0, kN);
        m.feed(src, 0, r.out.data(), r.out.size());
        m.ingest_all();
        // Keep about two rounds: several steps per call, both horizons moving.
        if (round >= 2) m.evict_to(m.memory_usage() * 2 / 3, int64_t(kSpan / 2));
        SCOPED_TRACE(::testing::Message() << "round " << round);
        std::string why;
        ASSERT_TRUE(m.check_flows(&why)) << why;
        check_zone_points(m);
        EXPECT_GE(m.evicted_flow_points(), evicted_before);
        evicted_before = m.evicted_flow_points();
    }
    EXPECT_GT(m.evicted_flow_points(), 0);
    // Memory follows the data: the point store does not keep growing with the rounds.
    const size_t points = m.flow_point_count();
    EXPECT_LT(points, 24 * kN);
    // A lower threshold (everything below Critical in the reduced half) re-evicts the reduced range.
    m.set_memory_budget(0, P::kLevelCritical);
    m.evict_to(m.memory_usage() * 2 / 3, int64_t(kSpan / 2));
    std::string why;
    EXPECT_TRUE(m.check_flows(&why)) << why;
    check_zone_points(m);
    // And lowered again (Normal): zones of either level were evicted before the old low horizon. A small step first,
    // so that the range reduced by the old level is still there when the points are checked.
    for (uint64_t round = 24; round < 28; ++round, t0 += kSpan) {
        Builder r;
        round_data(r, round, t0, kN);
        m.feed(src, 0, r.out.data(), r.out.size());
        m.ingest_all();
        m.set_memory_budget(0, round == 24 ? P::kLevelNormal : P::kLevelImportant);
        m.evict_to(round == 24 ? m.memory_usage() - 1 : m.memory_usage() * 2 / 3, int64_t(kSpan / 2));
        SCOPED_TRACE(::testing::Message() << "round " << round);
        if (round == 24) {
            EXPECT_EQ(m.find_track(0, kA)->evicted_low_level(), P::kLevelNormal);
        }
        EXPECT_TRUE(m.check_flows(&why)) << why;
        check_zone_points(m);
    }
    m.end_manual_source(src);
}

// flow eviction: ingest() holds the budget in slices, chains stay consistent
TEST(FlowEviction, IngestHoldsTheBudgetInSlicesChainsStayConsistent) {
    ModelOptions o;
    o.budget_without_live = true;  // (the budget is enforced while live; a manual source stands in here)
    TraceModel m(o);
    const SourceId src = m.add_manual_source("sliced");
    Builder b = defs();
    m.feed(src, 0, b.out.data(), b.out.size());
    constexpr uint64_t kN = 3000, kDt = 1000000, kSpan = kN * kDt;  // 3 s per round (the last second is kept)
    uint64_t t0 = 1000000;
    size_t budget = 0;
    for (uint64_t round = 0; round < 12; ++round, t0 += kSpan) {
        Builder r;
        round_data(r, round, t0, kN, kDt);
        const size_t before = m.memory_usage();
        m.feed(src, 0, r.out.data(), r.out.size());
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
        std::string why;
        ASSERT_TRUE(m.check_flows(&why)) << why;
        check_zone_points(m);
    }
    EXPECT_GT(m.budget_stats().calls, 0);
    EXPECT_GT(m.evicted_flow_points(), 0);
    m.end_manual_source(src);
}
