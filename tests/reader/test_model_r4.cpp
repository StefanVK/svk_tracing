// Round 4 regressions: flow point dedupe of late points within one ingest, the model's data generation (lazy flow
// binding), per-track memory of many short-lived tracks.
#include "builder.hpp"

#include <doctest/doctest.h>
#include <svkt/reader/model.hpp>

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
    REQUIRE(t != nullptr);
    return *t;
}

}  // namespace

TEST_CASE("r4: distinct late flow steps closer than the tolerance in one ingest are all kept") {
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
    CHECK(m.flow_chain_size(F) == 5);
    CHECK(m.flow_chain(F).size() == 5);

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
    CHECK(m.flow_chain_size(F) == 5);
    // An exact copy of a point staged in the same ingest is dropped too (3000: late, but not near a stored step).
    Builder e;
    e.begin_events(100);
    e.flow(2, F, 3000);
    e.flow(2, F, 3000);
    e.end_events();
    r4_ingest(m, e, src);
    CHECK(m.flow_chain_size(F) == 6);
}

TEST_CASE("r4: late instants carrying flow steps keep their flow points") {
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
    CHECK(r4_track(m, 100).instants().size() == 5);
    CHECK(m.flow_chain_size(F) == 5);
}

TEST_CASE("r4: data_generation changes when data that can rebind flows is merged, not when idle") {
    const uint64_t F = P::make_flow_id(1, 9);
    Builder b = r4_preamble();
    b.begin_events(100);
    b.flow(2, F, 2000, 0);  // binds to the depth-0 zone around it, which arrives later
    b.zone(1, 0, 1, 0, 3000, 4000);
    b.end_events();
    TraceModel m;
    const SourceId src = r4_ingest(m, b);
    REQUIRE(m.flow_chain(F).size() == 1);
    CHECK_FALSE(m.flow_chain(F)[0].bound);
    const uint64_t g0 = m.data_generation();
    m.ingest();
    m.ingest();
    CHECK(m.data_generation() == g0);  // nothing new: cached results stay valid

    Builder c;
    c.begin_events(100);
    c.zone(1, 0, 1, 0, 1000, 2500);  // late zone (merged out of order)
    c.end_events();
    const uint32_t size_before = m.flow_chain_size(F);
    r4_ingest(m, c, src);
    CHECK(m.flow_chain_size(F) == size_before);  // the chain did not grow ...
    CHECK(m.flow_chain(F)[0].bound);             // ... but its binding changed
    CHECK(m.data_generation() != g0);
    const uint64_t g1 = m.data_generation();
    m.ingest();
    CHECK(m.data_generation() == g1);
    m.flush_pending();
    CHECK(m.data_generation() != g1);
    const uint64_t g2 = m.data_generation();
    m.clear();
    CHECK(m.data_generation() != g2);
}

TEST_CASE("r4: many short-lived tracks cost little model memory, and eviction releases their storage") {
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
        b.track_end(id, t0 + 900);
    }
    TraceModel m;
    r4_ingest(m, b);
    REQUIRE(m.tracks().size() == kTracks + 1);
    REQUIRE(m.total_zones() == kTracks * kZones);
    const size_t mem = m.memory_usage();
    const double per_track = double(mem) / double(kTracks);
    MESSAGE("model memory per short-lived track: " << per_track << " bytes (" << kZones << " zones, 1 instant)");
    // 5 zones and an instant are ~200 bytes of data; the first-block reservations used to add ~2.3 KiB per track.
    CHECK(per_track < 1500.0);

    // Ended tracks can be evicted completely; what is left per track is the Track object and its tables.
    m.evict_to(0);
    CHECK(m.total_zones() == 0);
    const double floor_per_track = double(m.memory_usage()) / double(kTracks);
    MESSAGE("model memory per track after evicting everything: " << floor_per_track << " bytes");
    CHECK(floor_per_track < 900.0);
    CHECK(floor_per_track < per_track * 0.75);
}
