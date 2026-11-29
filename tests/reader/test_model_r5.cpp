// Round 5 regressions: flow point dedupe across ingest() calls (ingest epochs), the model's data generation when a
// source ends with deferred Events, TrackEnd t = 0 (ended at an unknown time, PROTOCOL 4).
#include "builder.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/export.hpp>
#include <svkt/reader/model.hpp>

#include <cstdio>
#include <string>

using namespace svkt::reader;
using svkt::test::Builder;
namespace P = svkt::proto;

namespace {

// Definitions a producer sends at the start of every connection (ids are per connection).
void r5_defs(Builder& b, uint64_t instance = 1) {
    b.hello(instance, 1.0, "r5-domain");
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    b.str(1, "stage");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
}

Builder r5_preamble() {
    Builder b;
    r5_defs(b);
    return b;
}

void r5_feed(TraceModel& m, SourceId s, const Builder& b) {
    m.feed(s, 0, b.out.data(), b.out.size());
    m.ingest_all();
}

const uint64_t F = P::make_flow_id(1, 7), G = P::make_flow_id(1, 8);

}  // namespace

// r5: distinct late flow steps split across ingests are all kept
TEST(ModelR5, R5DistinctLateFlowStepsSplitAcrossIngestsAreAllKept) {
    TraceModel m;
    const SourceId s = m.add_manual_source("r5");
    Builder b = r5_preamble();
    b.begin_events(100);
    b.flow(2, G, 5000);  // newest flow point on the track (another OS thread's chunk of the same fiber)
    b.end_events();
    b.begin_events(100);
    b.flow(2, F, 1000);  // step 1 of F
    b.end_events();
    r5_feed(m, s, b);
    ASSERT_EQ(m.flow_chain_size(F), 1);
    // Next frame (a separate ingest): the chunk with step 2 of F, 600 ns after step 1, late on the track.
    Builder c;
    c.begin_events(100);
    c.flow(2, F, 1600);
    c.end_events();
    r5_feed(m, s, c);
    EXPECT_EQ(m.flow_chain_size(F), 2);
    // ... and more steps, each in its own ingest, even 1 ns apart.
    for (uint64_t t : {1601ull, 1602ull, 999ull}) {
        Builder d;
        d.begin_events(100);
        d.flow(2, F, t);
        d.end_events();
        r5_feed(m, s, d);
    }
    EXPECT_EQ(m.flow_chain_size(F), 5);
    EXPECT_EQ(m.flow_chain_size(G), 1);
}

// r5: control - the same steps in one ingest are kept
TEST(ModelR5, R5ControlTheSameStepsInOneIngestAreKept) {
    TraceModel m;
    const SourceId s = m.add_manual_source("r5");
    Builder b = r5_preamble();
    b.begin_events(100);
    b.flow(2, G, 5000);
    b.end_events();
    b.begin_events(100);
    b.flow(2, F, 1000);
    b.end_events();
    b.begin_events(100);
    b.flow(2, F, 1600);
    b.end_events();
    r5_feed(m, s, b);
    EXPECT_EQ(m.flow_chain_size(F), 2);
}

// r5: re-sent flow points of a new connection are still deduplicated, in any number of ingests
TEST(ModelR5, R5ReSentFlowPointsOfANewConnectionAreStillDeduplicatedInAnyNumberOfIngests) {
    TraceModel m;
    const SourceId s1 = m.add_manual_source("r5 first connection");
    Builder b = r5_preamble();
    b.history_begin(0);
    b.history_end();
    b.begin_events(100);
    b.flow(2, G, 5000);
    b.end_events();
    b.begin_events(100);
    b.flow(2, F, 1000);
    b.flow(2, F, 1600);
    b.end_events();
    r5_feed(m, s1, b);
    m.end_manual_source(s1);
    m.ingest_all();
    ASSERT_EQ(m.flow_chain_size(F), 2);
    ASSERT_EQ(m.flow_chain_size(G), 1);

    // Reconnect: a new connection of the same instance re-sends its history (mapped up to 40 ns apart), one copy
    // per ingest, then a new point.
    const SourceId s2 = m.add_manual_source("r5 second connection");
    Builder h;
    r5_defs(h);
    h.history_begin(0);
    r5_feed(m, s2, h);
    for (uint64_t t : {1040ull, 1600ull, 1570ull}) {  // tolerance copy, exact copy, tolerance copy
        Builder d;
        d.begin_events(100);
        d.flow(2, F, t);
        d.end_events();
        r5_feed(m, s2, d);
    }
    Builder e;
    e.begin_events(100);
    e.flow(2, G, 4970);  // tolerance copy
    e.end_events();
    e.history_end();
    e.begin_events(100);
    e.flow(2, F, 9000);  // new (live) step
    e.end_events();
    r5_feed(m, s2, e);
    EXPECT_EQ(m.streams().size(), 1);
    EXPECT_EQ(m.flow_chain_size(F), 3);
    EXPECT_EQ(m.flow_chain_size(G), 1);
}

// r5: HistoryBegin starts a new epoch within a session
TEST(ModelR5, R5HistoryBeginStartsANewEpochWithinASession) {
    TraceModel m;
    const SourceId s = m.add_manual_source("r5");
    Builder b = r5_preamble();
    b.begin_events(100);
    b.flow(2, G, 5000);
    b.flow(2, F, 1000);
    b.end_events();
    r5_feed(m, s, b);
    Builder r;
    r.history_begin(0);
    r.begin_events(100);
    r.flow(2, F, 1000 + 40);  // re-sent copy within the tolerance
    r.end_events();
    r.history_end();
    r5_feed(m, s, r);
    EXPECT_EQ(m.flow_chain_size(F), 1);
    // Distinct late steps of the new epoch, closer than the tolerance and each in its own ingest, are kept.
    for (uint64_t t : {3000ull, 3010ull}) {
        Builder d;
        d.begin_events(100);
        d.flow(2, F, t);
        d.end_events();
        r5_feed(m, s, d);
    }
    EXPECT_EQ(m.flow_chain_size(F), 3);
}

// r5: flow compaction after eviction keeps the ingest epochs of the remaining points
TEST(ModelR5, R5FlowCompactionAfterEvictionKeepsTheIngestEpochsOfTheRemainingPoints) {
    // A depth-0 Important zone keeps its standalone point alive; dense depth-1 Detail zones make the eviction (below
    // the threshold) drop another point, so compact_flows() rebuilds the track indices.
    Builder b = r5_preamble();
    b.str(3, "detail");
    b.loc(3, 3, 0, 0, 11, 0, 0);
    constexpr uint64_t kBase = 10000;
    const uint64_t Fs = P::make_flow_id(1, 1), Fgone = P::make_flow_id(1, 2), Fnew = P::make_flow_id(1, 3);
    b.begin_events(100);
    for (uint64_t k = 0; k < 100; ++k)
        b.zone(2, 0, 1, 0, kBase + k * 100000, kBase + k * 100000 + 99000, {{1, P::make_flow_id(1, 100 + k)}});
    b.end_events();
    const int N = int(ZoneLane::kBlockZones) * 3;
    for (int i = 0; i < N; ++i) {
        if (i % 4000 == 0) b.begin_events(100);
        b.zone(0, 1, 3, 0, kBase + uint64_t(i) * 200, kBase + uint64_t(i) * 200 + 100);
        if (i % 4000 == 3999 || i == N - 1) b.end_events();
    }
    b.begin_events(100);
    b.flow(1, Fs, kBase + 150050);    // inside depth-0 zone 1: retained
    b.flow(1, Fgone, kBase + 99500);  // only inside a depth-1 zone: evicted
    b.end_events();
    TraceModel m;
    const SourceId s = m.add_manual_source("r5");
    r5_feed(m, s, b);
    m.evict_to(m.memory_usage() - ZoneLane::kBlockZones * sizeof(Zone));
    ASSERT_EQ(m.evicted_flow_points(), 1);
    ASSERT_EQ(m.flow_chain_size(Fs), 1);
    // The same session sends a distinct step of Fs 300 ns later, late on the track: kept (same epoch).
    Builder c;
    c.begin_events(100);
    c.flow(1, Fs, kBase + 150350);
    c.end_events();
    r5_feed(m, s, c);
    EXPECT_EQ(m.flow_chain_size(Fs), 2);
    // A re-sent copy (new epoch) is still recognised against the compacted points.
    Builder r;
    r.history_begin(0);
    r.begin_events(100);
    r.flow(1, Fs, kBase + 150050 - 20);
    r.flow(1, Fnew, kBase + 150060);
    r.end_events();
    r.history_end();
    r5_feed(m, s, r);
    EXPECT_EQ(m.flow_chain_size(Fs), 2);
    EXPECT_EQ(m.flow_chain_size(Fnew), 1);
}

// The last Events of a stream (after its last ClockSync: deferred until the clock log covers them) are mapped by
// finish_source() when the source ends. Their zones can bind earlier flow points (lazy binding), so results cached on
// data_generation() (the viewer's flow-chain cache) must be invalidated.
// r5: data_generation changes when finish_source maps the deferred tail of a stream
TEST(ModelR5, R5DataGenerationChangesWhenFinishSourceMapsTheDeferredTailOfAStream) {
    const uint64_t H = P::make_flow_id(1, 31);
    Builder b;
    b.hello(1, 1.0, "r5-domain");
    b.clock(1000, 5000, 1700000000000001000ull);  // ticks != monotonic ns: events beyond tick 1000 wait
    b.str(1, "stage");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.begin_events(100);
    b.flow(2, H, 500, 0);  // covered by the clock log: mapped now, unbound (its zone is not there yet)
    b.end_events();
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 100, 2000);  // ends after the last ClockSync: deferred
    b.end_events();
    TraceModel m;
    const SourceId s = m.add_manual_source("r5 tail");
    r5_feed(m, s, b);
    ASSERT_EQ(m.flow_chain(H).size(), 1);
    ASSERT_FALSE(m.flow_chain(H)[0].bound);
    const uint64_t zones_before = m.total_zones();
    const uint64_t g0 = m.data_generation();
    m.ingest();
    ASSERT_EQ(m.data_generation(), g0);  // idle
    m.end_manual_source(s);              // the producer went away
    m.ingest_all();
    ASSERT_EQ(m.total_zones(), zones_before + 1);
    EXPECT_TRUE(m.flow_chain(H)[0].bound);
    EXPECT_NE(m.data_generation(), g0);
    const uint64_t g1 = m.data_generation();
    m.ingest();
    EXPECT_EQ(m.data_generation(), g1);  // a finished source is not finished again
}

// PROTOCOL 4: TrackEnd t = 0 means the track ended at an unknown time. It must count as ended (memory budget: fully
// evictable), a TrackDef re-sent afterwards does not revive it, and a save keeps it ended.
// r5: TrackEnd t = 0 ends a track at an unknown time
TEST(ModelR5, R5TrackEndT0EndsATrackAtAnUnknownTime) {
    constexpr uint64_t kFibers = 50, kAlive = 1000, kZones = ZoneLane::kBlockZones + 10;  // two blocks per lane
    Builder b = r5_preamble();
    auto fill = [&](uint64_t id, uint64_t t0) {
        b.track(id, P::TrackKind::Fiber, "task", 0, 100, 0);
        for (uint64_t z = 0; z < kZones; ++z) {
            if (z % 4000 == 0) b.begin_events(id);
            b.zone(1, 0, 1, 0, t0 + z * 100, t0 + z * 100 + 50);
            if (z % 4000 == 3999 || z == kZones - 1) b.end_events();
        }
    };
    fill(kAlive, 10000);  // never ended
    for (uint64_t f = 0; f < kFibers; ++f) {
        fill(2000 + f, 10000 + f * 7);
        b.track_end(2000 + f, f % 2 ? 0 : 10000 + f * 7 + kZones * 100);  // half of them: time unknown
    }
    b.track(2000, P::TrackKind::Fiber, "task renamed", 0, 100, 0);  // re-sent definition after the end
    TraceModel m;
    const SourceId s = m.add_manual_source("r5 ends");
    r5_feed(m, s, b);
    const Track* alive = m.find_track(0, kAlive);
    ASSERT_NE(alive, nullptr);
    EXPECT_FALSE(alive->ended);
    EXPECT_EQ(alive->t_end, kTimeMax);
    for (uint64_t f = 0; f < kFibers; ++f) {
        const Track* t = m.find_track(0, 2000 + f);
        ASSERT_NE(t, nullptr);
        EXPECT_TRUE(t->ended);
        EXPECT_EQ((t->t_end == kTimeMax), (f % 2 == 1));
    }
    EXPECT_EQ(m.find_track(0, 2000)->name, "task renamed");
    EXPECT_TRUE(m.find_track(0, 2000)->ended);

    // Saved and reloaded: the unknown end stays an (unknown) end.
    const svkt::test::TempPath tmp_path("test_reader_r5_trackend0.svkt");
    const std::string& path = tmp_path.str();
    std::string err;
    ASSERT_TRUE(save_svkt(m, path, &err));
    TraceModel r;
    ASSERT_TRUE(r.load_file(path, &err));
    for (uint64_t f = 0; f < kFibers; ++f) {
        const Track* t = r.find_track(0, 2000 + f);
        ASSERT_NE(t, nullptr);
        EXPECT_TRUE(t->ended);
        EXPECT_EQ((t->t_end == kTimeMax), (f % 2 == 1));
    }
    EXPECT_FALSE(r.find_track(0, kAlive)->ended);

    // Memory budget: ended tracks are evicted completely (also those whose end time is unknown) and their slots are
    // retired; live ones lose their data once the horizon passes it, but stay.
    // (A fiber whose TrackEnd lies after all data waits for a later pass: records deferred for clock samples could
    // still arrive for it.)
    const int64_t hi = m.stream(0).last_ns();
    m.evict_to(0);
    uint64_t waiting = 0;
    for (uint64_t f = 0; f < kFibers; ++f) {
        const Track* t = m.find_track(0, 2000 + f);
        if (!t) continue;
        EXPECT_GT(t->t_end, hi);
        EXPECT_EQ(t->zone_count(), 0);
        ++waiting;
    }
    EXPECT_LT(waiting, kFibers / 4);
    EXPECT_EQ(m.tracks_retired(), kFibers - waiting);
    EXPECT_EQ(m.retired_slots(), kFibers - waiting);
    EXPECT_EQ(m.find_track(0, kAlive), alive);
    EXPECT_EQ(alive->zone_count(), 0);
    EXPECT_EQ(m.total_zones(), 0);
}

// ---------------------------------------------------------------------------------------------------------------
// The same ingest-epoch rule for instants, messages, frame marks and counter samples (BlockSeries::flush): items of
// one epoch closer than the dedupe tolerance are distinct events, also when a frame boundary (ingest() call) falls
// between them; re-sent copies of another epoch are still dropped.
// ---------------------------------------------------------------------------------------------------------------
namespace {

enum class SeriesKind { Instant, Counter, Message, Frame };
constexpr SeriesKind kSeriesKinds[] = {SeriesKind::Instant, SeriesKind::Counter, SeriesKind::Message,
                                       SeriesKind::Frame};
const char* series_kind_name(SeriesKind k) {
    switch (k) {
        case SeriesKind::Instant: return "instant";
        case SeriesKind::Counter: return "counter";
        case SeriesKind::Message: return "message";
        case SeriesKind::Frame: return "frame";
    }
    return "?";
}

// One item of the kind at local time t: every item of a test is equal but for t (a tight loop).
void r5_item(Builder& b, SeriesKind k, uint64_t t) {
    b.begin_events(100);
    switch (k) {
        case SeriesKind::Instant: b.instant(1, 1, 1, t); break;
        case SeriesKind::Counter: b.counter(1, t, 2.0); break;
        case SeriesKind::Message: b.message(t, "tick"); break;
        case SeriesKind::Frame: b.frame(1, t); break;
    }
    b.end_events();
}

size_t r5_items(const TraceModel& m, SeriesKind k) {
    if (m.streams().empty()) return 0;
    const Stream& s = m.stream(0);
    switch (k) {
        case SeriesKind::Instant: {
            const Track* t = m.find_track(0, 100);
            return t ? t->instants().size() : 0;
        }
        case SeriesKind::Counter: return s.counters().empty() ? 0 : s.counters()[0].samples().size();
        case SeriesKind::Message: return s.messages().size();
        case SeriesKind::Frame: return s.frame_sets().empty() ? 0 : s.frame_sets()[0].marks.size();
    }
    return 0;
}

}  // namespace

// r5: distinct late instants / messages / frames / counter samples split across ingests are all kept
TEST(ModelR5, R5DistinctLateInstantsMessagesFramesCounterSamplesSplitAcrossIngestsAreAllKept) {
    for (SeriesKind k : kSeriesKinds) {
        SCOPED_TRACE(series_kind_name(k));
        TraceModel m;
        const SourceId s = m.add_manual_source("r5");
        Builder b = r5_preamble();
        r5_item(b, k, 5000);  // the newest item (another OS thread's chunk arrived first)
        r5_item(b, k, 1000);
        r5_feed(m, s, b);
        ASSERT_EQ(r5_items(m, k), 2);
        // Next frame (a separate ingest): 600 ns after the item at 1000, late.
        Builder c;
        r5_item(c, k, 1600);
        r5_feed(m, s, c);
        EXPECT_EQ(r5_items(m, k), 3);
        // ... and more, each in its own ingest, even 1 ns apart.
        for (uint64_t t : {1601ull, 1602ull, 999ull}) {
            Builder d;
            r5_item(d, k, t);
            r5_feed(m, s, d);
        }
        EXPECT_EQ(r5_items(m, k), 6);
        EXPECT_EQ(m.stream(0).duplicates_dropped(), 0);
    }
}

// r5: control - the same instants / messages / frames / counter samples in one ingest are kept
TEST(ModelR5, R5ControlTheSameInstantsMessagesFramesCounterSamplesInOneIngestAreKept) {
    for (SeriesKind k : kSeriesKinds) {
        SCOPED_TRACE(series_kind_name(k));
        TraceModel m;
        const SourceId s = m.add_manual_source("r5");
        Builder b = r5_preamble();
        r5_item(b, k, 5000);
        r5_item(b, k, 1000);
        r5_item(b, k, 1600);
        r5_feed(m, s, b);
        EXPECT_EQ(r5_items(m, k), 3);
    }
}

// r5: re-sent instants / messages / frames / counter samples of a new connection are still deduplicated
TEST(ModelR5, R5ReSentInstantsMessagesFramesCounterSamplesOfANewConnectionAreStillDeduplicated) {
    for (SeriesKind k : kSeriesKinds) {
        SCOPED_TRACE(series_kind_name(k));
        TraceModel m;
        const SourceId s1 = m.add_manual_source("r5 first connection");
        Builder b = r5_preamble();
        b.history_begin(0);
        b.history_end();
        r5_item(b, k, 5000);
        r5_item(b, k, 1000);
        r5_item(b, k, 1600);
        r5_feed(m, s1, b);
        m.end_manual_source(s1);
        m.ingest_all();
        ASSERT_EQ(r5_items(m, k), 3);

        // Reconnect: the new connection re-sends its history (mapped up to 40 ns apart), one copy per ingest, then
        // a new item.
        const SourceId s2 = m.add_manual_source("r5 second connection");
        Builder h;
        r5_defs(h);
        h.history_begin(0);
        r5_feed(m, s2, h);
        for (uint64_t t : {1040ull, 1600ull, 1570ull}) {  // tolerance copy, exact copy, tolerance copy
            Builder d;
            r5_item(d, k, t);
            r5_feed(m, s2, d);
        }
        Builder e;
        r5_item(e, k, 4970);  // tolerance copy
        e.history_end();
        r5_item(e, k, 9000);  // new (live)
        r5_feed(m, s2, e);
        EXPECT_EQ(m.streams().size(), 1);
        EXPECT_EQ(r5_items(m, k), 4);
        EXPECT_EQ(m.stream(0).duplicates_dropped(), 4);
    }
}

// r5: HistoryBegin starts a new epoch for instants / messages / frames / counter samples
TEST(ModelR5, R5HistoryBeginStartsANewEpochForInstantsMessagesFramesCounterSamples) {
    for (SeriesKind k : kSeriesKinds) {
        SCOPED_TRACE(series_kind_name(k));
        TraceModel m;
        const SourceId s = m.add_manual_source("r5");
        Builder b = r5_preamble();
        r5_item(b, k, 5000);
        r5_item(b, k, 1000);
        r5_feed(m, s, b);
        Builder r;
        r.history_begin(0);
        r5_item(r, k, 1000 + 40);  // re-sent copy within the tolerance
        r.history_end();
        r5_feed(m, s, r);
        EXPECT_EQ(r5_items(m, k), 2);
        // Distinct late items of the new epoch, closer than the tolerance and each in its own ingest, are kept.
        for (uint64_t t : {3000ull, 3010ull}) {
            Builder d;
            r5_item(d, k, t);
            r5_feed(m, s, d);
        }
        EXPECT_EQ(r5_items(m, k), 4);
    }
}
