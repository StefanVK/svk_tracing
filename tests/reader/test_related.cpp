// Related zones (related.hpp): preceding / following / connected over nesting and flow arrows.
#include "builder.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>
#include <svkt/reader/related.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace svkt::reader;
using svkt::test::Builder;
namespace P = svkt::proto;

namespace {

constexpr uint64_t kReal = 1700000000000000000ull;

Builder rel_preamble() {
    Builder b;
    b.hello(1, 1.0, "rel-domain");
    b.clock(1000, 1000, kReal + 1000);
    b.clock(1000000000000ull, 1000000000000ull, kReal + 1000000000000ull);
    b.str(1, "z");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.track(200, P::TrackKind::Thread, "worker", 2);
    b.track(900, P::TrackKind::Fiber, "coro", 0, 200);
    return b;
}

void ingest(TraceModel& m, const Builder& b) {
    SourceId s = m.add_manual_source("test");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.end_manual_source(s);
    m.ingest_all();
}

uint32_t T(const TraceModel& m, uint64_t id) {
    const Track* t = m.find_track(0, id);
    SVKT_THROW_ON_FAILURE(EXPECT_NE(t, nullptr));
    return t->index;
}

// Zones as "track:begin" strings, sorted (discovery order is breadth first, not part of the contract).
std::vector<std::string> names(const TraceModel& m, const std::vector<RelatedZone>& zs) {
    std::vector<std::string> v;
    for (const RelatedZone& z : zs)
        v.push_back(std::to_string(m.track(z.ref.track).id) + ":" + std::to_string(z.ref.begin));
    std::sort(v.begin(), v.end());
    return v;
}
std::vector<std::string> S(std::vector<std::string> v) {
    std::sort(v.begin(), v.end());
    return v;
}

const uint64_t F1 = P::make_flow_id(1, 1), F2 = P::make_flow_id(1, 2), F3 = P::make_flow_id(1, 3),
               F4 = P::make_flow_id(1, 4), F5 = P::make_flow_id(1, 5), F6 = P::make_flow_id(1, 6);

// main:   A [1000,2000] > B [1100,1200] (begin F1)          E [5000,6000] (end F2) > G [5100,5200]
// worker: C [3000,4000] > D [3100,3500] (end F1, begin F2), S [3600,3700]          H [7000,8000]
// main:   P [9000,9100] (begin F3);  F3 step at 9500 on worker outside any zone (unbound);  worker: Q [9600,9700]
//         (standalone end F3 at 9650)
// main:   W [9800,9950] (begin F4);  fiber: K [10000,10500] (end F4, the waker flow of a resumed coroutine)
// main:   X [20000,20100] (begin F5, end F6);  worker: Y [21000,21100] (end F5, begin F6): a cycle
Builder pipeline() {
    Builder b = rel_preamble();
    b.begin_events(100);
    b.zone(1, 1, 1, 0, 1100, 1200, {{1, F1}});
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.zone(1, 1, 1, 0, 5100, 5200);
    b.zone(1, 0, 1, 0, 5000, 6000, {{3, F2}});
    b.zone(1, 0, 1, 0, 9000, 9100, {{1, F3}});
    b.zone(1, 0, 1, 0, 9800, 9950, {{1, F4}});
    b.zone(1, 0, 1, 0, 20000, 20100, {{1, F5}, {3, F6}});
    b.end_events();
    b.begin_events(200);
    b.zone(1, 1, 1, 0, 3100, 3500, {{3, F1}, {1, F2}});
    b.zone(1, 1, 1, 0, 3600, 3700);
    b.zone(1, 0, 1, 0, 3000, 4000);
    b.zone(1, 0, 1, 0, 7000, 8000);
    b.flow(2, F3, 9500);
    b.zone(1, 0, 1, 0, 9600, 9700);
    b.flow(3, F3, 9650);
    b.zone(1, 0, 1, 0, 21000, 21100, {{3, F5}, {1, F6}});
    b.end_events();
    b.begin_events(900);
    b.zone(1, 0, 1, 0, 10000, 10500, {{3, F4}});
    b.end_events();
    return b;
}

}  // namespace

// related: preceding / following follow nesting one way and flows transitively
TEST(Related, PrecedingFollowingFollowNestingOneWayAndFlowsTransitively) {
    TraceModel m;
    ingest(m, pipeline());
    const uint32_t main = T(m, 100), worker = T(m, 200);
    const ZoneRef A{main, 0, 1000}, B{main, 1, 1100}, E{main, 0, 5000}, G{main, 1, 5100};
    ASSERT_TRUE(m.resolve(B));
    ASSERT_TRUE(m.resolve(G));

    // B -> (F1) D -> (F2) E > G. Not C (D's parent) and not S (D's sibling).
    RelatedSearch s;
    s.reset(m, B, RelatedDirection::Following);
    EXPECT_TRUE(s.run(m));
    EXPECT_EQ(names(m, s.zones()), S({"200:3100", "100:5000", "100:5100"}));
    EXPECT_EQ(s.flows(), (std::vector<uint64_t>{F1, F2}));
    EXPECT_FALSE(s.truncated());

    // A's descendants lead into the same chain.
    EXPECT_TRUE(names(m, related_zones(m, A, RelatedDirection::Following)) ==
                S({"100:1100", "200:3100", "100:5000", "100:5100"}));

    // G <- E (parent) <- (F2) D <- C (parent), D <- (F1) B <- A (parent). Not S, not E's other descendants.
    EXPECT_TRUE(names(m, related_zones(m, G, RelatedDirection::Preceding)) ==
                S({"100:5000", "200:3100", "200:3000", "100:1100", "100:1000"}));
    EXPECT_TRUE(names(m, related_zones(m, E, RelatedDirection::Preceding)) ==
                S({"200:3100", "200:3000", "100:1100", "100:1000"}));

    // Connected from G adds S (a descendant of C) but nothing unrelated (H, P, ...).
    EXPECT_TRUE(names(m, related_zones(m, G, RelatedDirection::Connected)) ==
                S({"100:5000", "200:3100", "200:3000", "200:3600", "100:1100", "100:1000"}));

    // An unrelated zone has no related zones.
    EXPECT_TRUE(related_zones(m, ZoneRef{worker, 0, 7000}, RelatedDirection::Connected).empty());
    // A stale reference yields nothing (and does not crash).
    EXPECT_TRUE(related_zones(m, ZoneRef{worker, 0, 7001}, RelatedDirection::Connected).empty());
    EXPECT_TRUE(related_zones(m, ZoneRef{}, RelatedDirection::Following).empty());
}

// related: unbound points are skipped, fibers take part, cycles terminate
TEST(Related, UnboundPointsAreSkippedFibersTakePartCyclesTerminate) {
    TraceModel m;
    ingest(m, pipeline());
    const uint32_t main = T(m, 100), worker = T(m, 200), fiber = T(m, 900);
    // F3: begin in P, step outside any zone, end in Q: P and Q stay connected.
    EXPECT_EQ(names(m, related_zones(m, ZoneRef{main, 0, 9000}, RelatedDirection::Following)), S({"200:9600"}));
    EXPECT_EQ(names(m, related_zones(m, ZoneRef{worker, 0, 9600}, RelatedDirection::Preceding)), S({"100:9000"}));
    // F4: the waker flow into a coroutine on its fiber track.
    EXPECT_EQ(names(m, related_zones(m, ZoneRef{main, 0, 9800}, RelatedDirection::Following)), S({"900:10000"}));
    EXPECT_EQ(names(m, related_zones(m, ZoneRef{fiber, 0, 10000}, RelatedDirection::Preceding)), S({"100:9800"}));
    // F5 / F6 form a cycle X -> Y -> X.
    for (RelatedDirection d : {RelatedDirection::Preceding, RelatedDirection::Following, RelatedDirection::Connected}) {
        RelatedSearch s;
        s.reset(m, ZoneRef{main, 0, 20000}, d);
        EXPECT_TRUE(s.run(m));
        EXPECT_EQ(names(m, s.zones()), S({"200:21000"}));
        EXPECT_EQ(s.flows().size(), 2);
    }
}

namespace {

// Fiber 900 runs in two slices: on worker inside R1, then on main inside L. Its lifetime zone stays open across the
// suspension; a runs in the first slice, q in the second. Fiber 901 runs once on worker, inside R1 as well.
// worker: R1 [1000,2000] > slice(900) [1100,1300], slice(901) [1400,1500]
// main:   L  [3000,4000] > slice(900) [3100,3300]
// 900:    life [1100,3300] > a [1150,1250], q [3150,3250]
// 901:    o [1400,1500]
Builder fibers() {
    Builder b = rel_preamble();
    b.track(901, P::TrackKind::Fiber, "other", 0, 200);
    b.begin_events(200);
    b.fiber_slice(900, 1, 1100, 1300);
    b.fiber_slice(901, 1, 1400, 1500);
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.end_events();
    b.begin_events(100);
    b.fiber_slice(900, 1, 3100, 3300);
    b.zone(1, 0, 1, 0, 3000, 4000);
    b.end_events();
    b.begin_events(900);
    b.zone(1, 1, 1, 0, 1150, 1250);
    b.zone(1, 1, 1, 0, 3150, 3250);
    b.zone(1, 0, 1, 0, 1100, 3300);
    b.end_events();
    b.begin_events(901);
    b.zone(1, 0, 1, 0, 1400, 1500);
    b.end_events();
    return b;
}

}  // namespace

// related: a fiber's slice index finds the slice running it at a time
TEST(Related, AFibersSliceIndexFindsTheSliceRunningItAtATime) {
    TraceModel m;
    ingest(m, fibers());
    const uint32_t main = T(m, 100), worker = T(m, 200), coro = T(m, 900), other = T(m, 901);
    EXPECT_EQ(m.track(coro).fiber_slices().size(), 2);
    EXPECT_EQ(m.track(other).fiber_slices().size(), 1);
    EXPECT_TRUE(m.track(worker).fiber_slices().empty());
    EXPECT_EQ(m.fiber_slice_at(coro, 1100), (ZoneRef{worker, 1, 1100}));
    EXPECT_EQ(m.fiber_slice_at(coro, 1300), (ZoneRef{worker, 1, 1100}));
    EXPECT_EQ(m.fiber_slice_at(coro, 3200), (ZoneRef{main, 1, 3100}));
    EXPECT_FALSE(m.fiber_slice_at(coro, 2000).valid());  // suspended
    EXPECT_FALSE(m.fiber_slice_at(coro, 1050).valid());
    EXPECT_FALSE(m.fiber_slice_at(other, 1200).valid());  // another fiber's slice
    EXPECT_FALSE(m.fiber_slice_at(worker, 1200).valid());
    EXPECT_FALSE(m.fiber_slice_at(12345, 1200).valid());

    // Slices arriving out of order (a late chunk) are merged into the index.
    Builder late = rel_preamble();  // (same producer instance: the same stream)
    late.begin_events(200);
    late.fiber_slice(900, 0, 500, 600);
    late.end_events();
    {
        SourceId s = m.add_manual_source("late");
        m.feed(s, 0, late.out.data(), late.out.size());
        m.end_manual_source(s);
        m.ingest_all();
    }
    EXPECT_EQ(m.track(coro).fiber_slices().size(), 3);
    EXPECT_EQ(m.fiber_slice_at(coro, 550), (ZoneRef{worker, 0, 500}));

    // Evicting the threads' data leaves index entries that no longer resolve: pruned, never resolved.
    Builder end = rel_preamble();
    end.track_end(100, 5000);
    end.track_end(200, 5000);
    {
        SourceId s = m.add_manual_source("end");
        m.feed(s, 0, end.out.data(), end.out.size());
        m.end_manual_source(s);
        m.ingest_all();
    }
    m.evict_to(0);
    EXPECT_FALSE(m.resolve(ZoneRef{worker, 1, 1100}));
    EXPECT_FALSE(m.fiber_slice_at(coro, 1200).valid());
    EXPECT_TRUE(m.track(coro).fiber_slices().empty());
    EXPECT_TRUE(m.track(other).fiber_slices().empty());
}

// related: fiber slices nest the fiber's zones across tracks
TEST(Related, FiberSlicesNestTheFibersZonesAcrossTracks) {
    TraceModel m;
    ingest(m, fibers());
    const uint32_t main = T(m, 100), worker = T(m, 200), coro = T(m, 900);
    const ZoneRef R1{worker, 0, 1000}, slice2{main, 1, 3100}, q{coro, 1, 3150};
    ASSERT_TRUE(m.resolve(R1));
    ASSERT_TRUE(m.resolve(slice2));
    ASSERT_TRUE(m.resolve(q));

    // q began in the second slice (on main, in L); its fiber parent, the lifetime zone, in the first (on worker,
    // in R1).
    EXPECT_TRUE(names(m, related_zones(m, q, RelatedDirection::Preceding)) ==
                S({"900:1100", "100:3100", "100:3000", "200:1100", "200:1000"}));
    // What R1 ran: both slices and the zones beginning in them, and the lifetime zone's later child q.
    EXPECT_TRUE(names(m, related_zones(m, R1, RelatedDirection::Following)) ==
                S({"200:1100", "200:1400", "900:1100", "900:1150", "900:3150", "901:1400"}));
    // A slice is followed by the zones that begin in it only (not the lifetime zone that began earlier).
    EXPECT_EQ(names(m, related_zones(m, slice2, RelatedDirection::Following)), S({"900:3150"}));

    // Connected from q: the coroutine, where it ran and in which work items, but not what else those ran (the
    // other fiber's slice in R1).
    EXPECT_TRUE(names(m, related_zones(m, q, RelatedDirection::Connected)) ==
                S({"900:1100", "900:1150", "100:3100", "100:3000", "200:1100", "200:1000"}));
    // Connected from R1 itself expands its contents as before, the other fiber included.
    EXPECT_TRUE(names(m, related_zones(m, R1, RelatedDirection::Connected)) ==
                S({"200:1100", "200:1400", "900:1100", "900:1150", "900:3150", "901:1400", "100:3100", "100:3000"}));

    // Resumable in single steps with the same result.
    RelatedSearch s;
    s.reset(m, q, RelatedDirection::Connected);
    int calls = 0;
    while (!s.run(m, 1)) ++calls;
    EXPECT_GT(calls, 6);
    EXPECT_EQ(names(m, s.zones()), names(m, related_zones(m, q, RelatedDirection::Connected)));
}

// related: points without a zone are reported on the side searched
TEST(Related, PointsWithoutAZoneAreReportedOnTheSideSearched) {
    // worker: Z [1000,2000] (end F1; begin F2, end F2), Y [5000,6000] (end F3; begin F4)
    // main:   F1 begin at 900 outside any zone (what started Z); F2 step at 1500 (Z passes main and comes back);
    //         an instant at 3000 (begin F3: bound to the instant, not to a zone); F4 steps at 7000 and 7100, no end
    // main:   M [8000,9000], unrelated
    const uint64_t F7 = P::make_flow_id(1, 7);
    Builder b = rel_preamble();
    b.begin_events(100);
    b.flow(1, F1, 900);
    b.flow(2, F2, 1500);
    b.instant(1, 1, 0, 3000, {{1, F3}});
    b.flow(2, F4, 7000);
    b.flow(2, F4, 7100);
    b.zone(1, 0, 1, 0, 8000, 9000, {{1, F7}});
    b.end_events();
    b.begin_events(200);
    b.zone(1, 0, 1, 0, 1000, 2000, {{3, F1}, {1, F2}, {3, F2}});
    b.zone(1, 0, 1, 0, 5000, 6000, {{3, F3}, {1, F4}});
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const uint32_t main = T(m, 100), worker = T(m, 200);
    const ZoneRef Z{worker, 0, 1000}, Y{worker, 0, 5000};
    ASSERT_TRUE(m.resolve(Z));
    ASSERT_TRUE(m.resolve(Y));
    auto points = [&](const ZoneRef& start, RelatedDirection d, size_t max_zones = RelatedSearch::kDefaultMaxZones) {
        RelatedSearch s;
        s.reset(m, start, d, max_zones);
        while (!s.run(m, 1)) {
        }
        EXPECT_TRUE(s.zones().empty());
        std::vector<std::string> v;
        for (const RelatedPoint& p : s.points()) {
            EXPECT_EQ(p.track, main);
            v.push_back(std::to_string(p.flow_id == F1   ? 1
                                       : p.flow_id == F2 ? 2
                                       : p.flow_id == F3 ? 3
                                                         : 4) +
                        "@" + std::to_string(p.t));
        }
        std::sort(v.begin(), v.end());
        std::vector<uint64_t> flows = s.flows();
        std::sort(flows.begin(), flows.end());
        return std::make_pair(v, flows);
    };
    using Ids = std::vector<uint64_t>;
    // Z: F1's begin precedes it; F2's step both follows (after its begin) and precedes (before its end) it.
    EXPECT_EQ(points(Z, RelatedDirection::Preceding), std::make_pair(S({"1@900", "2@1500"}), Ids{F1, F2}));
    EXPECT_EQ(points(Z, RelatedDirection::Following), std::make_pair(S({"2@1500"}), Ids{F2}));
    EXPECT_EQ(points(Z, RelatedDirection::Connected), std::make_pair(S({"1@900", "2@1500"}), Ids{F1, F2}));  // once
    // Y: the instant precedes it; both trailing steps follow it (to the chain's end).
    EXPECT_EQ(points(Y, RelatedDirection::Preceding), std::make_pair(S({"3@3000"}), Ids{F3}));
    EXPECT_EQ(points(Y, RelatedDirection::Following), std::make_pair(S({"4@7000", "4@7100"}), Ids{F4}));
    // More points than the limit: the rest is dropped and the result says so.
    {
        RelatedSearch s;
        s.reset(m, Y, RelatedDirection::Following, 1);
        EXPECT_TRUE(s.run(m));
        EXPECT_EQ(s.points().size(), 1);
        EXPECT_TRUE(s.truncated());
        s.reset(m, Y, RelatedDirection::Following, 2);
        EXPECT_TRUE(s.run(m));
        EXPECT_EQ(s.points().size(), 2);
        EXPECT_FALSE(s.truncated());
    }
    // A zone holding many points of a chain, with points outside any zone between them, reports each once.
    Builder b2 = rel_preamble();
    b2.begin_events(200);
    b2.zone(1, 0, 1, 0, 1000, 90000, {{1, F5}});
    for (uint64_t i = 0; i < 200; ++i) b2.flow(2, F5, 2000 + i * 100);
    b2.end_events();
    b2.begin_events(100);
    for (uint64_t i = 0; i < 200; ++i) b2.flow(2, F5, 2050 + i * 100);
    b2.end_events();
    TraceModel m2;
    ingest(m2, b2);
    for (RelatedDirection d : {RelatedDirection::Preceding, RelatedDirection::Following, RelatedDirection::Connected}) {
        RelatedSearch s;
        s.reset(m2, ZoneRef{T(m2, 200), 0, 1000}, d);
        EXPECT_TRUE(s.run(m2));
        EXPECT_TRUE(s.zones().empty());
        // (Preceding: the last point on main comes after every point of the zone.)
        EXPECT_EQ(s.points().size(), (d == RelatedDirection::Preceding ? 199u : 200u));
        EXPECT_EQ(s.flows(), Ids{F5});
    }
}

// related: resumable in small steps, bounded by the zone limit
TEST(Related, ResumableInSmallStepsBoundedByTheZoneLimit) {
    TraceModel m;
    ingest(m, pipeline());
    const ZoneRef A{T(m, 100), 0, 1000};
    RelatedSearch full;
    full.reset(m, A, RelatedDirection::Connected);
    full.run(m);
    RelatedSearch step;
    step.reset(m, A, RelatedDirection::Connected);
    size_t calls = 0;
    while (!step.run(m, 1)) ++calls;
    EXPECT_GT(calls, 2);
    EXPECT_EQ(names(m, step.zones()), names(m, full.zones()));
    EXPECT_EQ(step.flows(), full.flows());

    // A parent with 50 children: the limit stops the search and reports truncation.
    Builder b = rel_preamble();
    b.begin_events(100);
    for (int i = 0; i < 50; ++i) b.zone(1, 1, 1, 0, 1000 + uint64_t(i) * 10, 1005 + uint64_t(i) * 10);
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.end_events();
    TraceModel m2;
    ingest(m2, b);
    const ZoneRef parent{T(m2, 100), 0, 1000};
    bool truncated = false;
    EXPECT_EQ(related_zones(m2, parent, RelatedDirection::Following, 10, &truncated).size(), 10);
    EXPECT_TRUE(truncated);
    EXPECT_EQ(related_zones(m2, parent, RelatedDirection::Following, 1000, &truncated).size(), 50);
    EXPECT_FALSE(truncated);
    // A child's preceding zones: just the parent (siblings are not ancestors).
    EXPECT_EQ(related_zones(m2, ZoneRef{T(m2, 100), 1, 1100}, RelatedDirection::Preceding).size(), 1);
}

// related: open zones nest like closed ones
TEST(Related, OpenZonesNestLikeClosedOnes) {
    Builder b = rel_preamble();
    const uint64_t F = P::make_flow_id(1, 9);
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 1000, 1100, {{1, F}});
    b.end_events();
    b.begin_events(200);
    b.open_zone(1, 0, 1, 0, 2000);
    b.open_zone(1, 1, 1, 0, 2100);
    b.flow(3, F, 2150);  // binds to the innermost (open) zone at depth 1
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const uint32_t worker = T(m, 200);
    const ZoneRef outer{worker, ZoneRef::kOpenLane, 2000}, inner{worker, ZoneRef::kOpenLane, 2100};
    ASSERT_TRUE(m.resolve(outer));
    ASSERT_TRUE(m.resolve(inner));
    EXPECT_EQ(names(m, related_zones(m, outer, RelatedDirection::Following)), S({"200:2100"}));
    EXPECT_EQ(names(m, related_zones(m, inner, RelatedDirection::Preceding)), S({"200:2000", "100:1000"}));
    EXPECT_EQ(names(m, related_zones(m, ZoneRef{T(m, 100), 0, 1000}, RelatedDirection::Following)), S({"200:2100"}));
}

// related: a long outer zone with many children and arrows stays bounded per step
TEST(Related, ALongOuterZoneWithManyChildrenAndArrowsStaysBoundedPerStep) {
    // 150000 children, each with an arrow to a zone on another thread: Following from the outer zone hits the zone
    // limit. Each run(1024) call must stay short enough for a UI frame budget even though one expansion (the outer
    // zone's descendants) is large.
    constexpr int kN = 150000;
    Builder b = rel_preamble();
    b.begin_events(100);
    for (int i = 0; i < kN; ++i)
        b.zone(1, 1, 1, 0, 1000 + uint64_t(i) * 10, 1005 + uint64_t(i) * 10,
               {{1, P::make_flow_id(1, uint64_t(i) + 100)}});
    b.zone(1, 0, 1, 0, 1000, 1000 + uint64_t(kN) * 10);
    b.end_events();
    b.begin_events(200);
    for (int i = 0; i < kN; ++i)
        b.zone(1, 0, 1, 0, 1006 + uint64_t(i) * 10, 1009 + uint64_t(i) * 10,
               {{3, P::make_flow_id(1, uint64_t(i) + 100)}});
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const ZoneRef outer{T(m, 100), 0, 1000};
    ASSERT_TRUE(m.resolve(outer));
    for (RelatedDirection d : {RelatedDirection::Following, RelatedDirection::Connected}) {
        RelatedSearch s;
        s.reset(m, outer, d);
        uint64_t worst = 0, total = 0;
        size_t calls = 0, max_added = 0;
        while (!s.done()) {
            const size_t before = s.zones().size();
            const uint64_t t0 = monotonic_ns();
            s.run(m, 1024);
            const uint64_t dt = monotonic_ns() - t0;
            worst = std::max(worst, dt);
            total += dt;
            max_added = std::max(max_added, s.zones().size() - before);
            ++calls;
        }
        // Deterministic form of "bounded per call": every zone added costs at least one work unit (an arrow visit
        // can add two), so one call adds at most ~2 x 1024; the outer zone's 150000 descendants need many calls.
        EXPECT_LE(max_added, 2 * 1024 + 2);
        EXPECT_GE(calls, RelatedSearch::kDefaultMaxZones / (2 * 1024 + 2));
        EXPECT_TRUE(s.truncated());
        EXPECT_EQ(s.zones().size(), RelatedSearch::kDefaultMaxZones);
        SVKT_NOTE("related: " << (d == RelatedDirection::Following ? "following" : "connected") << " total "
                              << double(total) / 1e6 << " ms, longest run(1024) " << double(worst) / 1e6 << " ms");
    }
    // From one child: just its arrow target (and nothing else).
    EXPECT_EQ(related_zones(m, ZoneRef{T(m, 100), 1, 1000 + 500 * 10}, RelatedDirection::Following).size(), 1);
}

// related: data ingested between steps, and an open zone that closes mid-search
TEST(Related, DataIngestedBetweenStepsAndAnOpenZoneThatClosesMidSearch) {
    const uint64_t Fin = P::make_flow_id(1, 50);
    TraceModel m;
    SourceId src = m.add_manual_source("live");
    auto feed = [&](const Builder& b) {
        m.feed(src, 0, b.out.data(), b.out.size());
        m.ingest_all();
    };
    // Part 1: an open outer zone on main with 100 closed children; a zone on worker begins a flow that will end in
    // the outer zone once it closes.
    Builder b1 = rel_preamble();
    b1.begin_events(200);
    b1.zone(1, 0, 1, 0, 500, 600, {{1, Fin}});
    b1.end_events();
    b1.begin_events(100);
    b1.open_zone(1, 0, 1, 0, 1000);
    for (int i = 0; i < 100; ++i) b1.zone(1, 1, 1, 0, 1100 + uint64_t(i) * 10, 1105 + uint64_t(i) * 10);
    b1.end_events();
    feed(b1);
    const uint32_t main = T(m, 100);
    const ZoneRef outer_open{main, ZoneRef::kOpenLane, 1000};
    ASSERT_TRUE(m.resolve(outer_open));

    // Following from the open outer zone, one unit per call: the descendant scan is in progress after part 1 ...
    RelatedSearch fol;
    fol.reset(m, outer_open, RelatedDirection::Following);
    for (int i = 0; i < 40; ++i) fol.run(m, 1);
    EXPECT_FALSE(fol.done());
    // ... and preceding from a child has queued the open outer zone without expanding it yet.
    RelatedSearch prec;
    prec.reset(m, ZoneRef{main, 1, 1100}, RelatedDirection::Preceding);
    prec.run(m, 1);  // starts the child
    prec.run(m, 1);  // its ancestors: the open outer zone is queued
    EXPECT_FALSE(prec.done());

    // Part 2: 100 more children, then the outer zone closes carrying the end of Fin.
    Builder b2;
    b2.begin_events(100);
    for (int i = 100; i < 200; ++i) b2.zone(1, 1, 1, 0, 1100 + uint64_t(i) * 10, 1105 + uint64_t(i) * 10);
    b2.zone(1, 0, 1, 0, 1000, 5000, {{3, Fin}});
    b2.end_events();
    feed(b2);
    EXPECT_FALSE(m.resolve(outer_open));  // closed: now in depth lane 0
    ASSERT_TRUE(m.resolve(ZoneRef{main, 0, 1000}));

    while (!fol.run(m, 7)) {
    }
    // The scan resumed by time: the children of part 2 lie after the resume point and are found too. (The open
    // start zone keeps its descendant scan bounded by kTimeMax; nothing else is on the track.)
    EXPECT_EQ(fol.zones().size(), 200);
    while (!prec.run(m, 3)) {
    }
    // The queued open ref was found again in its depth lane, so its incoming arrow (Fin) was followed.
    EXPECT_EQ(names(m, prec.zones()), S({"100:1000", "200:500"}));
}

// related: equal begins in overflow rows, long chains, truncated chains
TEST(Related, EqualBeginsInOverflowRowsLongChainsTruncatedChains) {
    Builder b = rel_preamble();
    // A parent with 20 CROSS_CONTEXT children that all begin at the same time (overflow rows; resume_skip). Ends
    // 2 us apart: closer ones would be merged as duplicates (1 us tolerance).
    b.begin_events(100);
    for (int i = 0; i < 20; ++i) b.zone(1, 1, 1, 0, 2000, 4000 + uint64_t(i) * 2000, {}, {}, P::flags::CrossContext);
    b.zone(1, 0, 1, 0, 1000, 50000);
    b.end_events();
    // A flow whose middle zone A records 100 steps of it (a loop): X -> A (100 points) -> Y.
    const uint64_t F = P::make_flow_id(1, 77);
    b.begin_events(200);
    b.zone(1, 0, 1, 0, 10000, 10100, {{1, F}});
    b.zone(1, 0, 1, 0, 11000, 13000);
    for (int i = 0; i < 100; ++i) b.flow(2, F, 11010 + uint64_t(i) * 10);
    b.zone(1, 0, 1, 0, 14000, 14100, {{3, F}});
    b.end_events();
    // A chain longer than kMaxChainPoints (standalone points outside zones).
    const uint64_t G = P::make_flow_id(1, 78);
    b.begin_events(200);
    b.zone(1, 0, 1, 0, 20000, 20100, {{1, G}});
    for (size_t i = 0; i < RelatedSearch::kMaxChainPoints + 5; ++i) b.flow(2, G, 30000 + uint64_t(i) * 10);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const uint32_t main = T(m, 100), worker = T(m, 200);

    RelatedSearch s;
    s.reset(m, ZoneRef{main, 0, 1000}, RelatedDirection::Following);
    while (!s.run(m, 1)) {
    }
    EXPECT_EQ(s.zones().size(), 20);
    for (const RelatedZone& z : s.zones()) EXPECT_LT(z.ref.lane, 0);  // all in overflow rows

    EXPECT_TRUE(names(m, related_zones(m, ZoneRef{worker, 0, 10000}, RelatedDirection::Following)) ==
                S({"200:11000", "200:14000"}));
    EXPECT_TRUE(names(m, related_zones(m, ZoneRef{worker, 0, 14000}, RelatedDirection::Preceding)) ==
                S({"200:11000", "200:10000"}));

    bool truncated = false;
    EXPECT_TRUE(related_zones(m, ZoneRef{worker, 0, 20000}, RelatedDirection::Following, 1000, &truncated).empty());
    EXPECT_TRUE(truncated);
}
