// Round 3 regressions: empty strings, flow point dedupe, flow binding to overflow rows, NaN counters, bounded flow
// chains, O(streams) totals.
#include "builder.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/export.hpp>
#include <svkt/reader/model.hpp>

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

Builder r3_preamble(uint64_t instance = 1) {
    Builder b;
    b.hello(instance, 1.0, "r3-domain");
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    b.str(1, "stage");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.track(200, P::TrackKind::Thread, "other", 2);
    return b;
}

// Feeds b into the model through one (open) manual source, so later batches continue the same stream.
SourceId r3_ingest(TraceModel& m, const Builder& b, SourceId s = kNone) {
    if (s == kNone) s = m.add_manual_source("r3");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest_all();
    return s;
}

const Track& r3_track(const TraceModel& m, uint64_t id) {
    const Track* t = m.find_track(0, id);
    SVKT_THROW_ON_FAILURE(EXPECT_NE(t, nullptr));
    return *t;
}

}  // namespace

// r3: a StringDef with empty text is the empty string, not a placeholder
TEST(ModelR3, R3AStringDefWithEmptyTextIsTheEmptyStringNotAPlaceholder) {
    Builder b = r3_preamble();
    b.str(5, "");
    b.str(6, "cnt");
    b.begin_events(100);
    b.zone(1, 0, 1, 5, 1000, 2000, {}, {TestArg::I(5, 1), TestArg::I(6, 2)});  // runtime name "" and arg key ""
    b.counter(5, 1500, 2.0);
    b.end_events();
    TraceModel m;
    r3_ingest(m, b);
    const Track& t = r3_track(m, 100);
    ASSERT_EQ(t.lanes().size(), 1);
    const Zone& z = t.lanes()[0].blocks()[0].z[0];
    EXPECT_TRUE(m.zone_name(z).empty());
    Payload p = m.payload(t.stream, z.payload);
    ASSERT_EQ(p.args.size(), 2);
    EXPECT_TRUE(p.args[0].key.empty());
    EXPECT_EQ(p.args[1].key, "cnt");
    ASSERT_EQ(m.stream(0).counters().size(), 1);
    EXPECT_TRUE(m.str(m.stream(0).counters()[0].name).empty());

    // The model's own save writes StringDef "" for it: the round trip keeps the empty key / name.
    const svkt::test::TempPath tmp_path("test_reader_r3_empty_string.svkt");
    const std::string& path = tmp_path.str();
    std::string err;
    ASSERT_TRUE(save_svkt(m, path, &err));
    TraceModel m2;
    ASSERT_TRUE(m2.load_file(path, &err));
    const Track& t2 = r3_track(m2, 100);
    ASSERT_EQ(t2.lanes().size(), 1);
    const Zone& z2 = t2.lanes()[0].blocks()[0].z[0];
    EXPECT_TRUE(m2.zone_name(z2).empty());
    Payload p2 = m2.payload(t2.stream, z2.payload);
    ASSERT_EQ(p2.args.size(), 2);
    EXPECT_TRUE(p2.args[0].key.empty());
    ASSERT_EQ(m2.stream(0).counters().size(), 1);
    EXPECT_TRUE(m2.str(m2.stream(0).counters()[0].name).empty());
}

// r3: distinct flow points closer than the dedupe tolerance are all kept; re-sent copies are not
TEST(ModelR3, R3DistinctFlowPointsCloserThanTheDedupeToleranceAreAllKeptReSentCopiesAreNot) {
    const uint64_t F = P::make_flow_id(1, 7), G = P::make_flow_id(1, 8);
    Builder b = r3_preamble();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 500, 600, {{1, F}});
    // A tight loop: 1000 back-to-back 'stage' zones, ~150 ns each, each carrying a step of the same flow.
    for (uint64_t i = 0; i < 1000; ++i) b.zone(1, 0, 1, 0, 1000 + i * 150, 1000 + i * 150 + 100, {{2, F}});
    // Standalone points of another flow, 100 ns apart.
    for (uint64_t i = 0; i < 10; ++i) b.flow(2, G, 500000 + i * 100);
    b.end_events();
    TraceModel m;
    const SourceId src = r3_ingest(m, b);
    EXPECT_EQ(r3_track(m, 100).zone_count(), 1001);
    EXPECT_EQ(m.flow_chain_size(F), 1001);
    EXPECT_EQ(m.flow_chain(F).size(), 1001);
    EXPECT_EQ(m.flow_chain_size(G), 10);

    // Re-sent copies (history after a reconnect, mapped 300 ns later / exactly / 40 ns earlier) are still dropped.
    // Re-sent data always follows a HistoryBegin (connect history, snapshot file), which starts a new ingest epoch:
    // points of one epoch are never tolerance copies of each other (see test_model_r5.cpp).
    Builder r;
    r.history_begin(0);
    r.begin_events(100);
    r.zone(1, 0, 1, 0, 1000 + 30, 1100 + 30, {{2, F}});  // zone duplicate within tolerance (overlaps the original)
    r.zone(1, 0, 1, 0, 1150, 1250, {{2, F}});            // exact copy
    r.flow(2, G, 500000);                                // exact copy
    r.flow(2, G, 500100 - 40);                           // late copy within tolerance
    r.end_events();
    r.history_end();
    r3_ingest(m, r, src);
    EXPECT_EQ(r3_track(m, 100).zone_count(), 1001);
    EXPECT_EQ(m.flow_chain_size(F), 1001);
    EXPECT_EQ(m.flow_chain_size(G), 10);
}

// r3: standalone flows bind to zones in overflow rows (PROTOCOL 5.4)
TEST(ModelR3, R3StandaloneFlowsBindToZonesInOverflowRowsPROTOCOL54) {
    const uint64_t F = P::make_flow_id(1, 9), H = P::make_flow_id(1, 10);
    Builder b = r3_preamble();
    b.begin_events(100);
    b.flow(2, F, 2000, 0);                                           // explicit depth 0, inside A
    b.flow(3, H, 3000);                                              // innermost, inside A
    b.zone(1, 0, 1, 0, 1000, 5000, {}, {}, P::flags::CrossContext);  // A: ended on another thread -> overflow row
    b.end_events();
    TraceModel m;
    const SourceId src = r3_ingest(m, b);
    const Track& t = r3_track(m, 100);
    ASSERT_TRUE(t.lanes().empty());
    ASSERT_EQ(t.overflow_lanes().size(), 1);
    for (uint64_t id : {F, H}) {
        const auto chain = m.flow_chain(id);
        ASSERT_EQ(chain.size(), 1);
        EXPECT_TRUE(chain[0].bound);
        EXPECT_EQ(chain[0].zone.lane, -1);
        EXPECT_EQ(chain[0].zone.begin, 1000);
    }
    // A deeper zone in the depth lanes still wins for innermost binding.
    Builder c;
    c.begin_events(100);
    c.zone(1, 1, 1, 0, 2500, 3500);
    c.end_events();
    r3_ingest(m, c, src);
    const auto chain = m.flow_chain(H);
    ASSERT_EQ(chain.size(), 1);
    EXPECT_EQ(chain[0].zone.lane, 1);
    EXPECT_EQ(chain[0].zone.begin, 2500);
}

// r3: NaN counter samples do not hide the series range
TEST(ModelR3, R3NaNCounterSamplesDoNotHideTheSeriesRange) {
    Builder b = r3_preamble();
    b.str(7, "nan_first");
    b.begin_events(100);
    b.counter(7, 1000, std::numeric_limits<double>::quiet_NaN());
    for (int i = 0; i < 300; ++i) b.counter(7, 2000 + uint64_t(i) * 10, double(i % 100));
    b.counter(7, 9000, std::numeric_limits<double>::quiet_NaN());
    b.end_events();
    TraceModel m;
    r3_ingest(m, b);
    ASSERT_EQ(m.stream(0).counters().size(), 1);
    const CounterSeries& c = m.stream(0).counters()[0];
    EXPECT_EQ(c.min_value(), 0.0);
    EXPECT_EQ(c.max_value(), 99.0);
    int buckets = 0;
    c.for_each_lod(kTimeMin, kTimeMax, 1000000, [&](int64_t, int64_t, double mn, double mx, double, double, uint64_t) {
        ++buckets;
        EXPECT_EQ(mn, 0.0);
        EXPECT_EQ(mx, 99.0);
    });
    EXPECT_EQ(buckets, 1);
}

// r3: bounded flow_chain returns the first points of the full order
TEST(ModelR3, R3BoundedFlowChainReturnsTheFirstPointsOfTheFullOrder) {
    const uint64_t F = P::make_flow_id(1, 11);
    Builder b = r3_preamble();
    b.begin_events(100);
    // Mixed phases and times, appended out of chain order.
    for (uint64_t i = 0; i < 500; ++i) b.flow(uint8_t(1 + (i * 7) % 3), F, 1000000 - i * 1000);
    b.end_events();
    TraceModel m;
    r3_ingest(m, b);
    const auto full = m.flow_chain(F);
    ASSERT_EQ(full.size(), 500);
    for (size_t n : {size_t(0), size_t(1), size_t(37), size_t(499), size_t(500), size_t(1000)}) {
        const auto part = m.flow_chain(F, n);
        ASSERT_EQ(part.size(), std::min<size_t>(n, 500));
        for (size_t i = 0; i < part.size(); ++i) {
            EXPECT_EQ(part[i].point, full[i].point);
            EXPECT_EQ(part[i].t_timeline, full[i].t_timeline);
        }
    }
    EXPECT_EQ(m.flow_chain_size(F), 500);
    EXPECT_EQ(m.flow_chain_size(F + 1), 0);
}

// r3: total_zones matches the per-track counts
TEST(ModelR3, R3TotalZonesMatchesThePerTrackCounts) {
    Builder b = r3_preamble();
    for (uint64_t i = 0; i < 50; ++i) b.zone_msg(100, 0, 1, 0, 1000 + i * 100, 1050 + i * 100);
    for (uint64_t i = 0; i < 20; ++i) b.zone_msg(200, 0, 1, 0, 1000 + i * 100, 1050 + i * 100);
    TraceModel m;
    r3_ingest(m, b);
    uint64_t n = 0;
    for (const auto& t : m.tracks()) n += t->zone_count();
    EXPECT_EQ(m.streams().size(), 1);
    EXPECT_EQ(n, 70);
    EXPECT_EQ(m.total_zones(), n);
}
