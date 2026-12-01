// Record severity (PROTOCOL 5.1 flags bits 4-5): decoding, model storage, duplicates, counts, search, overview
// columns, eviction, save / reload and the Chrome JSON cat suffix.
#include "builder.hpp"
#include "temp_path.hpp"
#include "../client/perf_gate.hpp"  // svkt_test::kSanitized

#include "svkt_gtest.hpp"
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <vector>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

constexpr uint64_t kReal = 1700000000000000000ull;
constexpr uint16_t kWarn = P::severity_to_flags(P::Severity::Warning);
constexpr uint16_t kErr = P::severity_to_flags(P::Severity::Error);
constexpr uint16_t kReserved = P::flags::SeverityMask;  // value 3: reserved, read as Error

Builder preamble(uint64_t instance = 1) {
    Builder b;
    b.hello(instance, 1.0, "sev-domain");
    b.clock(1000, 1000, kReal + 1000);
    b.clock(1000000000000ull, 1000000000000ull, kReal + 1000000000000ull);
    b.str(1, "work");
    b.str(2, "hit");
    b.str(3, "queue");
    b.str(4, "frame");
    b.str(5, "k");
    b.loc(1, 1, 0, 0, 10, 0, 3);
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.track(200, P::TrackKind::Thread, "worker", 2);
    return b;
}

void ingest(TraceModel& m, const Builder& b) {
    SourceId s = m.add_manual_source("test");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.end_manual_source(s);
    m.ingest_all();
}

const Track& T(const TraceModel& m, uint64_t id) {
    const Track* t = m.find_track(0, id);
    SVKT_THROW_ON_FAILURE(EXPECT_NE(t, nullptr));
    return *t;
}

std::vector<Zone> all_zones(const Track& t) {
    std::vector<Zone> v;
    for (const ZoneLane& l : t.lanes())
        for (const auto& b : l.blocks()) v.insert(v.end(), b.z.begin(), b.z.end());
    for (const ZoneLane& l : t.overflow_lanes())
        for (const auto& b : l.blocks()) v.insert(v.end(), b.z.begin(), b.z.end());
    return v;
}

// One item of every kind with a severity on track 100, a few on track 200 (times in ns, identity clock).
Builder mixed_sample() {
    Builder b = preamble();
    b.begin_events(100);
    b.zone(3, 0, 1, 0, 10000, 20000, {}, {TestArg::I(5, 7)}, kErr);  // with args: blocks still parse
    b.zone(1, 1, 1, 0, 11000, 12000, {}, {}, kWarn);
    b.zone(1, 1, 1, 0, 13000, 14000);  // Info
    b.instant(1, 0, 2, 15000, {}, {}, kWarn);
    b.instant(1, 0, 2, 15500);  // Info
    b.message(16000, "disk almost full", 0, 2, kWarn);
    b.counter(3, 17000, 5.0, 0, kErr);
    b.counter(3, 17500, 6.0);
    b.frame(4, 18000, kWarn);
    b.flow(2, 77, 19000, P::kFlowDepthInnermost, 0, kErr);
    b.end_events();
    b.begin_events(200);
    b.zone(1, 0, 1, 0, 30000, 31000, {}, {}, kReserved);  // reserved value 3 -> Error
    b.zone(1, 0, 1, 0, 32000, 33000);
    b.message(34000, "info line");
    b.end_events();
    return b;
}

struct SevRecorder : DecodeHandler {
    std::vector<std::string> log;
    int malformed = 0;
    void add(const char* kind, uint16_t flags, P::Severity s) {
        log.push_back(std::string(kind) + " " + std::to_string(flags) + " " + severity_name(s));
    }
    void on_zone(uint64_t, const ZoneRec& r) override { add("zone", r.flags, r.severity); }
    void on_instant(uint64_t, const InstantRec& r) override { add("instant", r.flags, r.severity); }
    void on_counter(uint64_t, const CounterRec& r) override { add("counter", r.flags, r.severity); }
    void on_message(uint64_t, const MessageRec& r) override { add("message", r.flags, r.severity); }
    void on_frame(uint64_t, const FrameRec& r) override { add("frame", r.flags, r.severity); }
    void on_flow(uint64_t, const FlowRec& r) override { add("flow", r.flags, r.severity); }
    void on_malformed(uint8_t, const char*) override { ++malformed; }
};

}  // namespace

// severity: the decoder reads bits 4-5 of every record kind; the reserved value 3 is Error
TEST(Severity, TheDecoderReadsBits45OfEveryRecordKindTheReservedValue3IsError) {
    EXPECT_EQ(record_severity(0), P::Severity::Info);
    EXPECT_EQ(record_severity(0x0010), P::Severity::Warning);
    EXPECT_EQ(record_severity(0x0020), P::Severity::Error);
    EXPECT_EQ(record_severity(0x0030), P::Severity::Error);
    EXPECT_EQ(record_severity(0xFFCF), P::Severity::Info);  // every other bit set: still Info
    // The shared helpers clamp both ways: the reserved 3 (or garbage) is written and read as Error.
    EXPECT_EQ(P::severity_from_flags(0x0030), P::Severity::Error);
    EXPECT_EQ(P::severity_to_flags(static_cast<P::Severity>(3)), kErr);
    EXPECT_EQ(P::severity_to_flags(static_cast<P::Severity>(200)), kErr);
    Builder b;
    b.begin_events(1);
    b.zone(1, 0, 0, 0, 1, 2, {{1, 9}}, {TestArg::I(1, 3)}, kWarn);
    b.instant(1, 0, 0, 3, {}, {}, kErr);
    b.counter(1, 4, 1.0, 0, kReserved);
    b.message(5, "m", 0, 1, kWarn);
    b.frame(1, 6, kErr);
    b.flow(1, 9, 7, P::kFlowDepthInnermost, 0, kWarn);
    b.zone(1, 0, 0, 0, 8, 9);
    b.end_events();
    SevRecorder r;
    StreamDecoder d;
    EXPECT_TRUE(d.feed(b.out.data(), b.out.size(), r));
    EXPECT_EQ(r.malformed, 0);
    const std::vector<std::string> expected = {
        "zone 21 warning",  // HasArgs | HasFlows | Warning: the raw flags are kept
        "instant 32 error", "counter 48 error", "message 16 warning",
        "frame 32 error",   "flow 16 warning",  "zone 0 info",
    };
    EXPECT_EQ(r.log, expected);
}

// severity: a truncated record with severity bits is reported, not crashed on
TEST(Severity, ATruncatedRecordWithSeverityBitsIsReportedNotCrashedOn) {
    Builder b = preamble();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 1000, 2000, {}, {}, kErr);
    b.end_events();
    // Cut the zone body after its flags: the Events message is re-framed so only the record is short.
    std::vector<uint8_t> m;
    P::Writer w(m);
    size_t tok = w.begin_message(P::Msg::Events);
    w.u64(100);
    w.u8(static_cast<uint8_t>(P::Rec::Zone));
    w.u16(5);
    w.u8(1);
    w.u16(0);
    w.u16(kErr);
    w.end_message(tok);
    b.out.insert(b.out.end(), m.begin(), m.end());
    SevRecorder r;
    StreamDecoder d;
    EXPECT_TRUE(d.feed(b.out.data(), b.out.size(), r));
    EXPECT_EQ(r.malformed, 1);
    ASSERT_EQ(r.log.size(), 1);
    EXPECT_EQ(r.log[0], "zone 32 error");
    TraceModel model;
    ingest(model, b);
    EXPECT_EQ(model.stream(0).malformed_count(), 1);
    EXPECT_EQ(T(model, 100).error_count(), 1);  // only the complete record counts
    // Every prefix of the stream (a record cut anywhere) is ingested without a crash.
    for (size_t cut = 0; cut < b.out.size(); cut += 3) {
        TraceModel mm;
        SourceId s = mm.add_manual_source("cut");
        mm.feed(s, 0, b.out.data(), cut);
        mm.end_manual_source(s);
        mm.ingest_all();
        EXPECT_LE(mm.total_errors(), 1);
    }
}

// severity: the model keeps it on every item kind and counts it per track
TEST(Severity, TheModelKeepsItOnEveryItemKindAndCountsItPerTrack) {
    TraceModel m;
    ingest(m, mixed_sample());
    const Track& t1 = T(m, 100);
    const Track& t2 = T(m, 200);
    const auto z1 = all_zones(t1);
    ASSERT_EQ(z1.size(), 3);
    EXPECT_EQ(z1[0].severity(), P::Severity::Error);
    EXPECT_NE((z1[0].flags & zflags::HasArgs), 0);  // other flags unaffected
    EXPECT_EQ(m.payload(0, z1[0].payload).args.size(), 1);
    // lanes()[0] then lanes()[1]
    EXPECT_EQ(z1[1].severity(), P::Severity::Warning);
    EXPECT_EQ(z1[2].severity(), P::Severity::Info);
    ASSERT_EQ(t1.instants().size(), 2);
    EXPECT_EQ(t1.instants()[0].severity(), P::Severity::Warning);
    EXPECT_EQ(t1.instants()[1].severity(), P::Severity::Info);
    const Stream& s = m.stream(0);
    ASSERT_EQ(s.messages().size(), 2);
    EXPECT_EQ(s.messages()[0].severity(), P::Severity::Warning);
    EXPECT_EQ(s.messages()[1].severity(), P::Severity::Info);
    ASSERT_EQ(s.counters().size(), 1);
    EXPECT_EQ(s.counters()[0].samples()[0].severity(), P::Severity::Error);
    EXPECT_EQ(s.counters()[0].samples()[1].severity(), P::Severity::Info);
    ASSERT_EQ(s.frame_sets().size(), 1);
    EXPECT_EQ(s.frame_sets()[0].marks[0].severity(), P::Severity::Warning);
    ASSERT_EQ(m.flow_point_count(), 1);
    ASSERT_TRUE(m.flow_point(0));
    EXPECT_EQ(m.flow_point(0)->severity(), P::Severity::Error);
    EXPECT_EQ(m.resolve_flow_point(0).severity, P::Severity::Error);
    const auto z2 = all_zones(t2);
    ASSERT_EQ(z2.size(), 2);
    EXPECT_EQ(z2[0].severity(), P::Severity::Error);  // reserved 3
    // Counts: track 100 has warnings zone, instant, message, frame; errors zone, counter, flow.
    EXPECT_EQ(t1.warning_count(), 4);
    EXPECT_EQ(t1.error_count(), 3);
    EXPECT_EQ(t1.severity_count(P::Severity::Warning), 7);
    EXPECT_EQ(t1.severity_count(P::Severity::Error), 3);
    EXPECT_EQ(t2.warning_count(), 0);
    EXPECT_EQ(t2.error_count(), 1);
    EXPECT_EQ(m.total_warnings(), 4);
    EXPECT_EQ(m.total_errors(), 4);
}

// severity: items differing only in severity are kept; re-sent copies are dropped and not counted twice
TEST(Severity, ItemsDifferingOnlyInSeverityAreKeptReSentCopiesAreDroppedAndNotCountedTwice) {
    Builder b = preamble();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 1000, 2000, {}, {}, kWarn);
    b.zone(1, 0, 1, 0, 1000, 2000, {}, {}, kErr);  // same zone, other severity: not a duplicate (overflow row)
    b.zone(1, 0, 1, 0, 1000, 2000, {}, {}, kErr);  // exact copy: duplicate
    b.instant(1, 0, 2, 3000, {}, {}, kWarn);
    b.instant(1, 0, 2, 3000);  // Info twin
    b.message(4000, "same text", 0, 1, kErr);
    b.message(4000, "same text");
    b.counter(3, 5000, 1.0, 0, kWarn);
    b.counter(3, 5000, 1.0);
    b.frame(4, 6000, kErr);
    b.frame(4, 6000);
    b.flow(2, 5, 7000, P::kFlowDepthInnermost, 0, kWarn);
    b.flow(2, 5, 7000);
    // Later Info items: the re-sent copies below are then late (staged and merged with the duplicate check).
    b.instant(1, 0, 2, 9000);
    b.message(9000, "later");
    b.counter(3, 9000, 2.0);
    b.frame(4, 9000);
    b.end_events();
    // A reconnect re-sends everything in its history (another ingest epoch): every copy is a duplicate.
    Builder h;
    h.hello(1, 1.0, "sev-domain");
    h.history_begin(1);
    h.out.insert(h.out.end(), b.out.begin(), b.out.end());
    h.history_end();
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    const auto zones = all_zones(t);
    ASSERT_EQ(zones.size(), 2);
    EXPECT_NE(zones[0].severity(), zones[1].severity());
    EXPECT_EQ(t.instants().size(), 3);
    EXPECT_EQ(m.stream(0).messages().size(), 3);
    EXPECT_EQ(m.stream(0).counters()[0].samples().size(), 3);
    EXPECT_EQ(m.stream(0).frame_sets()[0].marks.size(), 3);
    EXPECT_EQ(m.flow_point_count(), 2);
    EXPECT_EQ(t.warning_count(), 4);  // zone, instant, counter, flow
    EXPECT_EQ(t.error_count(), 3);    // zone, message, frame
    EXPECT_EQ(t.flow_problem_count(), 1);
    const uint64_t dups = m.stream(0).duplicates_dropped();
    EXPECT_EQ(dups, 1);
    ingest(m, h);
    EXPECT_EQ(all_zones(t).size(), 2);
    EXPECT_EQ(t.instants().size(), 3);
    EXPECT_EQ(m.stream(0).messages().size(), 3);
    EXPECT_EQ(m.stream(0).counters()[0].samples().size(), 3);
    EXPECT_EQ(m.stream(0).frame_sets()[0].marks.size(), 3);
    EXPECT_EQ(m.flow_point_count(), 2);
    EXPECT_EQ(t.warning_count(), 4);
    EXPECT_EQ(t.error_count(), 3);
    EXPECT_EQ(t.flow_problem_count(), 1);
    EXPECT_GT(m.stream(0).duplicates_dropped(), dups);
}

// severity: find_next / find_prev and severity_items
TEST(Severity, FindNextFindPrevAndSeverityItems) {
    TraceModel m;
    ingest(m, mixed_sample());
    const Stream& s = m.stream(0);
    const uint32_t t1 = T(m, 100).index, t2 = T(m, 200).index;
    auto tl = [&](int64_t local) { return s.to_timeline(local); };
    // Walk forward over all warnings and errors.
    std::vector<std::pair<int64_t, ItemKind>> walk;
    for (SeverityItem it = m.find_next_severity(kTimeMin); it.valid(); it = m.find_next_severity(it.t_timeline))
        walk.emplace_back(it.t_local, it.kind);
    const std::vector<std::pair<int64_t, ItemKind>> expected = {
        {10000, ItemKind::Zone},    {11000, ItemKind::Zone},  {15000, ItemKind::Instant}, {16000, ItemKind::Message},
        {17000, ItemKind::Counter}, {18000, ItemKind::Frame}, {19000, ItemKind::Flow},    {30000, ItemKind::Zone},
    };
    EXPECT_EQ(walk, expected);
    // Errors only, backwards from the end.
    std::vector<int64_t> back;
    for (SeverityItem it = m.find_prev_severity(kTimeMax, P::Severity::Error); it.valid();
         it = m.find_prev_severity(it.t_timeline, P::Severity::Error))
        back.push_back(it.t_local);
    EXPECT_EQ(back, (std::vector<int64_t>{30000, 19000, 17000, 10000}));
    // Strictly after / before t.
    EXPECT_EQ(m.find_next_severity(tl(10000)).t_local, 11000);
    EXPECT_EQ(m.find_prev_severity(tl(11000)).t_local, 10000);
    // Item details.
    SeverityItem z = m.find_next_severity(tl(10500));
    EXPECT_EQ(z.kind, ItemKind::Zone);
    EXPECT_EQ(z.severity, P::Severity::Warning);
    EXPECT_EQ(z.track, t1);
    ASSERT_NE(m.resolve(z.zone), nullptr);
    EXPECT_EQ(m.resolve(z.zone)->begin, 11000);
    EXPECT_EQ(z.zone.lane, 1);
    SeverityItem c = m.find_next_severity(tl(16500));
    EXPECT_EQ(c.kind, ItemKind::Counter);
    EXPECT_EQ(c.series, 0);
    EXPECT_EQ(c.index, 0);
    EXPECT_EQ(c.severity, P::Severity::Error);
    SeverityItem msg = m.find_next_severity(tl(15500));
    EXPECT_EQ(msg.kind, ItemKind::Message);
    EXPECT_EQ(m.message_text(0, s.messages()[msg.index]), "disk almost full");
    SeverityItem f = m.find_next_severity(tl(18500));
    EXPECT_EQ(f.kind, ItemKind::Flow);
    EXPECT_EQ(f.flow_point, 0);
    // One track only: track 200 has a single error; an Info-only search target finds nothing after it.
    SeverityItem e2 = m.find_next_severity(kTimeMin, P::Severity::Warning, t2);
    EXPECT_EQ(e2.t_local, 30000);
    EXPECT_EQ(e2.severity, P::Severity::Error);
    EXPECT_FALSE(m.find_next_severity(e2.t_timeline, P::Severity::Warning, t2).valid());
    EXPECT_EQ(m.find_prev_severity(kTimeMax, P::Severity::Warning, t1).t_local, 19000);
    EXPECT_FALSE(m.find_next_severity(kTimeMax).valid());
    EXPECT_FALSE(m.find_prev_severity(kTimeMin).valid());
    EXPECT_FALSE(m.find_next_severity(0, P::Severity::Warning, 12345).valid());  // no such track
    // Min Info: every item, e.g. the Info zone at 13000.
    EXPECT_EQ(m.find_next_severity(tl(12000), P::Severity::Info, t1).t_local, 13000);
    // The list: everything in time order, by range, by track, limited.
    auto all = m.severity_items(kTimeMin, kTimeMax);
    ASSERT_EQ(all.size(), expected.size());
    for (size_t i = 0; i < all.size(); ++i) {
        EXPECT_EQ(all[i].t_local, expected[i].first);
        EXPECT_EQ(all[i].kind, expected[i].second);
    }
    EXPECT_EQ(m.severity_items(tl(15000), tl(18000)).size(), 4);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMax, P::Severity::Error).size(), 4);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMax, P::Severity::Warning, t2).size(), 1);
    auto first2 = m.severity_items(kTimeMin, kTimeMax, P::Severity::Warning, kNone, 2);
    ASSERT_EQ(first2.size(), 2);
    EXPECT_EQ(first2[1].t_local, 11000);
}

// severity: ties at one time: the first in item order going forward, the last going backward
TEST(Severity, TiesAtOneTimeTheFirstInItemOrderGoingForwardTheLastGoingBackward) {
    Builder b = preamble();
    b.begin_events(200);
    b.instant(1, 0, 2, 5000, {}, {}, kWarn);
    b.end_events();
    b.begin_events(100);
    b.message(5000, "x", 0, 1, kErr);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    SeverityItem it = m.find_next_severity(kTimeMin);
    EXPECT_EQ(it.track, T(m, 100).index);
    EXPECT_EQ(it.kind, ItemKind::Message);
    SeverityItem last = m.find_prev_severity(kTimeMax);
    EXPECT_EQ(last.track, T(m, 200).index);
    EXPECT_EQ(last.kind, ItemKind::Instant);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMax).size(), 2);
}

// severity: stepping from an item visits every item sharing its timestamp, in both directions
TEST(Severity, SteppingFromAnItemVisitsEveryItemSharingItsTimestampInBothDirections) {
    // A coarse producer clock: zones on two rows, instants and messages of one track, and an instant of another
    // track all at the same ns, then one more warning later.
    Builder b = preamble();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 5000, 6000, {}, {}, kErr);
    b.zone(1, 1, 1, 0, 5000, 5500, {}, {}, kWarn);
    b.instant(1, 0, 2, 5000, {}, {}, kErr);
    b.instant(1, 0, 2, 5000, {}, {}, kWarn);
    b.message(5000, "a", 0, 1, kErr);
    b.message(5000, "b", 0, 1, kWarn);
    b.end_events();
    b.begin_events(200);
    b.instant(1, 0, 2, 5000, {}, {}, kErr);
    b.instant(1, 0, 2, 7000, {}, {}, kWarn);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    auto key = [](const SeverityItem& x) {
        return std::to_string(x.t_local) + "/" + std::to_string(x.track) + "/" + item_kind_name(x.kind) + "/" +
               std::to_string(x.zone.lane) + "/" + std::to_string(x.index);
    };
    const auto all = m.severity_items(kTimeMin, kTimeMax);
    ASSERT_EQ(all.size(), 8);
    std::vector<std::string> want;
    for (const auto& x : all) want.push_back(key(x));
    std::vector<std::string> fwd;
    for (SeverityItem it = m.find_next_severity(kTimeMin); it.valid(); it = m.find_next_severity(it))
        fwd.push_back(key(it));
    EXPECT_EQ(fwd, want);
    std::vector<std::string> back;
    for (SeverityItem it = m.find_prev_severity(kTimeMax); it.valid(); it = m.find_prev_severity(it))
        back.push_back(key(it));
    std::reverse(back.begin(), back.end());
    EXPECT_EQ(back, want);
    // Stepping by time alone skips the rest of the timestamp.
    size_t by_time = 0;
    for (SeverityItem it = m.find_next_severity(kTimeMin); it.valid(); it = m.find_next_severity(it.t_timeline))
        ++by_time;
    EXPECT_EQ(by_time, 2);
    // Errors only, one track.
    const uint32_t t1 = T(m, 100).index;
    size_t errs = 0;
    for (SeverityItem it = m.find_next_severity(kTimeMin, P::Severity::Error, t1); it.valid();
         it = m.find_next_severity(it, P::Severity::Error, t1)) {
        EXPECT_EQ(it.severity, P::Severity::Error);
        EXPECT_EQ(it.track, t1);
        ++errs;
    }
    EXPECT_EQ(errs, 3);
    EXPECT_FALSE(m.find_next_severity(SeverityItem{}).valid());
}

// severity: zone_of names the zone itself when another zone of its row has the same begin
TEST(Severity, ZoneOfNamesTheZoneItselfWhenAnotherZoneOfItsRowHasTheSameBegin) {
    Builder b = preamble();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 5000, 5000);                // zero-length Info zone
    b.zone(1, 0, 1, 0, 5000, 5050, {}, {}, kErr);  // same depth and begin: no overlap, so the same row
    b.end_events();
    TraceModel m;
    ingest(m, b);
    ASSERT_EQ(T(m, 100).lanes().size(), 1);
    ASSERT_EQ(T(m, 100).lanes()[0].size(), 2);
    const SeverityItem it = m.find_next_severity(kTimeMin);
    ASSERT_EQ(it.kind, ItemKind::Zone);
    EXPECT_EQ(it.index, 1);
    const Zone* z = m.zone_of(it);
    ASSERT_NE(z, nullptr);
    EXPECT_EQ(z->severity(), P::Severity::Error);
    EXPECT_EQ(z->end, 5050);
    EXPECT_EQ(m.resolve(it.zone)->end, 5000);  // by begin alone: the first zone of the row
    const auto list = m.severity_items(kTimeMin, kTimeMax);
    ASSERT_EQ(list.size(), 1);
    EXPECT_EQ(m.zone_of(list[0]), z);
}

// severity: LOD runs carry the highest severity of the zones they merge
TEST(Severity, LODRunsCarryTheHighestSeverityOfTheZonesTheyMerge) {
    // Ten clusters of 200 tiny zones (10 ns long, 5 ns apart), 1 ms apart; one error in cluster 3, one warning in
    // cluster 6, plus a long error zone at the end (drawn on its own).
    Builder b = preamble();
    b.begin_events(100);
    for (int c = 0; c < 10; ++c)
        for (int i = 0; i < 200; ++i) {
            const uint64_t t0 = 1000 + uint64_t(c) * 1000000 + uint64_t(i) * 15;
            const uint16_t f = (c == 3 && i == 130) ? kErr : (c == 6 && i == 7) ? kWarn : 0;
            b.zone(1, 0, 1, 0, t0, t0 + 10, {}, {}, f);
        }
    b.zone(1, 0, 1, 0, 20000000, 30000000, {}, {}, kErr);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const ZoneLane& l = T(m, 100).lanes()[0];
    for (int64_t min_ns : {int64_t(40), int64_t(200), int64_t(5000)}) {
        SCOPED_TRACE(::testing::Message() << "min_ns = " << min_ns);
        std::vector<LodItem> items;
        l.for_each_lod(kTimeMin, kTimeMax, min_ns, [&](const LodItem& it) { items.push_back(it); });
        ASSERT_EQ(items.size(), 11);  // one run per cluster, then the long zone
        for (int c = 0; c < 10; ++c) {
            SCOPED_TRACE(::testing::Message() << "c = " << c);
            EXPECT_EQ(items[size_t(c)].count, 200);
            EXPECT_EQ(items[size_t(c)].max_severity, (c == 3 ? 2 : c == 6 ? 1 : 0));
        }
        EXPECT_EQ(items[10].count, 1);
        EXPECT_EQ(items[10].max_severity, 2);
    }
}

// severity: instant and message search skips blocks without warnings, also after a late merge
TEST(Severity, InstantAndMessageSearchSkipsBlocksWithoutWarningsAlsoAfterALateMerge) {
    // 10000 Info instants and messages (three series blocks each), one warning instant and one error message.
    Builder b = preamble();
    b.begin_events(100);
    for (int i = 0; i < 10000; ++i) {
        const uint64_t t = 1000 + uint64_t(i) * 100;
        b.instant(1, 0, 2, t, {}, {}, i == 9000 ? kWarn : 0);
        b.message(t + 10, "m", 0, 1, i == 5000 ? kErr : 0);
    }
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    ASSERT_GE(t.instants().blocks().size(), 3);
    EXPECT_EQ(t.instants().block_max_severity().size(), t.instants().blocks().size());
    EXPECT_EQ(t.instants().block_max_severity()[0], 0);
    std::vector<int64_t> walk;
    for (SeverityItem it = m.find_next_severity(kTimeMin); it.valid(); it = m.find_next_severity(it))
        walk.push_back(it.t_local);
    EXPECT_EQ(walk, (std::vector<int64_t>{1000 + 5000 * 100 + 10, 1000 + 9000 * 100}));
    EXPECT_EQ(m.find_prev_severity(kTimeMax, P::Severity::Error).t_local, 1000 + 5000 * 100 + 10);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMax).size(), 2);
    // The same plus a late warning instant that belongs in the first block (merged by flush): the block maximum
    // follows it.
    b.begin_events(100);
    b.instant(1, 0, 2, 1000 + 7 * 100 + 50, {}, {}, kWarn);
    b.end_events();
    TraceModel m2;
    ingest(m2, b);
    const Track& t2 = T(m2, 100);
    ASSERT_EQ(t2.instants().size(), 10001);
    EXPECT_EQ(t2.instants().block_max_severity()[0], 1);
    EXPECT_EQ(m2.find_next_severity(kTimeMin).t_local, 1000 + 7 * 100 + 50);
    EXPECT_EQ(m2.severity_items(kTimeMin, kTimeMax).size(), 3);
}

// severity: zone search skips whole blocks without warnings
TEST(Severity, ZoneSearchSkipsWholeBlocksWithoutWarnings) {
    Builder b = preamble();
    // 40000 Info zones (three lane blocks) with one error in the middle and one warning near the end.
    for (int chunk = 0; chunk < 40; ++chunk) {
        b.begin_events(100);
        for (int i = 0; i < 1000; ++i) {
            const int n = chunk * 1000 + i;
            const uint64_t t0 = 1000 + uint64_t(n) * 100;
            b.zone(1, 0, 1, 0, t0, t0 + 50, {}, {}, n == 20000 ? kErr : n == 39000 ? kWarn : 0);
        }
        b.end_events();
    }
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 100);
    ASSERT_EQ(t.lanes().size(), 1);
    EXPECT_GE(t.lanes()[0].blocks().size(), 3);
    const Stream& s = m.stream(0);
    SeverityItem a = m.find_next_severity(kTimeMin);
    EXPECT_EQ(a.t_local, 1000 + 20000 * 100);
    SeverityItem w = m.find_next_severity(a.t_timeline);
    EXPECT_EQ(w.t_local, 1000 + 39000 * 100);
    EXPECT_FALSE(m.find_next_severity(w.t_timeline).valid());
    EXPECT_EQ(m.find_prev_severity(s.to_timeline(1000 + 39000 * 100), P::Severity::Error).t_local, 1000 + 20000 * 100);
    EXPECT_EQ(m.find_next_severity(kTimeMin, P::Severity::Error).t_local, 1000 + 20000 * 100);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMax).size(), 2);
}

// severity: items saturated to the ends of the timeline are listed and stepped through
TEST(Severity, ItemsSaturatedToTheEndsOfTheTimelineAreListedAndSteppedThrough) {
    // Offsets from a file can be anything: a stream mapped beyond an end of the timeline has all its items at
    // INT64_MIN or INT64_MAX there, and Stream::to_local of that end lies before / after them.
    auto stream = [](uint64_t instance, const char* domain) {
        Builder b;
        b.hello(instance, 1.0, domain);
        b.clock(1000, 1000, kReal + 1000);
        b.str(1, "z");
        b.loc(1, 1);
        b.track(100, P::TrackKind::Thread, "a", 1);
        return b;
    };
    Builder b0 = stream(1, "ends-a");
    b0.zone_msg(100, 0, 1, 0, 10000, 20000, kWarn);
    b0.zone_msg(100, 0, 1, 0, 30000, 40000, kWarn);
    b0.stream_alignment(uint8_t(P::AlignMethod::Ping), kTimeMin, 0);  // timeline = local - INT64_MIN: the top end
    Builder b1 = stream(2, "ends-b");
    b1.zone_msg(100, 0, 1, 0, 10000, 20000, kWarn);
    b1.stream_alignment(uint8_t(P::AlignMethod::Ping), kTimeMax, 0);
    b1.time_offset(kTimeMin);  // the bottom end
    Builder b2 = stream(3, "ends-c");
    b2.zone_msg(100, 0, 1, 0, 10000, 20000, kWarn);
    b2.stream_alignment(uint8_t(P::AlignMethod::Ping), 0, 0);
    std::vector<uint8_t> image = b0.file_image(0);
    b1.append_to_file(image, 1);
    b2.append_to_file(image, 2);
    TraceModel m;
    ASSERT_NE(m.add_file_image(image, "ends"), kNone);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 3);
    EXPECT_EQ(m.total_warnings(), 4);
    const std::vector<SeverityItem> all = m.severity_items(kTimeMin, kTimeMax);
    ASSERT_EQ(all.size(), 4);
    EXPECT_EQ(all[0].t_timeline, kTimeMin);
    EXPECT_GT(all[1].t_timeline, kTimeMin);
    EXPECT_LT(all[1].t_timeline, kTimeMax);
    EXPECT_EQ(all[2].t_timeline, kTimeMax);
    EXPECT_EQ(all[3].t_timeline, kTimeMax);
    EXPECT_EQ(m.severity_items(kTimeMax, kTimeMax).size(), 2);
    EXPECT_EQ(m.severity_items(kTimeMin, kTimeMin).size(), 1);
    EXPECT_EQ(m.severity_items(kTimeMin + 1, kTimeMax - 1).size(), 1);
    const std::vector<P::Severity> cols = m.severity_columns(kTimeMin, kTimeMax, 8);
    EXPECT_EQ(cols.front(), P::Severity::Warning);
    EXPECT_EQ(cols.back(), P::Severity::Warning);
    // Next / previous (E / Shift+E) visit every item once, the two sharing INT64_MAX too.
    SeverityItem it = all[0];
    for (size_t k = 1; k < all.size(); ++k) {
        it = m.find_next_severity(it);
        ASSERT_TRUE(it.valid());
        EXPECT_EQ(it.t_timeline, all[k].t_timeline);
        EXPECT_EQ(it.t_local, all[k].t_local);
    }
    EXPECT_FALSE(m.find_next_severity(it).valid());
    for (size_t k = all.size() - 1; k-- > 0;) {
        it = m.find_prev_severity(it);
        ASSERT_TRUE(it.valid());
        EXPECT_EQ(it.t_timeline, all[k].t_timeline);
        EXPECT_EQ(it.t_local, all[k].t_local);
    }
    EXPECT_FALSE(m.find_prev_severity(it).valid());
    EXPECT_EQ(m.find_next_severity(kTimeMin).t_timeline, all[1].t_timeline);  // (strictly after INT64_MIN)
    EXPECT_EQ(m.find_prev_severity(kTimeMax).t_timeline, all[1].t_timeline);
}

// range statistics and flows in range include streams saturated to the ends of the timeline
TEST(Model, RangeStatisticsAndFlowsInRangeIncludeStreamsSaturatedToTheEndsOfTheTimeline) {
    // The same three streams as above (top end, bottom end, no offset), each with its own zone name and one
    // standalone flow point: range queries convert their range with Stream::local_range, not to_local of the bounds.
    auto stream = [](uint64_t instance, const char* domain, const char* zone_name) {
        Builder b;
        b.hello(instance, 1.0, domain);
        b.clock(1000, 1000, kReal + 1000);
        b.str(1, "z");
        b.str(2, zone_name);
        b.loc(1, 1);
        b.track(100, P::TrackKind::Thread, "a", 1);
        b.begin_events(100);
        b.flow(1, P::make_flow_id(instance, 1), 15000);
        b.end_events();
        return b;
    };
    Builder b0 = stream(1, "ends-a", "top");
    b0.zone_msg(100, 0, 1, 2, 10000, 20000);
    b0.zone_msg(100, 0, 1, 2, 30000, 40000);
    b0.stream_alignment(uint8_t(P::AlignMethod::Ping), kTimeMin, 0);
    Builder b1 = stream(2, "ends-b", "bottom");
    b1.zone_msg(100, 0, 1, 2, 10000, 20000);
    b1.stream_alignment(uint8_t(P::AlignMethod::Ping), kTimeMax, 0);
    b1.time_offset(kTimeMin);
    Builder b2 = stream(3, "ends-c", "middle");
    b2.zone_msg(100, 0, 1, 2, 10000, 20000);
    b2.stream_alignment(uint8_t(P::AlignMethod::Ping), 0, 0);
    std::vector<uint8_t> image = b0.file_image(0);
    b1.append_to_file(image, 1);
    b2.append_to_file(image, 2);
    TraceModel m;
    ASSERT_NE(m.add_file_image(image, "ends"), kNone);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 3);
    auto counts = [&](int64_t t0, int64_t t1, const StatsOptions& opt = {}) {
        std::map<std::string, uint64_t> out;
        for (const NameStats& s : m.range_statistics(t0, t1, opt)) out[s.name] = s.count;
        return out;
    };
    using Counts = std::map<std::string, uint64_t>;
    EXPECT_EQ(counts(kTimeMin, kTimeMax), (Counts{{"top", 2}, {"bottom", 1}, {"middle", 1}}));
    EXPECT_EQ(counts(kTimeMax, kTimeMax), (Counts{{"top", 2}}));
    EXPECT_EQ(counts(kTimeMin, kTimeMin), (Counts{{"bottom", 1}}));
    EXPECT_EQ(counts(kTimeMin + 1, kTimeMax - 1), (Counts{{"middle", 1}}));
    StatsOptions contained;
    contained.contained_only = true;
    EXPECT_EQ(counts(kTimeMin, kTimeMax, contained), (Counts{{"top", 2}, {"bottom", 1}, {"middle", 1}}));
    StatsOptions clip;
    clip.clip = true;
    const std::vector<NameStats> top = m.range_statistics(kTimeMax, kTimeMax, clip);
    ASSERT_EQ(top.size(), 1);
    EXPECT_EQ(top[0].total_ns, 20000);  // local durations, whole
    EXPECT_EQ(m.flows_in_range(kTimeMin, kTimeMax).size(), 3);
    EXPECT_EQ(m.flows_in_range(kTimeMax, kTimeMax), std::vector<uint64_t>{P::make_flow_id(1, 1)});
    EXPECT_EQ(m.flows_in_range(kTimeMin, kTimeMin), std::vector<uint64_t>{P::make_flow_id(2, 1)});
    EXPECT_EQ(m.flows_in_range(kTimeMin + 1, kTimeMax - 1), std::vector<uint64_t>{P::make_flow_id(3, 1)});
}

// severity: eviction takes evicted items off the counts
TEST(Severity, EvictionTakesEvictedItemsOffTheCounts) {
    Builder b = preamble();
    b.begin_events(200);
    for (int i = 0; i < 100; ++i) {
        b.zone(1, 0, 1, 0, 1000 + uint64_t(i) * 100, 1050 + uint64_t(i) * 100, {}, {}, i % 10 == 0 ? kErr : 0);
        b.instant(1, 0, 2, 1060 + uint64_t(i) * 100, {}, {}, i % 20 == 0 ? kWarn : 0);
    }
    b.end_events();
    b.track_end(200, 20000);
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 200);
    EXPECT_EQ(t.error_count(), 10);
    EXPECT_EQ(t.warning_count(), 5);
    m.evict_to(0);  // an ended track is fully evictable
    EXPECT_TRUE(all_zones(t).empty());
    EXPECT_TRUE(t.instants().empty());
    EXPECT_EQ(t.error_count(), 0);
    EXPECT_EQ(t.warning_count(), 0);
    EXPECT_FALSE(m.find_next_severity(kTimeMin, P::Severity::Warning, t.index).valid());
}

// severity: save_svkt and reload keep every item's severity
TEST(Severity, SaveSvktAndReloadKeepEveryItemsSeverity) {
    TraceModel m;
    ingest(m, mixed_sample());
    const svkt::test::TempPath tmp("severity_resave.svkt");
    std::string err;
    ASSERT_TRUE(save_svkt(m, tmp.str(), &err));
    TraceModel r;
    ASSERT_TRUE(r.load_file(tmp.str(), &err));
    EXPECT_EQ(r.total_warnings(), m.total_warnings());
    EXPECT_EQ(r.total_errors(), m.total_errors());
    const auto a = m.severity_items(kTimeMin, kTimeMax, P::Severity::Info);
    const auto b = r.severity_items(kTimeMin, kTimeMax, P::Severity::Info);
    ASSERT_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        EXPECT_EQ(a[i].t_local, b[i].t_local);
        EXPECT_EQ(a[i].kind, b[i].kind);
        EXPECT_EQ(a[i].severity, b[i].severity);
    }
    EXPECT_EQ(T(r, 100).warning_count(), 4);
    EXPECT_EQ(T(r, 200).error_count(), 1);  // the reserved value was saved as Error
}

// severity: Chrome JSON appends ,warning / ,error to the cat of zones, instants, messages, frames
TEST(Severity, ChromeJSONAppendsWarningErrorToTheCatOfZonesInstantsMessagesFrames) {
    TraceModel m;
    ingest(m, mixed_sample());
    const svkt::test::TempPath tmp("severity.json");
    ChromeJsonExporter ex(m);
    ASSERT_TRUE(ex.write(tmp.str()));
    const std::string json = svkt::test::read_file(tmp.path());
    auto has = [&](const std::string& s) { return json.find(s) != std::string::npos; };
    EXPECT_TRUE(has("\"cat\":\"critical,error\""));  // zone, level 3
    EXPECT_TRUE(has("\"cat\":\"normal,warning\""));  // zone and instant
    EXPECT_TRUE(has("\"cat\":\"normal\""));          // Info: no suffix
    EXPECT_TRUE(has("\"cat\":\"message,warning\""));
    EXPECT_TRUE(has("\"cat\":\"message\""));
    EXPECT_TRUE(has("\"cat\":\"frame,warning\""));
    // Counters and flows keep their cat: importers key counter series and flow chains by it (PROTOCOL 9).
    EXPECT_TRUE(has("\"cat\":\"counter\""));
    EXPECT_FALSE(has("counter,"));
    EXPECT_TRUE(has("\"cat\":\"svkt.flow\""));
    EXPECT_FALSE(has("svkt.flow,"));
    EXPECT_FALSE(has("severity"));  // never an arg
    EXPECT_FALSE(has(",info"));
}

namespace {

// The overview columns by definition: every item severity_items reports, bucketed by its timeline time.
std::vector<P::Severity> bucketed_items(const TraceModel& m, int64_t t0, int64_t t1, uint32_t columns,
                                        uint32_t track = kNone) {
    std::vector<P::Severity> out(columns, P::Severity::Info);
    const double w = (double(t1 - t0) + 1.0) / double(columns);
    for (const SeverityItem& it : m.severity_items(t0, t1, P::Severity::Warning, track)) {
        const auto c = uint32_t(std::clamp(std::floor(double(it.t_timeline - t0) / w), 0.0, double(columns - 1)));
        if (uint8_t(it.severity) > uint8_t(out[c])) out[c] = it.severity;
    }
    return out;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

// severity: overview columns are the bucketed severity_items
TEST(Severity, OverviewColumnsAreTheBucketedSeverityItems) {
    TraceModel m;
    ingest(m, mixed_sample());
    // A second process shifted on the timeline: an overflow row with an error, a flow point bound to a warning zone
    // (Info: not counted), a standalone error flow point and an ended track (evictable below).
    Builder c = preamble(2);
    c.begin_events(100);
    c.zone(1, 0, 1, 0, 1000, 5000, {}, {}, P::flags::CrossContext | kErr);  // overflow row
    c.zone(1, 0, 1, 0, 6000, 7000, {{1, 900}}, {}, kWarn);
    c.flow(1, 901, 8000, P::kFlowDepthInnermost, 0, kErr);
    c.end_events();
    c.begin_events(200);
    for (uint64_t i = 0; i < 50; ++i) c.zone(1, 0, 1, 0, 9000 + i * 100, 9050 + i * 100, {}, {}, i % 5 ? 0 : kWarn);
    c.end_events();
    c.track_end(200, 20000);
    ingest(m, c);
    ASSERT_EQ(m.streams().size(), 2);
    m.set_user_offset(1, 3333);
    const Track& t2 = *m.find_track(1, 100);
    ASSERT_EQ(t2.overflow_lanes().size(), 1);
    EXPECT_EQ(t2.flow_problem_count(), 1);  // the bound point is not one
    EXPECT_EQ(T(m, 100).flow_problem_count(), 1);
    const int64_t t0 = m.timeline_first(), t1 = m.timeline_last();
    auto check_all = [&] {
        for (const uint32_t cols : {1u, 2u, 7u, 800u, 3000u}) {
            SCOPED_TRACE(::testing::Message() << "cols = " << cols);
            EXPECT_EQ(m.severity_columns(t0, t1, cols), bucketed_items(m, t0, t1, cols));
            EXPECT_EQ(m.severity_columns(t0 + 777, t1 - 555, cols), bucketed_items(m, t0 + 777, t1 - 555, cols));
            EXPECT_EQ(m.severity_columns(t0, t1, cols, t2.index), bucketed_items(m, t0, t1, cols, t2.index));
        }
        const int64_t a = m.stream(0).to_timeline(10000), b = m.stream(0).to_timeline(19000);
        EXPECT_EQ(m.severity_columns(a, b, 9), bucketed_items(m, a, b, 9));
    };
    check_all();
    // Range ends exactly on items: both ends are inside.
    const int64_t a = m.stream(0).to_timeline(10000), b = m.stream(0).to_timeline(19000);
    EXPECT_EQ(m.severity_columns(a, a, 1), std::vector<P::Severity>{P::Severity::Error});
    EXPECT_TRUE((m.severity_columns(b, b, 3) ==
                 std::vector<P::Severity>{P::Severity::Error, P::Severity::Info, P::Severity::Info}));
    // Degenerate input.
    EXPECT_TRUE(m.severity_columns(t0, t1, 0).empty());
    EXPECT_EQ(m.severity_columns(t1, t0, 4), std::vector<P::Severity>(4, P::Severity::Info));
    EXPECT_EQ(m.severity_columns(t0, t1, 4, 999999), std::vector<P::Severity>(4, P::Severity::Info));
    // After eviction (the ended track goes).
    const Track& ended = *m.find_track(1, 200);
    ASSERT_EQ(ended.warning_count(), 10);
    m.evict_to(0);
    EXPECT_EQ(ended.warning_count(), 0);
    check_all();
}

// severity: evicted standalone flow points are taken off the flow problem count
TEST(Severity, EvictedStandaloneFlowPointsAreTakenOffTheFlowProblemCount) {
    Builder b = preamble();
    b.begin_events(200);
    for (uint64_t i = 0; i < 100; ++i) {
        b.zone(1, 0, 1, 0, 1000 + i * 100, 1050 + i * 100);
        b.flow(1, 10 + i, 1070 + i * 100, P::kFlowDepthInnermost, 0, i % 10 == 0 ? kErr : i % 10 == 1 ? kWarn : 0);
    }
    b.end_events();
    b.track_end(200, 20000);
    TraceModel m;
    ingest(m, b);
    const Track& t = T(m, 200);
    EXPECT_EQ(t.flow_problem_count(), 20);
    EXPECT_EQ(t.error_count(), 10);
    m.evict_to(0);
    EXPECT_TRUE(t.flow_points().empty());
    EXPECT_EQ(t.flow_problem_count(), 0);
    EXPECT_EQ(t.error_count(), 0);
}

// The overview rebuild that froze the viewer for seconds on a large trace: a long-lived thread counted only
// through an early error message, with a long tail of plain flow points (posts, continuations), many fibers
// without problems and thousands with one error each. Each column's search used to walk every track and that
// thread's whole flow tail.
// severity: overview columns and stepping stay fast with many problem fibers and long flow tails
TEST(Severity, OverviewColumnsAndSteppingStayFastWithManyProblemFibersAndLongFlowTails) {
    constexpr uint64_t kFlows = 300000, kQuiet = 20000, kFailed = 3000;
    constexpr uint64_t kSpan = 30000000;  // 30 ms of local time
    Builder b = preamble();
    b.begin_events(100);
    b.message(1500, "connection refused", 0, 2, kErr);
    for (uint64_t i = 0; i < kFlows; ++i) b.flow(1, 1000 + i, 2000 + i * (kSpan / kFlows), P::kFlowDepthInnermost);
    b.end_events();
    for (uint64_t i = 0; i < kQuiet + kFailed; ++i) b.track(10000 + i, P::TrackKind::Fiber, "request", 0, 1);
    for (uint64_t i = 0; i < kQuiet; ++i) {
        b.begin_events(10000 + i);
        b.zone(1, 0, 1, 0, 2000 + i * 10, 2005 + i * 10);
        b.end_events();
    }
    for (uint64_t i = 0; i < kFailed; ++i) {
        const uint64_t t = 2000 + (i + 1) * (kSpan / kFailed) - 100;
        b.begin_events(10000 + kQuiet + i);
        b.zone(1, 0, 1, 0, t, t + 50, {}, {}, kErr);
        b.end_events();
    }
    TraceModel m;
    ingest(m, b);
    ASSERT_EQ(m.total_errors(), kFailed + 1);
    ASSERT_EQ(T(m, 100).flow_problem_count(), 0);
    const int64_t t0 = m.timeline_first(), t1 = m.timeline_last();
    // The bounds below are hang guards; ASan + UBSan make these walks ~25-100x slower (steps: 1.13 s).
    const double slow = svkt_test::kSanitized ? 20.0 : 1.0;
    const auto start = std::chrono::steady_clock::now();
    const std::vector<P::Severity> cols = m.severity_columns(t0, t1, 800);
    const double columns_s = seconds_since(start);
    SVKT_NOTE("severity_columns, 800 columns: " << columns_s * 1000 << " ms");
    EXPECT_EQ(cols, bucketed_items(m, t0, t1, 800));
    EXPECT_EQ(std::count(cols.begin(), cols.end(), P::Severity::Error), 800);
    EXPECT_LT(columns_s,
              0.1 * slow);  // ~0.2 ms; was ~0.54 s here (a search per column over all tracks and the flow tail)
    // Stepping through the problems (E in the viewer): the thread's flow tail is skipped too.
    const auto step0 = std::chrono::steady_clock::now();
    SeverityItem it = m.find_next_severity(kTimeMin, P::Severity::Error);
    int steps = 0;
    for (; it.valid() && steps < 100; ++steps) it = m.find_next_severity(it, P::Severity::Error);
    const double steps_s = seconds_since(step0);
    SVKT_NOTE("100 find_next_severity steps: " << steps_s * 1000 << " ms");
    EXPECT_EQ(steps, 100);
    EXPECT_LT(steps_s, 1.0 * slow);  // hang guard: ~12 ms; was ~70 ms (the flow tail walked at every step)
}
