// TraceModel: lanes, duplicates, overflow, late data, history, reconnect merge, open zones, fibers, flows, stats,
// eviction, counters, alignment rules.
#include "builder.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <random>
#include <string>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

constexpr uint64_t kReal = 1700000000000000000ull;

// Identity clock (ticks == mono ns), foreign clock domain unless told otherwise.
Builder preamble(uint64_t instance = 1, const std::string& domain = "test-domain", uint64_t real = kReal) {
    Builder b;
    b.hello(instance, 1.0, domain);
    b.clock(1000, 1000, real + 1000);
    b.clock(1000000000000ull, 1000000000000ull, real + 1000000000000ull);
    b.str(1, "outer");
    b.str(2, "inner");
    b.str(3, "leaf");
    b.str(4, "main");
    b.loc(1, 1, 0, 0, 10, 0, 2);
    b.loc(2, 2, 0, 0, 20, 0x123456, 1);
    b.loc(3, 3, 0, 0, 30, 0, 0);
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.track(200, P::TrackKind::Thread, "worker", 2);
    return b;
}

void ingest(TraceModel& m, const Builder& b, SourceId* sid = nullptr) {
    SourceId s = m.add_manual_source("test");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.end_manual_source(s);
    m.ingest_all();
    if (sid) *sid = s;
}

std::vector<Zone> lane_zones(const ZoneLane& l) {
    std::vector<Zone> v;
    for (const auto& b : l.blocks()) v.insert(v.end(), b.z.begin(), b.z.end());
    return v;
}

const Track& T(const TraceModel& m, uint64_t id, uint32_t stream = 0) {
    const Track* t = m.find_track(stream, id);
    SVKT_THROW_ON_FAILURE(EXPECT_NE(t, nullptr));
    return *t;
}

}  // namespace

// model: live zones out of order are sorted; duplicates dropped
TEST(Model, LiveZonesOutOfOrderAreSortedDuplicatesDropped) {
    Builder b = preamble();
    // Live (no history): depth 0 zones arrive in reverse order, plus duplicates (exact and 300 ns drift).
    for (int i = 9; i >= 0; --i) b.zone_msg(100, 0, 1, 0, 10000 + i * 1000, 10000 + i * 1000 + 500);
    b.zone_msg(100, 0, 1, 0, 13000, 13500);              // exact duplicate
    b.zone_msg(100, 0, 1, 0, 14000 + 300, 14500 + 300);  // duplicate within tolerance
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    ASSERT_EQ(t.lanes().size(), 1);
    auto z = lane_zones(t.lanes()[0]);
    ASSERT_EQ(z.size(), 10);
    for (size_t i = 0; i < z.size(); ++i) EXPECT_EQ(z[i].begin, int64_t(10000 + i * 1000));
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 2);
    EXPECT_TRUE(t.overflow_lanes().empty());
    EXPECT_EQ(m.zone_name(z[0]), "outer");
}

// model: overlaps at equal depth and CROSS_CONTEXT zones go to overflow rows
TEST(Model, OverlapsAtEqualDepthAndCROSSCONTEXTZonesGoToOverflowRows) {
    Builder b = preamble();
    b.zone_msg(100, 0, 1, 0, 1000, 5000);
    b.zone_msg(100, 0, 1, 0, 4000, 8000);  // overlaps the first
    b.zone_msg(100, 0, 1, 0, 2500, 4200);  // overlaps both -> second overflow row
    b.zone_msg(100, 0, 1, 0, 9000, 9500);  // fine
    b.zone_msg(100, 1, 2, 0, 1200, 1300, P::flags::CrossContext);
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    EXPECT_EQ(lane_zones(t.lanes()[0]).size(), 2);
    ASSERT_GE(t.overflow_lanes().size(), 2);
    size_t total_overflow = 0;
    for (const auto& l : t.overflow_lanes()) {
        auto v = lane_zones(l);
        total_overflow += v.size();
        // Each overflow row keeps the non-overlap invariant.
        for (size_t i = 1; i < v.size(); ++i) EXPECT_GE(v[i].begin, v[i - 1].end);
        EXPECT_FALSE(l.may_overlap());
    }
    EXPECT_EQ(total_overflow, 3);
    EXPECT_EQ(m.stream(0).overflow_count(), 3);
    EXPECT_EQ(t.zone_count(), 5);
}

// model: live late buffer merges late zones into place
TEST(Model, LiveLateBufferMergesLateZonesIntoPlace) {
    Builder b = preamble();
    for (int i = 0; i < 100; ++i) b.zone_msg(100, 0, 1, 0, 1000000 + i * 10000, 1000000 + i * 10000 + 5000);
    TraceModel m;
    SourceId s = m.add_manual_source("live");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    EXPECT_EQ(T(m, 100).zone_count(), 100);
    Builder late;
    late.zone_msg(100, 0, 1, 0, 1000000 + 50 * 10000 + 6000, 1000000 + 50 * 10000 + 8000);  // fits in a gap
    late.zone_msg(100, 0, 1, 0, 1000000 + 20 * 10000 + 1000, 1000000 + 20 * 10000 + 2000);  // overlaps -> overflow
    late.zone_msg(100, 0, 1, 0, 500, 600);                                                  // before everything
    m.feed(s, 0, late.out.data(), late.out.size());
    m.ingest();
    const Track& t = T(m, 100);
    auto z = lane_zones(t.lanes()[0]);
    EXPECT_EQ(z.size(), 102);
    EXPECT_TRUE(std::is_sorted(z.begin(), z.end(), [](const Zone& a, const Zone& c) { return a.begin < c.begin; }));
    EXPECT_EQ(z.front().begin, 500);
    EXPECT_EQ(t.overflow_lanes().size(), 1);
}

// model: history is merged once at HistoryEnd
TEST(Model, HistoryIsMergedOnceAtHistoryEnd) {
    Builder b = preamble();
    b.history_begin(0);
    std::vector<int> order(200);
    for (int i = 0; i < 200; ++i) order[i] = i;
    std::shuffle(order.begin(), order.end(), std::mt19937(7));
    for (int i : order) b.zone_msg(100, 0, 1, 0, 1000 + i * 100, 1000 + i * 100 + 50);
    Builder end;
    end.history_end();
    TraceModel m;
    SourceId s = m.add_manual_source("hist");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    // Still inside the history: nothing merged into the lanes yet.
    EXPECT_EQ(T(m, 100).lanes()[0].size(), 0);
    m.feed(s, 0, end.out.data(), end.out.size());
    m.ingest();
    auto z = lane_zones(T(m, 100).lanes()[0]);
    ASSERT_EQ(z.size(), 200);
    for (size_t i = 1; i < z.size(); ++i) EXPECT_GT(z[i].begin, z[i - 1].begin);
    EXPECT_TRUE(m.stream(0).history_complete);
}

// model: reconnect to the same instance merges, ids are per connection, text is the key
TEST(Model, ReconnectToTheSameInstanceMergesIdsArePerConnectionTextIsTheKey) {
    Builder a = preamble(77);
    a.history_begin(0);
    for (int i = 0; i < 50; ++i) a.zone_msg(100, 0, 1, 0, 1000 + i * 100, 1000 + i * 100 + 50);
    a.history_end();
    // Second connection: different string/loc ids for the same texts, overlapping history + new zones.
    Builder c;
    c.hello(77, 1.0, "test-domain");
    c.clock(1000, 1000, kReal + 1000);
    c.str(9, "outer");
    c.loc(5, 9, 0, 0, 10, 0, 2);
    c.history_begin(0);
    for (int i = 25; i < 80; ++i) c.zone_msg(100, 0, 5, 0, 1000 + i * 100, 1000 + i * 100 + 50);
    c.history_end();
    TraceModel m;
    ingest(m, a);
    ingest(m, c);
    ASSERT_EQ(m.streams().size(), 1);
    const Track& t = T(m, 100);
    auto z = lane_zones(t.lanes()[0]);
    EXPECT_EQ(z.size(), 80);
    EXPECT_TRUE(t.overflow_lanes().empty());
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 25);
    // Both connections' locations resolve to the same interned location.
    EXPECT_EQ(z[10].loc, z[70].loc);
    EXPECT_EQ(m.stream(0).sources.size(), 1);
}

// model: late string / location definitions resolve placeholders
TEST(Model, LateStringLocationDefinitionsResolvePlaceholders) {
    Builder b;
    b.hello(3);
    b.clock(0, 0, kReal);
    b.zone_msg(100, 0, 7, 0, 100, 200);  // loc 7 unknown yet
    b.zone_msg(100, 1, 1, 5, 120, 150);  // name 5 unknown yet, loc 1 unknown
    TraceModel m;
    SourceId s = m.add_manual_source("p");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    const Track& t = T(m, 100);
    Zone z0 = lane_zones(t.lanes()[0])[0], z1 = lane_zones(t.lanes()[1])[0];
    EXPECT_EQ(m.zone_name(z0), "<loc 7>");
    EXPECT_EQ(m.zone_name(z1), "<str 5>");
    EXPECT_EQ(t.name, "track 0x64");
    Builder d;
    d.str(5, "late name");
    d.str(6, "loc name");
    d.loc(7, 6, 0, 0, 1, 0xABCDEF, 1);
    d.track(100, P::TrackKind::Thread, "named later");
    m.feed(s, 0, d.out.data(), d.out.size());
    m.ingest();
    EXPECT_EQ(m.zone_name(z0), "loc name");
    EXPECT_EQ(m.zone_name(z1), "late name");
    EXPECT_EQ(m.zone_color(z0), 0xABCDEF);
    EXPECT_EQ(t.name, "named later");
}

// model: open zones are provisional, replaced per set and superseded by real zones
TEST(Model, OpenZonesAreProvisionalReplacedPerSetAndSupersededByRealZones) {
    Builder b = preamble();
    b.begin_events(100);
    b.open_zone(2, 0, 1, 0, 1000);
    b.open_zone(1, 1, 2, 0, 1100);
    b.open_zone(0, 2, 3, 0, 1200);
    b.end_events();
    TraceModel m;
    SourceId s = m.add_manual_source("p");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    EXPECT_EQ(T(m, 100).open_zones().size(), 3);
    EXPECT_EQ(T(m, 100).open_zones()[0].end, kTimeMax);
    // The depth-2 zone completes.
    Builder c;
    c.zone_msg(100, 2, 3, 0, 1200, 1300);
    m.feed(s, 0, c.out.data(), c.out.size());
    m.ingest();
    EXPECT_EQ(T(m, 100).open_zones().size(), 2);
    // A new set replaces the previous one completely.
    Builder d;
    d.begin_events(100);
    d.open_zone(2, 0, 1, 0, 1000);
    d.open_zone(1, 1, 2, 0, 1400);
    d.end_events();
    m.feed(s, 0, d.out.data(), d.out.size());
    m.ingest();
    ASSERT_EQ(T(m, 100).open_zones().size(), 2);
    EXPECT_EQ(T(m, 100).open_zones()[1].begin, 1400);
    // zone_at sees open zones.
    ZoneRef r = m.zone_at(T(m, 100).index, 1500);
    EXPECT_EQ(r.lane, ZoneRef::kOpenLane);
    EXPECT_EQ(r.begin, 1400);
}

// model: fiber slices live in the thread's lanes and link to the fiber track
TEST(Model, FiberSlicesLiveInTheThreadsLanesAndLinkToTheFiberTrack) {
    Builder b = preamble();
    b.track(900, P::TrackKind::Fiber, "conn 7", 0, 200);
    b.begin_events(200);
    b.zone(1, 0, 1, 0, 1000, 9000);
    b.fiber_slice(900, 1, 2000, 3000);
    b.end_events();
    b.begin_events(900);
    b.zone(1, 0, 2, 0, 2100, 2900);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track& w = T(m, 200);
    ASSERT_EQ(w.lanes().size(), 2);
    Zone fs = lane_zones(w.lanes()[1])[0];
    EXPECT_NE((fs.flags & zflags::FiberSlice), 0);
    EXPECT_EQ(m.zone_name(fs), "conn 7");
    EXPECT_TRUE(m.track(fs.loc).is_fiber());
    EXPECT_EQ(T(m, 900).zone_count(), 1);
}

// model: flows bind lazily (zone-bound, innermost, explicit depth, open zone, unbound)
TEST(Model, FlowsBindLazilyZoneBoundInnermostExplicitDepthOpenZoneUnbound) {
    Builder b = preamble();
    const uint64_t F1 = P::make_flow_id(1, 1), F2 = P::make_flow_id(1, 2), F3 = P::make_flow_id(1, 3);
    b.str(77, "wake");
    b.begin_events(100);
    b.zone(1, 1, 2, 0, 1100, 1200, {{1, F1}});  // begin, bound to this zone
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.end_events();
    b.begin_events(200);
    b.zone(1, 2, 3, 0, 5200, 5300);
    b.zone(1, 1, 2, 0, 5100, 5900);
    b.zone(1, 0, 1, 0, 5000, 6000);
    b.flow(3, F1, 5250);                              // end: innermost -> depth-2 leaf
    b.flow(2, F1, 5150, 0);                           // step: explicit depth 0
    b.flow(1, F2, 7000, P::kFlowDepthInnermost, 77);  // outside any zone -> unbound; named "wake"
    b.open_zone(1, 0, 1, 0, 8000);
    b.end_events();
    b.begin_events(200);
    b.flow(3, F3, 8500);  // binds to the open zone
    b.end_events();
    TraceModel m;
    ingest(m, b);
    auto chain = m.flow_chain(F1);
    ASSERT_EQ(chain.size(), 3);
    EXPECT_EQ(chain[0].phase, 1);
    EXPECT_TRUE(chain[0].bound);
    EXPECT_EQ(chain[0].zone.lane, 1);
    EXPECT_EQ(chain[1].phase, 2);
    EXPECT_EQ(chain[1].zone.lane, 0);
    EXPECT_EQ(chain[2].phase, 3);
    EXPECT_TRUE(chain[2].bound);
    EXPECT_EQ(chain[2].zone.lane, 2);
    EXPECT_EQ(chain[2].zone.begin, 5200);
    auto c2 = m.flow_chain(F2);
    ASSERT_EQ(c2.size(), 1);
    EXPECT_FALSE(c2[0].bound);
    // What a point is: its name (standalone Flow records only) and how it was recorded.
    EXPECT_EQ(m.str(c2[0].name), "wake");
    EXPECT_EQ(c2[0].source, 0);
    EXPECT_EQ(chain[0].source, 1);  // in a zone's flows block: no name
    EXPECT_EQ(chain[0].name, 0);
    EXPECT_EQ(chain[2].source, 0);
    EXPECT_EQ(chain[2].name, 0);
    auto c3 = m.flow_chain(F3);
    ASSERT_EQ(c3.size(), 1);
    EXPECT_EQ(c3[0].zone.lane, ZoneRef::kOpenLane);
    // zone_flows: the leaf on track 200 has F1 (standalone end), the zone on track 100 carries it in its block.
    uint32_t t200 = T(m, 200).index, t100 = T(m, 100).index;
    auto ids = m.zone_flows(ZoneRef{t200, 2, 5200});
    ASSERT_EQ(ids.size(), 1);
    EXPECT_EQ(ids[0], F1);
    EXPECT_EQ(m.zone_flows(ZoneRef{t100, 1, 1100}), std::vector<uint64_t>{F1});
    EXPECT_TRUE(m.zone_flows(ZoneRef{t200, 1, 5100}).empty());
    auto in_range = m.flows_in_range(kTimeMin, kTimeMax);
    EXPECT_EQ(in_range.size(), 3);
    // Phase order wins over time order (cross-host clock error must not reverse arrows).
    Builder c = preamble(2);
    const uint64_t F4 = P::make_flow_id(2, 1);
    c.begin_events(100);
    c.flow(3, F4, 100);
    c.flow(1, F4, 900);
    c.end_events();
    TraceModel m2;
    ingest(m2, c);
    auto c4 = m2.flow_chain(F4);
    ASSERT_EQ(c4.size(), 2);
    EXPECT_EQ(c4[0].phase, 1);
    EXPECT_EQ(c4[1].phase, 3);
}

// model: args payloads are stored and decoded
TEST(Model, ArgsPayloadsAreStoredAndDecoded) {
    Builder b = preamble();
    b.str(10, "key_i");
    b.str(11, "key_s");
    b.str(12, "interned value");
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 100, 200, {},
           {TestArg::I(10, -42), TestArg::S(11, "inline"), TestArg::Id(11, 12), TestArg::F(10, 1.5),
            TestArg::B(11, true), TestArg::U(10, 1ull << 60)});
    b.instant(1, 0, 3, 150, {}, {TestArg::I(10, 7)});
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    Zone z = lane_zones(t.lanes()[0])[0];
    ASSERT_NE(z.payload, 0);
    Payload p = m.payload(0, z.payload);
    ASSERT_EQ(p.args.size(), 6);
    EXPECT_EQ(p.args[0].key, "key_i");
    EXPECT_EQ(p.args[0].i, -42);
    EXPECT_EQ(p.args[1].s, "inline");
    EXPECT_EQ(p.args[2].s, "interned value");
    EXPECT_EQ(p.args[3].f, 1.5);
    EXPECT_TRUE(p.args[4].b);
    EXPECT_EQ(p.args[5].u, (1ull << 60));
    EXPECT_EQ(format_arg_value(p.args[0]), "-42");
    ASSERT_EQ(t.instants().size(), 1);
    EXPECT_EQ(m.payload(0, t.instants()[0].payload).args.size(), 1);
}

// model: range statistics are keyed by name text across streams
TEST(Model, RangeStatisticsAreKeyedByNameTextAcrossStreams) {
    Builder a = preamble(1);
    a.zone_msg(100, 0, 1, 0, 1000, 2000);  // outer 1000
    a.zone_msg(100, 0, 1, 0, 3000, 6000);  // outer 3000
    a.zone_msg(100, 1, 2, 0, 3500, 4000);  // inner 500
    Builder c;
    c.hello(2, 1.0, "test-domain");
    c.clock(1000, 1000, kReal + 1000);
    c.str(40, "outer");  // same text, different id
    c.loc(41, 40);
    c.zone_msg(300, 0, 41, 0, 1000, 1500);
    TraceModel m;
    ingest(m, a);
    ingest(m, c);
    ASSERT_EQ(m.streams().size(), 2);
    // Both streams share the same domain + realtime: aligned to each other exactly.
    EXPECT_EQ(m.stream(0).alignment.offset_ns, m.stream(1).alignment.offset_ns);
    const Stream& s0 = m.stream(0);
    auto st = m.range_statistics(s0.to_timeline(0), s0.to_timeline(100000));
    ASSERT_EQ(st.size(), 2);
    EXPECT_EQ(st[0].name, "outer");
    EXPECT_EQ(st[0].count, 3);
    EXPECT_EQ(st[0].total_ns, 4500);
    EXPECT_EQ(st[0].min_ns, 500);
    EXPECT_EQ(st[0].max_ns, 3000);
    EXPECT_EQ(st[0].hist.count(), 3);  // 500, 1000, 3000 from both streams
    EXPECT_EQ(st[0].hist.quantile(0), 500);
    EXPECT_LE(std::abs(st[0].hist.quantile(0.5) - 1000), 1000 / 32);
    EXPECT_EQ(st[0].hist.quantile(1), 3000);
    EXPECT_EQ(st[1].name, "inner");
    StatsOptions o;
    o.clip = true;
    auto clipped = m.range_statistics(s0.to_timeline(1500), s0.to_timeline(3500), o);
    ASSERT_FALSE(clipped.empty());
    EXPECT_EQ(clipped[0].name, "outer");
    EXPECT_EQ(clipped[0].total_ns, 500 + 500);  // [1500,2000] + [3000,3500]
    o = {};
    o.filter = "INN";
    auto f = m.range_statistics(kTimeMin, kTimeMax, o);
    ASSERT_EQ(f.size(), 1);
    EXPECT_EQ(f[0].name, "inner");
}

// model: range statistics equal a per-zone computation by name text
TEST(Model, RangeStatisticsEqualAPerZoneComputationByNameText) {
    // Many names (runtime names and source-location names, texts shared between ids and with a fiber track),
    // fiber slices, durations from 0 to 2^30 ns: the result must match accumulating each visible zone under
    // zone_name() directly, histogram included.
    Builder b = preamble(1);
    std::mt19937_64 rng(11);
    for (uint32_t k = 0; k < 60; ++k) {
        b.str(10 + k, "n" + std::to_string(k));
        b.loc(10 + k, 10 + k, 0, 0, k);
    }
    b.str(70, "n5");   // a second id of one text
    b.str(71, "fib");  // the fiber track's name
    b.track(300, P::TrackKind::Fiber, "fib", 0, 1);
    uint64_t t = 10000;
    for (int i = 0; i < 4000; ++i) {
        const uint64_t d = uint64_t(1) << (rng() % 31), dur = i % 97 == 0 ? 0 : d + rng() % d;
        const uint32_t k = uint32_t(rng() % 60);
        const int how = int(rng() % 4);
        uint32_t loc = 10 + k, name = 0;  // named by its source location
        if (how == 0) {
            loc = 1;  // a runtime name
            name = 10 + k;
        } else if (how == 1 && k < 6) {
            name = 70 + k % 2;  // "n5" under its second id, or the fiber track's name
        }
        b.zone_msg(100, 0, loc, name, t, t + dur);
        if (i % 3 == 0) {
            b.begin_events(200);
            b.fiber_slice(300, 0, t, t + dur / 2);
            b.end_events();
        }
        t += dur + 1 + rng() % 1000;
    }
    TraceModel m;
    ingest(m, b);
    auto reference = [&](int64_t t0, int64_t t1, const StatsOptions& o) {
        std::map<std::string, NameStats> ref;
        for (const auto& tp : m.tracks()) {
            const Stream& s = m.stream(tp->stream);
            const int64_t l0 = s.to_local(t0), l1 = s.to_local(t1);
            auto lane = [&](const ZoneLane& l) {
                l.for_each_visible(l0, l1, [&](const Zone& z) {
                    if ((z.flags & zflags::FiberSlice) && !o.include_fiber_slices) return;
                    if (o.contained_only && (z.begin < l0 || z.end > l1)) return;
                    const int64_t d = std::max<int64_t>(
                        o.clip ? sat_sub(std::min(z.end, l1), std::max(z.begin, l0)) : z.duration(), 0);
                    NameStats& r = ref[std::string(m.zone_name(z))];
                    ++r.count;
                    r.total_ns = sat_add(r.total_ns, d);
                    r.min_ns = std::min(r.min_ns, d);
                    r.max_ns = std::max(r.max_ns, d);
                    r.hist.add(d);
                });
            };
            for (const ZoneLane& l : tp->lanes()) lane(l);
            for (const ZoneLane& l : tp->overflow_lanes()) lane(l);
        }
        return ref;
    };
    const Stream& s0 = m.stream(0);
    const int64_t mid0 = s0.to_timeline(int64_t(t / 3)), mid1 = s0.to_timeline(int64_t(t / 2));
    uint64_t fib_count[2] = {0, 0};
    for (int variant = 0; variant < 4; ++variant) {
        StatsOptions o;
        o.include_fiber_slices = variant >= 1;
        o.clip = variant == 2;
        o.contained_only = variant == 3;
        const int64_t t0 = variant >= 2 ? mid0 : kTimeMin, t1 = variant >= 2 ? mid1 : kTimeMax;
        const auto got = m.range_statistics(t0, t1, o);
        const auto ref = reference(t0, t1, o);
        SCOPED_TRACE(::testing::Message() << "variant " << variant);
        EXPECT_EQ(got.size(), ref.size());
        EXPECT_GT(got.size(), 50);
        if (variant < 2 && ref.count("fib")) fib_count[variant] = ref.at("fib").count;
        for (const NameStats& st : got) {
            SCOPED_TRACE(::testing::Message() << "name " << st.name);
            auto it = ref.find(st.name);
            ASSERT_NE(it, ref.end());
            EXPECT_EQ(st.count, it->second.count);
            EXPECT_EQ(st.total_ns, it->second.total_ns);
            EXPECT_EQ(st.min_ns, it->second.min_ns);
            EXPECT_EQ(st.max_ns, it->second.max_ns);
            EXPECT_EQ(st.hist, it->second.hist);
        }
    }
    EXPECT_GT(fib_count[1], fib_count[0] + 1000);  // the fiber slices, merged with the zones named "fib"
}

// model: counters, messages, frames, dropped, tiers, track end
TEST(Model, CountersMessagesFramesDroppedTiersTrackEnd) {
    Builder b = preamble();
    b.str(20, "queue");
    b.str(21, "camera");
    b.begin_events(100);
    for (int i = 0; i < 10000; ++i) b.counter(20, 1000 + uint64_t(i) * 10, double((i * 37) % 101));
    b.message(5000, "hello log", 0xff0000, 2);
    b.frame(21, 1000);
    b.frame(21, 2000);
    b.end_events();
    b.dropped(100, 55, 3000, 4000);
    b.tier(100, 1, 1, 100, 900, 5);
    b.track_end(100, 200000);
    TraceModel m;
    ingest(m, b);
    const Stream& s = m.stream(0);
    ASSERT_EQ(s.counters().size(), 1);
    const CounterSeries& c = s.counters()[0];
    EXPECT_EQ(c.samples().size(), 10000);
    EXPECT_EQ(c.min_value(), 0);
    EXPECT_EQ(c.max_value(), 100);
    // LOD vs brute force: every bucket's min/max equals the exact min/max of its samples.
    std::vector<CounterSample> all;
    for (const auto& blk : c.samples().blocks()) all.insert(all.end(), blk.begin(), blk.end());
    for (int64_t bucket : {7, 100, 640, 5000, 100000}) {
        uint64_t total = 0;
        c.for_each_lod(1000, 1000 + 10000 * 10, bucket,
                       [&](int64_t tf, int64_t tt, double mn, double mx, double, double, uint64_t n) {
                           double emn = 1e300, emx = -1e300;
                           uint64_t cnt = 0;
                           for (const auto& smp : all)
                               if (smp.t >= tf && smp.t <= tt) {
                                   emn = std::min(emn, smp.v);
                                   emx = std::max(emx, smp.v);
                                   ++cnt;
                               }
                           EXPECT_EQ(cnt, n);
                           EXPECT_EQ(mn, emn);
                           EXPECT_EQ(mx, emx);
                           total += n;
                       });
        EXPECT_EQ(total, 10000);
    }
    ASSERT_EQ(s.messages().size(), 1);
    EXPECT_EQ(m.message_text(0, s.messages()[0]), "hello log");
    ASSERT_EQ(s.frame_sets().size(), 1);
    EXPECT_EQ(m.str(s.frame_sets()[0].name), "camera");
    EXPECT_EQ(s.frame_sets()[0].marks.size(), 2);
    const Track& t = T(m, 100);
    ASSERT_EQ(t.dropped().size(), 1);
    EXPECT_EQ(t.dropped()[0].count, 55);
    EXPECT_EQ(s.dropped_count(), 55);
    ASSERT_EQ(t.tier_coverage().size(), 1);
    EXPECT_EQ(t.tier_coverage()[0].min_level, 1);
    EXPECT_EQ(t.t_end, 200000);
}

namespace {
// A slow thread (track 100: one zone per ms) and a busy fiber (track 200: one zone per us, with args) over 200 ms.
constexpr uint64_t kEvenBase = 1000000, kEvenSpan = 200000000;
Builder even_span_trace(uint8_t thread_level, uint8_t fiber_level, uint64_t base = kEvenBase) {
    Builder b = preamble();
    b.track(200, P::TrackKind::Fiber, "busy", 0);
    for (uint64_t t = base; t < base + kEvenSpan; t += 1000000) {
        b.begin_events(200);
        for (uint64_t k = 0; k < 1000; ++k)
            b.zone(fiber_level, 0, 3, 0, t + k * 1000, t + k * 1000 + 500, {}, {TestArg::I(4, int64_t(k))});
        b.end_events();
        b.begin_events(100);
        b.zone(thread_level, 0, 1, 0, t + 100, t + 900);
        b.end_events();
    }
    return b;
}
int64_t first_begin(const Track& t) { return t.lanes()[0].empty() ? kTimeMax : t.lanes()[0].first_begin(); }
}  // namespace

// Memory budget eviction keeps the same time span on every track. Evicting the oldest block of every lane (as
// before) kept the slow thread's only block - all 200 ms - while the busy fiber was cut down to its newest block
// (16 ms): the viewer showed 350 s of one thread and seconds of a fiber. Eviction now moves one horizon over all
// tracks.
TEST(Model, MemoryBudgetEvictionKeepsTheSameTimeSpanSameLevels) {
    TraceModel m;
    ingest(m, even_span_trace(1, 1));
    const Track& slow = T(m, 100);
    const Track& busy = T(m, 200);
    const size_t before = m.memory_usage();
    m.evict_to(before / 2);
    EXPECT_LE(m.memory_usage(), before / 2);
    EXPECT_GT(m.memory_usage(), before / 3);  // paced: not much more than needed
    // Half of the memory is the fiber's older half (or so): both tracks start at about the same time.
    const int64_t fs = first_begin(slow), fb = first_begin(busy);
    EXPECT_GT(fb, int64_t(kEvenBase + kEvenSpan / 4));
    EXPECT_LT(fb, int64_t(kEvenBase + kEvenSpan * 3 / 4));
    EXPECT_LE(std::abs(fs - fb), 1000000);
    // The horizons are common: the same on both tracks and the stream; the older part holds Important+ only.
    EXPECT_EQ(m.evicted_low_before(slow), m.evicted_low_before(busy));
    EXPECT_EQ(m.evicted_before(slow), m.evicted_before(busy));
    EXPECT_EQ(m.stream(0).evicted_before(), m.evicted_before(busy));
    EXPECT_EQ(m.stream(0).evicted_low_before(), m.evicted_low_before(busy));
    EXPECT_GE(m.evicted_low_before(busy), m.evicted_before(busy));
    EXPECT_EQ(m.evicted_low_level(busy), P::kLevelImportant);
    // Nothing that ended at or after the low horizon was evicted.
    EXPECT_GE(busy.lanes()[0].size(), size_t((kEvenBase + kEvenSpan - m.evicted_low_before(busy)) / 1000));
}

// Below the threshold first, but only in the older half.
TEST(Model, MemoryBudgetEvictionKeepsTheSameTimeSpanBelowTheThresholdFirst) {
    TraceModel m;
    ingest(m, even_span_trace(P::kLevelImportant, 1));
    const Track& slow = T(m, 100);
    const Track& busy = T(m, 200);
    const int64_t end = int64_t(kEvenBase + kEvenSpan);
    // A little: Normal zones of the oldest part go, the Important thread is complete.
    m.evict_to(m.memory_usage() - (1u << 20));
    EXPECT_EQ(slow.zone_count(), kEvenSpan / 1000000);
    EXPECT_LT(busy.zone_count(), kEvenSpan / 1000);
    EXPECT_EQ(m.evicted_before(busy), kTimeMin);
    EXPECT_GT(m.evicted_low_before(busy), int64_t(kEvenBase));
    // Much more: the thread loses its oldest part too, and the fiber keeps at least the newer half of the span
    // the thread keeps (it used to lose everything but its newest block first).
    m.evict_to(m.memory_usage() / 8);
    const int64_t fs = first_begin(slow), fb = first_begin(busy);
    EXPECT_GT(fs, int64_t(kEvenBase));
    EXPECT_LE(fb - fs, (end - fs) / 2 + 1000000);
    EXPECT_GT(m.evicted_before(busy), int64_t(kEvenBase));
    EXPECT_LE(m.evicted_low_before(busy) - m.evicted_before(busy), (end - m.evicted_before(busy)) / 2 + 1000000);
}

TEST(Model, MemoryBudgetEvictionKeepsTheLastKeepRecentNs) {
    TraceModel m;
    ingest(m, even_span_trace(1, 1));
    const Track& slow = T(m, 100);
    const Track& busy = T(m, 200);
    const int64_t hi = m.stream(0).last_ns(), keep = 20000000;
    m.evict_to(0, keep);
    // Everything that ended before the limit went, everything after it stayed, on both tracks.
    EXPECT_EQ(m.evicted_before(busy), hi - keep);
    EXPECT_EQ(m.evicted_before(slow), hi - keep);
    for (const Track* t : {&slow, &busy}) {
        ASSERT_FALSE(t->lanes()[0].empty());
        EXPECT_GE(t->lanes()[0].blocks().front().z.front().end, hi - keep);
    }
    EXPECT_EQ(busy.zone_count(), 20001);  // 20 ms, plus the zone ending exactly at the limit
    EXPECT_EQ(slow.zone_count(), 20);
    // Without a span to keep, everything that ended goes.
    m.evict_to(0);
    EXPECT_EQ(m.total_zones(), 0);
}

// Eviction derives its horizons from the data on every call: a stream moved on the timeline between evictions.
TEST(Model, EvictionHorizonsFollowAStreamMovedOnTheTimeline) {
    // The horizons used to be kept in timeline time: moved earlier by more than the span still held, a stream
    // stalled eviction (the horizon was past the end); moved by about half of it, the last 20 ms went too.
    for (int64_t shift : {int64_t(-150000000), int64_t(-60000000), int64_t(80000000)}) {
        SCOPED_TRACE(::testing::Message() << "shift = " << shift);
        TraceModel m;
        ingest(m, even_span_trace(1, 1));
        const Track& busy = T(m, 200);
        const int64_t keep = 20000000, hi = m.stream(0).last_ns();
        m.evict_to(m.memory_usage() / 2, keep);
        m.set_user_offset(0, shift);
        const size_t before = m.memory_usage();
        m.evict_to(before / 2, keep);
        EXPECT_LE(m.memory_usage(), before / 2);
        ASSERT_FALSE(busy.lanes()[0].empty());
        EXPECT_EQ(busy.lanes()[0].last_end(), hi);  // the newest data stays
        EXPECT_GE(busy.zone_count(), keep / 1000);  // and the last 20 ms
    }
}

// Eviction derives its horizons from the data on every call: a zone that began long before the data.
TEST(Model, EvictionHorizonsIgnoreAZoneThatBeganLongBeforeTheData) {
    // A thread's zone spanning a month before the data (attached to a long-running process): the span from its
    // begin used to drive the pacing (dozens of empty steps, then half of the low-level data in one).
    constexpr uint64_t kMonth = 2592000000000000ull;
    Builder b = even_span_trace(1, 1, kMonth);
    b.begin_events(300);
    b.zone(2, 0, 1, 0, 1000, kMonth + kEvenSpan);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const size_t before = m.memory_usage();
    m.evict_to(before / 10 * 9, 20000000);
    EXPECT_LE(m.memory_usage(), before / 10 * 9);
    EXPECT_GE(T(m, 200).zone_count(), kEvenSpan / 1000 * 3 / 4);  // about a tenth went, not half
    EXPECT_EQ(T(m, 300).zone_count(), 1);
}

// model: eviction never removes a zone that ended at or after its horizon
TEST(Model, EvictionNeverRemovesAZoneThatEndedAtOrAfterItsHorizon) {
    // Random nesting (long zones over many short ones), levels and cross-context zones, fed in close order in
    // batches with an eviction after each: every zone that ended at or after the track's horizon (below the threshold
    // level: the low horizon) must still be held.
    struct Z {
        uint64_t track;
        uint16_t depth;
        uint8_t level;
        uint16_t flags;
        int64_t begin, end;
    };
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        SCOPED_TRACE(::testing::Message() << "seed = " << seed);
        std::mt19937_64 rng(seed);
        auto rnd = [&](int64_t lo, int64_t hi) { return std::uniform_int_distribution<int64_t>(lo, hi)(rng); };
        std::vector<Z> all;
        constexpr int64_t kBase = 1000000, kEnd = kBase + 400000000;
        // Children of [b, e] at depth d: back-to-back with gaps, inside the parent.
        auto children = [&](auto&& self, uint64_t track, uint16_t d, int64_t b, int64_t e) -> void {
            if (d > 4 || e - b < 4) return;
            int64_t t = b + rnd(0, (e - b) / 4);
            while (t < e - 1) {
                const int64_t len = std::min<int64_t>(e - t - 1, rnd(1, std::max<int64_t>(1, (e - b) / rnd(2, 6))));
                if (len < 1) break;
                all.push_back(Z{track, d, uint8_t(rnd(0, 3)), 0, t, t + len});
                self(self, track, uint16_t(d + 1), t, t + len);
                t += len + rnd(0, std::max<int64_t>(1, len / 2));
            }
        };
        for (uint64_t track : {100, 200}) {
            int64_t t = kBase;
            while (t < kEnd) {
                const int64_t len = rnd(0, 9) == 0 ? rnd(20000000, 150000000) : rnd(10000, 2000000);
                all.push_back(Z{track, 0, uint8_t(rnd(0, 3)), 0, t, t + len});
                children(children, track, 1, t, t + len);
                t += len + rnd(0, 2000000);
            }
        }
        // Overlapping cross-context zones (overflow rows), some long.
        for (int i = 0; i < 2000; ++i) {
            const int64_t b = rnd(kBase, kEnd);
            const int64_t len = rnd(0, 19) == 0 ? rnd(10000000, 100000000) : rnd(1000, 3000000);
            all.push_back(Z{100, uint16_t(rnd(0, 2)), uint8_t(rnd(0, 3)), P::flags::CrossContext, b, b + len});
        }
        // Close order: by end, the inner zone first.
        std::sort(all.begin(), all.end(),
                  [](const Z& a, const Z& b) { return a.end != b.end ? a.end < b.end : a.depth > b.depth; });

        TraceModel m;
        const SourceId src = m.add_manual_source("test");
        {
            Builder b = preamble();
            m.feed(src, 0, b.out.data(), b.out.size());
        }
        auto held = [&](const Z& z) {
            const Track* t = m.find_track(0, z.track);
            if (!t) return false;
            auto in = [&](const ZoneLane& l) {
                for (ZoneLane::Pos p = l.lower_bound_begin(z.begin); l.valid(p) && l.at(p).begin == z.begin; l.next(p))
                    if (l.at(p).end == z.end && l.at(p).depth == z.depth) return true;
                return false;
            };
            if (z.depth < t->lanes().size() && in(t->lanes()[z.depth])) return true;
            for (const ZoneLane& l : t->overflow_lanes())
                if (in(l)) return true;
            return false;
        };
        size_t fed = 0, missing = 0, evictions = 0;
        std::vector<size_t> watch;  // fed zones that must still be held (the horizons only move forward)
        while (fed < all.size()) {
            const size_t n = std::min<size_t>(all.size() - fed, size_t(rnd(100, 2000)));
            Builder b;
            for (size_t i = fed; i < fed + n; ++i) {
                const Z& z = all[i];
                b.zone_msg(z.track, z.depth, 1, 0, uint64_t(z.begin), uint64_t(z.end), z.flags, z.level);
            }
            m.feed(src, 0, b.out.data(), b.out.size());
            m.ingest_all();
            for (size_t i = fed; i < fed + n; ++i) watch.push_back(i);
            fed += n;
            const int64_t keep = std::array<int64_t, 3>{0, 5000000, 30000000}[size_t(rnd(0, 2))];
            m.evict_to(size_t(double(m.memory_usage()) * double(rnd(50, 95)) / 100), keep);
            ++evictions;
            size_t w = 0;
            for (size_t i : watch) {
                const Z& z = all[i];
                const Track& t = *m.find_track(0, z.track);  // (fed in the preamble)
                const bool must = z.end >= m.evicted_before(t) &&
                                  (z.level >= m.evicted_low_level(t) || z.end >= m.evicted_low_before(t));
                if (!must) continue;
                if (held(z)) {
                    watch[w++] = i;
                    continue;
                }
                if (++missing <= 5) {
                    SCOPED_TRACE(::testing::Message() << "evictions = " << evictions);
                    SCOPED_TRACE(::testing::Message() << "z.track = " << z.track);
                    SCOPED_TRACE(::testing::Message() << "z.depth = " << z.depth);
                    SCOPED_TRACE(::testing::Message() << "int(z.level) = " << int(z.level));
                    SCOPED_TRACE(::testing::Message() << "z.flags = " << z.flags);
                    SCOPED_TRACE(::testing::Message() << "z.begin = " << z.begin);
                    SCOPED_TRACE(::testing::Message() << "z.end = " << z.end);
                    SCOPED_TRACE(::testing::Message() << "m.evicted_before(t) = " << m.evicted_before(t));
                    SCOPED_TRACE(::testing::Message() << "m.evicted_low_before(t) = " << m.evicted_low_before(t));
                    SCOPED_TRACE(::testing::Message()
                                 << "int(m.evicted_low_level(t)) = " << int(m.evicted_low_level(t)));
                    ADD_FAILURE() << "a zone that ended after the horizon was evicted";
                }
            }
            watch.resize(w);
        }
        SCOPED_TRACE(::testing::Message() << "all.size() = " << all.size());
        SCOPED_TRACE(::testing::Message() << "evictions = " << evictions);
        m.end_manual_source(src);
        EXPECT_EQ(missing, 0);
    }
}

// model: eviction frees payload memory pinned by a slow track's retained zones
TEST(Model, EvictionFreesPayloadMemoryPinnedByASlowTracksRetainedZones) {
    // A fast track of Detail zones with large args interleaved with a slow track that records one small-arg Critical
    // zone now and then (about one per payload page). The slow zones outlive the fast ones (the low-level horizon
    // runs ahead) and must not keep the fast track's evicted payloads alive (seen in the viewer: 10.7 GiB held under
    // a 1 GiB budget).
    Builder b = preamble();
    const int kFast = int(ZoneLane::kBlockZones) * 4, kEvery = 200;
    for (int i = 0; i < kFast; i += kEvery) {
        b.begin_events(100);
        for (int k = i; k < i + kEvery; ++k)
            b.zone(0, 0, 3, 0, 1000 + uint64_t(k) * 100, 1000 + uint64_t(k) * 100 + 50, {},
                   {TestArg::S(4, std::string(1000, char('a' + k % 26)))});
        b.end_events();
        b.begin_events(200);
        b.zone(3, 0, 1, 0, 1000 + uint64_t(i) * 100 + 60, 1000 + uint64_t(i) * 100 + 70, {}, {TestArg::I(4, i)});
        b.end_events();
    }
    const size_t kSlow = size_t(kFast + kEvery - 1) / kEvery;
    // Every retained zone still has its own args (payloads moved by the compaction are rewritten in place).
    auto check_args = [&](const TraceModel& m, bool slow_complete) {
        const Track& slow = T(m, 200);
        if (slow_complete) {
            SVKT_THROW_ON_FAILURE(EXPECT_EQ(slow.lanes()[0].size(), kSlow));
        }
        for (const Zone& z : lane_zones(slow.lanes()[0])) {
            const Payload p = m.payload(slow.stream, z.payload);
            SVKT_THROW_ON_FAILURE(EXPECT_EQ(p.args.size(), 1));
            EXPECT_EQ(p.args[0].i, (int64_t(z.begin) - 1060) / 100);
        }
        const Track& fast = T(m, 100);
        for (const Zone& z : lane_zones(fast.lanes()[0])) {
            const Payload p = m.payload(fast.stream, z.payload);
            SVKT_THROW_ON_FAILURE(EXPECT_EQ(p.args.size(), 1));
            const auto i = (int64_t(z.begin) - 1000) / 100;
            SVKT_THROW_ON_FAILURE(EXPECT_EQ(p.args[0].s.size(), 1000));
            EXPECT_EQ(p.args[0].s[999], char('a' + i % 26));
        }
    };
    {
        // Part of the history has to go, below the threshold only (the Critical slow zones all stay): the steps are
        // paced by the memory actually freed, payload pages included, so no more than about what is needed goes.
        TraceModel m;
        ingest(m, b);
        const size_t before = m.memory_usage();
        ASSERT_GT(before, size_t(kFast) * 1000);
        m.evict_to(before - (20u << 20));
        EXPECT_LE(m.memory_usage(), before - (20u << 20));
        EXPECT_GE(T(m, 100).zone_count(), 2 * ZoneLane::kBlockZones);
        EXPECT_GT(m.evicted_low_before(T(m, 100)), kTimeMin);
        EXPECT_EQ(m.evicted_before(T(m, 100)), kTimeMin);
        check_args(m, true);
    }
    TraceModel m;
    ingest(m, b);
    const size_t before = m.memory_usage();
    m.evict_to(before / 4);
    const size_t after = m.memory_usage();
    SVKT_NOTE("before " << (before >> 20) << " MiB, after " << (after >> 20) << " MiB");
    EXPECT_LE(after, before / 4);
    // Not much more than needed went: the newer half or so of the slow track is still there.
    SVKT_NOTE("slow zones left: " << T(m, 200).zone_count() << " of " << kSlow);
    EXPECT_GT(T(m, 200).zone_count(), kSlow / 4);
    EXPECT_GT(after, before / 8);
    check_args(m, false);
}

// Alignment rules (same domain, realtime agreement, files, foreign domains).
// Same clock domain as the consumer -> offset 0.
TEST(Model, AlignmentSameClockDomainAsTheConsumer) {
    const std::string& local = local_clock_domain_id();
    const int64_t lrt = local_realtime_offset_ns();
    if (local.empty()) {
        GTEST_SKIP() << "unknown platform clock domain";
    }
    Builder b;
    b.hello(1, 1.0, local);
    b.clock(5000, 5000, uint64_t(5000 + lrt));
    b.zone_msg(1, 0, 0, 0, 6000, 7000);
    TraceModel m;
    ingest(m, b);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::SameDomain);
    EXPECT_EQ(m.stream(0).alignment.offset_ns, 0);
    EXPECT_FALSE(m.stream(0).alignment.approximate);
}

// Same domain id but realtime offsets disagree by > 50 ms -> realtime fallback.
TEST(Model, AlignmentSameDomainButRealtimeOffsetsDisagree) {
    const std::string& local = local_clock_domain_id();
    const int64_t lrt = local_realtime_offset_ns();
    if (local.empty()) {
        GTEST_SKIP() << "unknown platform clock domain";
    }
    Builder b;
    b.hello(1, 1.0, local);
    b.clock(5000, 5000, uint64_t(5000 + lrt + 200000000));
    TraceModel m;
    ingest(m, b);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Realtime);
    EXPECT_TRUE(m.stream(0).alignment.approximate);
    EXPECT_LT(std::llabs(m.stream(0).alignment.offset_ns - (-200000000)), 1000000);
}

// Foreign domain: realtime fallback, a second stream of that domain aligns exactly to the first.
TEST(Model, AlignmentForeignDomain) {
    const int64_t lrt = local_realtime_offset_ns();
    Builder a;
    a.hello(1, 1.0, "far-away");
    a.clock(0, 0, kReal);
    Builder c;
    c.hello(2, 1.0, "far-away");
    c.clock(0, 500, kReal + 500 + 10000000);  // realtime offset differs by 10 ms (< 50 ms)
    TraceModel m;
    ingest(m, a);
    ingest(m, c);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Realtime);
    EXPECT_LT(std::llabs(m.stream(0).alignment.offset_ns - realtime_alignment_offset(int64_t(kReal), lrt)), 1000000);
    EXPECT_EQ(m.stream(1).alignment.method, P::AlignMethod::SameDomain);
    EXPECT_EQ(m.stream(1).alignment.offset_ns, m.stream(0).alignment.offset_ns);
    EXPECT_TRUE(m.stream(1).alignment.final);
}

TEST(Model, AlignmentFileStreamAlignmentAndTimeOffsetRecordsAreApplied) {
    Builder b;
    b.hello(1, 1.0, "x");
    b.clock(0, 0, kReal);
    b.zone_msg(1, 0, 0, 0, 1000, 2000);
    b.stream_alignment(1, 5000, 40);
    b.time_offset(-300);
    TraceModel m;
    m.add_file_image(b.file_image(), "img");
    m.ingest_all();
    const Stream& s = m.stream(0);
    EXPECT_EQ(s.alignment.method, P::AlignMethod::Ping);
    EXPECT_TRUE(s.alignment.from_file);
    EXPECT_EQ(s.alignment.offset_ns, 5000);
    EXPECT_EQ(s.user_offset_ns, -300);
    EXPECT_EQ(s.to_timeline(1000), 1000 - 5000 - 300);
    EXPECT_EQ(s.to_local(s.to_timeline(1234)), 1234);
}

TEST(Model, AlignmentManualAlignmentAndReset) {
    Builder b;
    b.hello(1, 1.0, "x");
    b.clock(0, 0, kReal);
    TraceModel m;
    ingest(m, b);
    m.set_manual_alignment(0, 777);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Manual);
    m.ingest();
    EXPECT_EQ(m.stream(0).alignment.offset_ns, 777);
    m.reset_alignment(0);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Realtime);
}

// model: data before Hello goes to an anonymous stream that the Hello adopts
TEST(Model, DataBeforeHelloGoesToAnAnonymousStreamThatTheHelloAdopts) {
    Builder b;
    b.zone_msg(5, 0, 0, 0, 10, 20);
    b.hello(99, 1.0, "d", 4, "late-hello");
    TraceModel m;
    ingest(m, b);
    ASSERT_EQ(m.streams().size(), 1);
    EXPECT_EQ(m.stream(0).info.process_name, "late-hello");
    EXPECT_EQ(m.stream(0).zone_count(), 1);
}

// model: tight loops (same name closer than the dedupe tolerance) are not mistaken for duplicates
TEST(Model, TightLoopsSameNameCloserThanTheDedupeToleranceAreNotMistakenForDuplicates) {
    Builder b = preamble();
    b.begin_events(100);
    for (int i = 0; i < 1000; ++i) b.zone(0, 0, 3, 0, 1000 + uint64_t(i) * 100, 1000 + uint64_t(i) * 100 + 60);
    for (int i = 0; i < 1000; ++i) b.instant(0, 3, 0, 500000 + uint64_t(i) * 50);
    b.end_events();
    // A reconnect re-sends part of it with 20 ns mapping drift: those are duplicates.
    Builder c;
    c.hello(1, 1.0, "test-domain");
    c.clock(1000, 1000, kReal + 1000);
    c.str(3, "leaf");
    c.loc(3, 3, 0, 0, 30, 0, 0);
    c.history_begin(0);
    c.begin_events(100);
    for (int i = 500; i < 600; ++i) c.zone(0, 0, 3, 0, 1000 + uint64_t(i) * 100 + 20, 1000 + uint64_t(i) * 100 + 80);
    c.end_events();
    c.history_end();
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    EXPECT_EQ(t.lanes()[0].size(), 1000);
    EXPECT_EQ(t.instants().size(), 1000);
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 0);
    ingest(m, c);
    EXPECT_EQ(t.lanes()[0].size(), 1000);
    EXPECT_TRUE(t.overflow_lanes().empty());
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 100);
}

// Ticks newer than the latest ClockSync are held back until a sample covers them, so a change of the producer's
// tick rate (NTP-slewed CLOCK_MONOTONIC) does not displace them by (rate change x time since the last sample).
// model: events beyond the clock log wait for a covering ClockSync
TEST(Model, EventsBeyondTheClockLogWaitForACoveringClockSync) {
    // Tick clock: 2 ticks per ns (ns_per_tick 0.5) up to tick 2e9 (= 1e9 ns), then the rate changes by 5 %.
    Builder b;
    b.hello(7, 0.5, "slewed-domain");
    b.clock(0, 1000000000ull, kReal);
    b.clock(2000000000ull, 2000000000ull, kReal + 1000000000ull);
    b.str(1, "z");
    b.loc(1, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    const uint64_t tb = 3000000000ull, te = 3000002000ull;  // beyond the last sample
    b.zone_msg(100, 0, 1, 0, tb, te);
    TraceModel m;
    SourceId s = m.add_manual_source("live");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    EXPECT_EQ(m.total_zones(), 0);  // waiting: extrapolation would be off by 5 % of 0.5 s = 25 ms

    // The covering sample: from tick 2e9 the clock ran at 1.05 ns per 2 ticks (0.525 ns/tick).
    Builder c;
    const uint64_t t2 = 4000000000ull;
    const uint64_t mono2 = 2000000000ull + static_cast<uint64_t>(0.525 * double(t2 - 2000000000ull));
    c.clock(t2, mono2, kReal + mono2 - 1000000000ull);
    m.feed(s, 0, c.out.data(), c.out.size());
    m.ingest();
    ASSERT_EQ(m.total_zones(), 1);
    const Track& t = *m.tracks()[0];
    const Zone z = t.lanes()[0].blocks()[0].z[0];
    const int64_t want_b = 2000000000ll + static_cast<int64_t>(0.525 * double(tb - 2000000000ull));
    EXPECT_LE(std::llabs(z.begin - want_b), 2);  // interpolated, not extrapolated with 0.5 ns/tick
    EXPECT_LE(std::llabs((z.end - z.begin) - 1050), 2);

    // Events after the newest sample keep their arrival order and are forced out when the source ends.
    Builder d;
    d.zone_msg(100, 0, 1, 0, 5000000000ull, 5000001000ull);
    d.zone_msg(100, 0, 1, 0, 3500000000ull, 3500001000ull);  // covered, but queued behind the first
    m.feed(s, 0, d.out.data(), d.out.size());
    m.ingest();
    EXPECT_EQ(m.total_zones(), 1);
    m.end_manual_source(s);
    m.ingest_all();
    EXPECT_EQ(m.total_zones(), 3);
}

// Identity clocks (ticks are monotonic ns, e.g. the Python client) extrapolate exactly and never wait.
// model: identity-clock streams are not held back
TEST(Model, IdentityClockStreamsAreNotHeldBack) {
    Builder b = preamble();
    b.zone_msg(100, 0, 1, 0, 2000000000000ull, 2000000001000ull);  // beyond the last sample
    TraceModel m;
    SourceId s = m.add_manual_source("live");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    EXPECT_EQ(m.total_zones(), 1);
}

// PROTOCOL 5.1: an Events message without records is an empty OpenZone set.
// model: an empty Events message clears the track's open zones
TEST(Model, AnEmptyEventsMessageClearsTheTracksOpenZones) {
    Builder b = preamble();
    b.begin_events(100);
    b.open_zone(1, 0, 1, 0, 5000);
    b.open_zone(1, 1, 2, 0, 6000);
    b.end_events();
    TraceModel m;
    SourceId s = m.add_manual_source("live");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    ASSERT_EQ(T(m, 100).open_zones().size(), 2);
    Builder e;
    e.begin_events(100);
    e.end_events();
    m.feed(s, 0, e.out.data(), e.out.size());
    m.ingest();
    EXPECT_TRUE(T(m, 100).open_zones().empty());
    EXPECT_EQ(m.stream(0).malformed_count(), 0);
}

// Draining held-back Events respects the ingest budget and resumes on the next ingest() call, in order.
// model: draining deferred events is budgeted and resumes
TEST(Model, DrainingDeferredEventsIsBudgetedAndResumes) {
    Builder b;
    b.hello(9, 0.5, "slewed-domain");
    b.clock(0, 1000000000ull, kReal);
    b.clock(2000000000ull, 2000000000ull, kReal + 1000000000ull);
    b.str(1, "z");
    b.loc(1, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    for (uint64_t i = 0; i < 500; ++i)
        b.zone_msg(100, 0, 1, 0, 3000000000ull + i * 1000, 3000000000ull + i * 1000 + 500);
    TraceModel m;
    SourceId s = m.add_manual_source("live");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    EXPECT_EQ(m.total_zones(), 0);
    Builder c;
    c.clock(4000000000ull, 3000000000ull, kReal + 2000000000ull);  // covers everything (slope 0.5 ns/tick)
    m.feed(s, 0, c.out.data(), c.out.size());
    IngestStats st = m.ingest(IngestBudget{0.0, ~0ull});  // budget already used up: nothing may be drained
    EXPECT_TRUE(st.pending);
    EXPECT_LT(m.total_zones(), 500);
    m.ingest();
    ASSERT_EQ(m.total_zones(), 500);
    const auto z = lane_zones(T(m, 100).lanes()[0]);
    for (size_t i = 1; i < z.size(); ++i) EXPECT_GT(z[i].begin, z[i - 1].begin);
    EXPECT_EQ(z.front().begin, 2000000000ll + 500000000ll);  // tick 3e9: 2e9 ns + (3e9 - 2e9) * 0.5
}

// model: eviction keeps flow points whose zones are still present
TEST(Model, EvictionKeepsFlowPointsWhoseZonesAreStillPresent) {
    Builder b = preamble();
    constexpr uint64_t kBase = 10000;
    auto F = [](uint64_t k) { return P::make_flow_id(1, 100 + k); };
    const uint64_t Fs = P::make_flow_id(1, 1), Fgone = P::make_flow_id(1, 2);
    // Depth 0: 100 sparse Important zones (kept while the Detail zones below the threshold go), each with a flow.
    b.begin_events(100);
    for (uint64_t k = 0; k < 100; ++k) b.zone(2, 0, 1, 0, kBase + k * 100000, kBase + k * 100000 + 99000, {{1, F(k)}});
    b.end_events();
    // Depth 1: three blocks of dense Detail zones over the same span (evicted from the oldest on).
    const int N = int(ZoneLane::kBlockZones) * 3;
    for (int i = 0; i < N; ++i) {
        if (i % 4000 == 0) b.begin_events(100);
        b.zone(0, 1, 3, 0, kBase + uint64_t(i) * 200, kBase + uint64_t(i) * 200 + 100);
        if (i % 4000 == 3999 || i == N - 1) b.end_events();
    }
    b.begin_events(100);
    b.flow(1, Fs, kBase + 150050);    // inside depth-0 zone 1 and a depth-1 zone
    b.flow(1, Fgone, kBase + 99500);  // between depth-0 zones, inside a depth-1 zone only
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    ASSERT_EQ(t.lanes().size(), 2);
    ASSERT_EQ(t.lanes()[1].blocks().size(), 3);
    ASSERT_EQ(m.flow_chain(Fgone).size(), 1);
    EXPECT_EQ(m.flow_chain(Fgone)[0].zone.lane, 1);
    // About a third of the Detail zones' memory.
    m.evict_to(m.memory_usage() - ZoneLane::kBlockZones * sizeof(Zone));
    EXPECT_LT(t.lanes()[1].size(), size_t(N));
    EXPECT_EQ(t.lanes()[0].size(), 100);
    // The low-level horizon is far into the track, but depth 0 is complete...
    EXPECT_EQ(m.evicted_before(t), kTimeMin);
    ASSERT_GT(m.evicted_low_before(t), int64_t(kBase + 3000000));
    // ...so the flows of all retained depth-0 zones remain, and a standalone point rebinds to depth 0.
    for (uint64_t k = 0; k < 100; ++k) {
        auto c = m.flow_chain(F(k));
        ASSERT_EQ(c.size(), 1);
        EXPECT_TRUE(c[0].bound);
    }
    auto cs = m.flow_chain(Fs);
    ASSERT_EQ(cs.size(), 1);
    EXPECT_TRUE(cs[0].bound);
    EXPECT_EQ(cs[0].zone.lane, 0);
    std::vector<uint64_t> expect{Fs, F(1)};
    std::sort(expect.begin(), expect.end());
    EXPECT_EQ(m.zone_flows(ZoneRef{t.index, 0, int64_t(kBase + 100000)}), expect);
    // A point whose only zone was evicted goes with it.
    EXPECT_TRUE(m.flow_chain(Fgone).empty());
    EXPECT_EQ(m.evicted_flow_points(), 1);
}

// Eviction removes flow points one by one: chains that lose their older points, the id table and the per-track
// indices must all follow, and points arriving afterwards (reusing freed slots) must append to the chains.
// model: flow compaction keeps partly evicted chains and indices consistent
TEST(Model, FlowCompactionKeepsPartlyEvictedChainsAndIndicesConsistent) {
    Builder b = preamble();
    constexpr uint64_t kBase = 10000;
    constexpr uint64_t kN = 3 * ZoneLane::kBlockZones;
    auto F = [](uint64_t k) { return P::make_flow_id(1, 1000 + k); };  // begin on main, end on worker
    const uint64_t G = P::make_flow_id(1, 1);                          // a step on every 64th worker zone
    const uint8_t kBegin = uint8_t(P::FlowPhase::Begin), kStep = uint8_t(P::FlowPhase::Step),
                  kEnd = uint8_t(P::FlowPhase::End);
    uint64_t g_points = 0;
    auto add = [&](Builder& bb, uint64_t from, uint64_t to) {
        for (uint64_t k = from; k < to; k += 2000) {
            const uint64_t e = std::min(to, k + 2000);
            bb.begin_events(100);
            for (uint64_t i = k; i < e; ++i)
                bb.zone(1, 0, 1, 0, kBase + i * 1000, kBase + i * 1000 + 500, {{kBegin, F(i)}});
            bb.end_events();
            bb.begin_events(200);
            for (uint64_t i = k; i < e; ++i) {
                svkt::test::Flows fl{{kEnd, F(i)}};
                if (i % 64 == 0) {
                    fl.push_back({kStep, G});
                    ++g_points;
                }
                bb.zone(1, 0, 2, 0, kBase + i * 1000 + 600, kBase + i * 1000 + 900, fl);
            }
            bb.end_events();
        }
    };
    add(b, 0, kN);
    TraceModel m;
    const SourceId s = m.add_manual_source("test");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest_all();
    ASSERT_EQ(m.flow_point_count(), 2 * kN + g_points);
    ASSERT_EQ(m.flow_chain_size(G), g_points);

    auto check_consistent = [&](const char* when) {
        SCOPED_TRACE(when);
        size_t indexed = 0;
        for (uint64_t id : {100ull, 200ull}) {
            const Track& t = T(m, id);
            const auto& ix = t.flow_points();
            SVKT_THROW_ON_FAILURE(EXPECT_TRUE(ix.pending.empty()));
            for (const auto& blk : ix.blocks())
                for (const FlowIndexEntry& e : blk) {
                    const FlowPointData* p = m.flow_point(e.point);
                    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(p));
                    EXPECT_EQ(p->track, t.index);
                    EXPECT_EQ(p->t, e.t);
                    ++indexed;
                }
        }
        EXPECT_EQ(indexed, m.flow_point_count());
        // Every point is on its id's chain, once: the chain sizes add up and each chain holds only its own id.
        size_t chained = 0;
        std::vector<uint64_t> ids;
        m.for_each_flow_point([&](uint32_t, const FlowPointData& p) { ids.push_back(p.flow_id); });
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        for (uint64_t id : ids) {
            const auto c = m.flow_chain(id);
            EXPECT_EQ(c.size(), m.flow_chain_size(id));
            for (const ResolvedFlowPoint& r : c) EXPECT_EQ(r.flow_id, id);
            chained += c.size();
        }
        EXPECT_EQ(chained, m.flow_point_count());
        std::string why;
        EXPECT_TRUE(m.check_flows(&why)) << why;
    };

    m.evict_to(m.memory_usage() / 2);
    const Track& worker = T(m, 200);
    const int64_t h = m.evicted_low_before(worker);  // (level 1 is below the threshold: the low horizon moves)
    ASSERT_GT(h, int64_t(kBase));
    ASSERT_LT(h, int64_t(kBase + kN * 1000));
    ASSERT_GT(m.evicted_flow_points(), 0);
    check_consistent("after the eviction");
    // G lost its older steps only: the rest are still there, in time order.
    const auto g = m.flow_chain(G);
    ASSERT_FALSE(g.empty());
    EXPECT_LT(g.size(), g_points);
    for (size_t i = 0; i < g.size(); ++i) {
        EXPECT_GE(g[i].t_local, h);
        if (i > 0) {
            EXPECT_GT(g[i].t_local, g[i - 1].t_local);
        }
    }
    // A flow id whose points are all gone has no chain left; the newest flows are complete.
    EXPECT_EQ(m.flow_chain_size(F(0)), 0);
    EXPECT_EQ(m.flow_chain_size(F(kN - 1)), 2);

    // More data: new steps of G append behind its renumbered tail.
    const size_t g_before = g.size();
    const uint64_t g_old = g_points;
    Builder more;
    add(more, kN, kN + 4096);
    m.feed(s, 0, more.out.data(), more.out.size());
    m.ingest_all();
    check_consistent("after more data");
    const auto g2 = m.flow_chain(G);
    ASSERT_EQ(g2.size(), g_before + (g_points - g_old));
    EXPECT_EQ(g2.back().t_local, int64_t(kBase + (kN + 4096 - 64) * 1000 + 600));
    for (size_t i = 1; i < g2.size(); ++i) EXPECT_GT(g2[i].t_local, g2[i - 1].t_local);
    EXPECT_EQ(m.flow_chain_size(F(kN + 4095)), 2);

    // A second eviction over the renumbered tables.
    m.evict_to(m.memory_usage() / 2);
    check_consistent("after a second eviction");
    m.end_manual_source(s);
}

// model: eviction takes instants with everything else and frees ended tracks completely
TEST(Model, EvictionTakesInstantsWithEverythingElseAndFreesEndedTracksCompletely) {
    Builder b = preamble();
    // Track 100: 2+ blocks of Critical instants. Track 200: 3 blocks of Detail zones over the same span.
    const int NI = 4096 * 2 + 10;
    for (int i = 0; i < NI; ++i) {
        if (i % 4000 == 0) b.begin_events(100);
        b.instant(3, 1, 0, 1000 + uint64_t(i) * 600);
        if (i % 4000 == 3999 || i == NI - 1) b.end_events();
    }
    const int NZ = int(ZoneLane::kBlockZones) * 3;
    for (int i = 0; i < NZ; ++i) {
        if (i % 4000 == 0) b.begin_events(200);
        b.zone(0, 0, 3, 0, 1000 + uint64_t(i) * 100, 1000 + uint64_t(i) * 100 + 50);
        if (i % 4000 == 3999 || i == NZ - 1) b.end_events();
    }
    // Track 300: a short-lived task (one block) that ended.
    b.track(300, P::TrackKind::Fiber, "task", 0);
    b.begin_events(300);
    for (int i = 0; i < 100; ++i) b.zone(3, 0, 1, 0, 500 + uint64_t(i) * 10, 500 + uint64_t(i) * 10 + 5);
    b.end_events();
    b.track_end(300, 2000);
    TraceModel m;
    ingest(m, b);
    const Track& ti = T(m, 100);
    const Track& tz = T(m, 200);
    const Track& tf = T(m, 300);
    ASSERT_EQ(ti.instants().size(), size_t(NI));
    m.evict_to(m.memory_usage() - 1);
    // Detail zones go before the Critical instants of the same time; the ended Critical task stays.
    EXPECT_EQ(ti.instants().size(), size_t(NI));
    EXPECT_LT(tz.zone_count(), uint64_t(NZ));
    EXPECT_EQ(tf.zone_count(), 100);
    EXPECT_EQ(m.evicted_before(tz), kTimeMin);
    // Everything that ended goes, the ended task's lane tables included.
    m.evict_to(0);
    EXPECT_EQ(tf.zone_count(), 0);
    EXPECT_TRUE(tf.lanes()[0].empty());
    EXPECT_EQ(tf.lanes()[0].blocks().capacity(), 0);
    EXPECT_EQ(tz.zone_count(), 0);
    EXPECT_TRUE(ti.instants().empty());
}

// model: TierCoverage of a reconnect is not joined across the gap nor over data received live
TEST(Model, TierCoverageOfAReconnectIsNotJoinedAcrossTheGapNorOverDataReceivedLive) {
    auto connect = [](uint64_t clock_ns, uint64_t tier_a, uint64_t tier_b, uint64_t live_from, uint64_t live_to) {
        Builder b;
        b.hello(7, 1.0, "foreign");
        b.clock(clock_ns, clock_ns, kReal + clock_ns);
        b.str(1, "z");
        b.loc(1, 1);
        b.track(100, P::TrackKind::Thread, "main", 1);
        b.history_begin();
        b.tier(100, 1, 1, tier_a, tier_b, 3);
        b.history_end();
        for (uint64_t t = live_from; t < live_to; t += 1000) {
            b.clock(t, t, kReal + t);
            b.zone_msg(100, 0, 1, 0, t, t + 500, 0, 0);
        }
        return b;
    };
    TraceModel m;
    // Connection 1 at 100k: tier 1 (Normal+) covers [10k, 90k]; then full detail streamed live up to 200k.
    Builder c1 = connect(100000, 10000, 90000, 100000, 200000);
    SourceId s1 = m.add_manual_source("c1");
    m.feed(s1, 0, c1.out.data(), c1.out.size());
    m.end_manual_source(s1);
    m.ingest_all();
    // Connection 2 at 300k: its history reports tier 1 over [150k, 290k] - partly received live already.
    Builder c2 = connect(300000, 150000, 290000, 300000, 301000);
    SourceId s2 = m.add_manual_source("c2");
    m.feed(s2, 0, c2.out.data(), c2.out.size());
    m.end_manual_source(s2);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 1);
    const Track& t = T(m, 100);
    ASSERT_EQ(t.tier_coverage().size(), 2);
    std::vector<TierRange> v = t.tier_coverage();
    std::sort(v.begin(), v.end(), [](const TierRange& a, const TierRange& b) { return a.t_first < b.t_first; });
    EXPECT_EQ(v[0].t_first, 10000);
    EXPECT_EQ(v[0].t_last, 90000);
    // Clipped to after the first connection's live span (which ended with its last clock sample / data).
    EXPECT_GT(v[1].t_first, 199000);
    EXPECT_LE(v[1].t_first, 200001);
    EXPECT_EQ(v[1].t_last, 290000);
}

// model: counters and frame sets survive late definitions without splitting
TEST(Model, CountersAndFrameSetsSurviveLateDefinitionsWithoutSplitting) {
    Builder b;
    b.hello(4);
    b.clock(0, 0, kReal);
    b.str(31, "fps");
    b.str(34, "temperature");
    b.begin_events(100);
    b.frame(31, 10);            // "fps" interned and used by a frame set
    b.counter(34, 50, 0.5);     // "temperature" interned and used by a counter
    b.counter(30, 100, 1.0);    // name 30 unknown yet (its text will be "fps")
    b.counter(0, 100, 5.0, 9);  // loc 9 unknown yet
    b.end_events();
    TraceModel m;
    SourceId s = m.add_manual_source("p");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest();
    ASSERT_EQ(m.stream(0).counters().size(), 3);
    Builder d;
    d.str(30, "fps");
    d.str(32, "load");
    d.loc(9, 32);
    d.begin_events(100);
    d.counter(30, 200, 2.0);
    d.counter(0, 200, 6.0, 9);
    d.end_events();
    m.feed(s, 0, d.out.data(), d.out.size());
    m.end_manual_source(s);
    m.ingest_all();
    const Stream& st = m.stream(0);
    // Still three series (temperature, fps, load), each name resolved, each receiving its samples.
    ASSERT_EQ(st.counters().size(), 3);
    for (const CounterSeries& c : st.counters()) {
        const std::string_view n = m.str(c.name);
        if (n == "temperature") {
            EXPECT_EQ(c.samples().size(), 1);
        } else if (n == "fps") {
            EXPECT_EQ(c.samples().size(), 2);
        } else if (n == "load") {
            EXPECT_EQ(c.samples().size(), 2);
        } else {
            FAIL() << "unexpected counter name " << std::string(n);
        }
    }
}

// model: Dropped ranges are kept sorted and merged
TEST(Model, DroppedRangesAreKeptSortedAndMerged) {
    Builder b = preamble();
    b.dropped(100, 5, 3000, 4000);
    b.dropped(100, 7, 3500, 4500);  // overlaps -> merged
    b.dropped(100, 1, 10000, 11000);
    b.dropped(100, 2, 0, 0);        // both ends unknown
    b.dropped(100, 4, 2000, 2500);  // out of order
    b.dropped(100, 3, 2400, 3100);  // bridges two ranges
    b.dropped(100, 1, 0, 0);
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    EXPECT_EQ(t.dropped_count(), 23);
    EXPECT_EQ(m.stream(0).dropped_count(), 23);
    ASSERT_EQ(t.dropped().size(), 3);
    EXPECT_EQ(t.dropped()[0].t_from, kTimeMin);
    EXPECT_EQ(t.dropped()[0].t_to, kTimeMax);
    EXPECT_EQ(t.dropped()[0].count, 3);
    EXPECT_EQ(t.dropped()[1].t_from, 2000);
    EXPECT_EQ(t.dropped()[1].t_to, 4500);
    EXPECT_EQ(t.dropped()[1].count, 19);
    EXPECT_EQ(t.dropped()[2].t_from, 10000);
    EXPECT_EQ(t.dropped()[2].count, 1);
}

// model: a huge single-track history merges in budgeted steps with the same result
TEST(Model, AHugeSingleTrackHistoryMergesInBudgetedStepsWithTheSameResult) {
    Builder b = preamble();
    b.history_begin();
    const int kPerLane = 60000;
    for (int d = 0; d < 4; ++d) {
        for (int i = 0; i < kPerLane; ++i) {
            if (i % 4000 == 0) b.begin_events(100);
            const uint64_t t0 = 1000 + uint64_t(i) * 1000 + uint64_t(d) * 10;
            b.zone(1, uint16_t(d), 1, 0, t0, t0 + 900 - uint64_t(d) * 20);
            if (i % 4000 == 3999 || i == kPerLane - 1) b.end_events();
        }
    }
    b.history_end();
    TraceModel m;
    SourceId s = m.add_manual_source("p");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.end_manual_source(s);
    int calls = 0, partial = 0;
    IngestBudget tiny;
    tiny.max_ms = 0.01;
    for (; calls < 100000; ++calls) {
        IngestStats st = m.ingest(tiny);
        const uint64_t z = m.total_zones();
        if (z > 0 && z < uint64_t(4 * kPerLane)) ++partial;  // some lanes of the one track merged, others not yet
        if (!st.pending && m.sources()[0].done && z == uint64_t(4 * kPerLane)) break;
    }
    EXPECT_GT(partial, 0);
    const Track& t = T(m, 100);
    EXPECT_EQ(t.zone_count(), uint64_t(4 * kPerLane));
    for (int d = 0; d < 4; ++d) EXPECT_EQ(t.lanes()[size_t(d)].size(), size_t(kPerLane));
}

// clock: same-domain test does not overflow on extreme realtime offsets
TEST(Model, ClockSameDomainTestDoesNotOverflowOnExtremeRealtimeOffsets) {
    EXPECT_FALSE(same_clock_domain("d", kTimeMax, "d", kTimeMin));
    EXPECT_FALSE(same_clock_domain("d", kTimeMin, "d", kTimeMax));
    EXPECT_TRUE(same_clock_domain("d", 5, "d", 7));
    EXPECT_EQ(realtime_alignment_offset(kTimeMin, kTimeMax), kTimeMax);
}
