// Clock mapping, ping estimation and LOD helper correctness (vs brute force).
#include "builder.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/clock.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>
#include <svkt/reader/series.hpp>
#include <svkt/reader/wall_clock.hpp>

#include <algorithm>
#include <random>

using namespace svkt::reader;
using svkt::test::Builder;
namespace P = svkt::proto;

// clock: piecewise-linear mapping, extrapolation, single sample, no sample
TEST(ClockLod, ClockPiecewiseLinearMappingExtrapolationSingleSampleNoSample) {
    ClockMap c;
    c.set_ns_per_tick(0.5);
    EXPECT_EQ(c.to_ns(1000), 500);  // no samples: ticks * ns_per_tick
    c.add({1000, 10000, 0});
    EXPECT_FALSE(c.synchronized());
    EXPECT_EQ(c.to_ns(1000), 10000);
    EXPECT_EQ(c.to_ns(3000), 11000);  // single sample: anchored, Hello.ns_per_tick
    EXPECT_EQ(c.to_ns(0), 9500);
    c.add({3000, 12000, 0});  // slope 1.0 on [1000, 3000)
    c.add({5000, 16000, 0});  // slope 2.0 on [3000, 5000)
    EXPECT_TRUE(c.synchronized());
    EXPECT_EQ(c.to_ns(1000), 10000);
    EXPECT_EQ(c.to_ns(2000), 11000);
    EXPECT_EQ(c.to_ns(3000), 12000);
    EXPECT_EQ(c.to_ns(4000), 14000);
    EXPECT_EQ(c.to_ns(5000), 16000);
    EXPECT_EQ(c.to_ns(6000), 18000);  // extrapolated from the last segment
    EXPECT_EQ(c.to_ns(0), 9000);      // extrapolated from the first segment
    // Cache must not break random access order.
    EXPECT_EQ(c.to_ns(2500), 11500);
    EXPECT_EQ(c.to_ns(4500), 15000);
    EXPECT_EQ(c.to_ns(1500), 10500);
    // Inverse mapping.
    EXPECT_EQ(c.to_ticks(14000), 4000);
    // Duplicates and non-monotonic samples are rejected.
    EXPECT_FALSE(c.add({3000, 12000, 0}));
    EXPECT_FALSE(c.add({4000, 11000, 0}));
    EXPECT_EQ(c.size(), 3);
    // Samples inserted out of order end up sorted.
    ClockMap d;
    d.add({5000, 16000, 7});
    d.add({1000, 10000, 3});
    d.add({3000, 12000, 5});
    EXPECT_EQ(d.to_ns(4000), 14000);
    EXPECT_EQ(d.realtime_offset_ns(), 7 - 16000);
    // Nonsense ns_per_tick is ignored.
    ClockMap e;
    e.set_ns_per_tick(-3);
    EXPECT_EQ(e.ns_per_tick(), 1.0);
}

// clock: TSC-like large tick values keep precision
TEST(ClockLod, ClockTSCLikeLargeTickValuesKeepPrecision) {
    ClockMap c;
    const uint64_t base = 9'000'000'000'000'000ull;
    c.add({base, 1'000'000'000'000ull, 0});
    c.add({base + 3'000'000'000ull, 1'000'000'000'000ull + 1'000'000'000ull, 0});  // 3 GHz
    EXPECT_EQ(c.to_ns(base + 3), 1'000'000'000'001ll);
    EXPECT_EQ(c.to_ns(base + 1'500'000'000ull), 1'000'000'000'000ll + 500'000'000ll);
}

// clock: 1 ns resolution after a long producer uptime (monotonic ns beyond 2^53)
TEST(ClockLod, Clock1NsResolutionAfterALongProducerUptimeMonotonicNsBeyond253) {
    // 2^55 ns is 417 days of uptime: a double holds such a value only to a multiple of 8 ns. The mapping keeps
    // the sample's monotonic ns as an integer and puts only the delta through double.
    const uint64_t mono = (1ull << 55) + 1;
    // Identity clock (Python client, re-saved files): two samples, one sample and none.
    ClockMap two, one, none;
    two.add({mono, mono, 0});
    two.add({mono + 1'000'000'000ull, mono + 1'000'000'000ull, 0});
    one.add({mono, mono, 0});
    for (uint64_t k = 0; k < 40; ++k) {
        const uint64_t t = mono + 1000 + k;
        EXPECT_EQ(two.to_ns(t), int64_t(t));
        EXPECT_EQ(one.to_ns(t), int64_t(t));
        EXPECT_EQ(none.to_ns(t), int64_t(t));
        EXPECT_EQ(two.to_ticks(int64_t(t)), t);
        EXPECT_EQ(one.to_ticks(int64_t(t)), t);
    }
    // Before the first sample (extrapolated) too.
    EXPECT_EQ(two.to_ns(mono - 3), int64_t(mono - 3));
    EXPECT_EQ(one.to_ns(mono - 3), int64_t(mono - 3));
    // A 3 GHz tick counter whose samples sit at that uptime: 3 ticks are 1 ns.
    ClockMap tsc;
    const uint64_t tb = 9'000'000'000'000'000ull;
    tsc.add({tb, mono, 0});
    tsc.add({tb + 3'000'000'000ull, mono + 1'000'000'000ull, 0});
    for (uint64_t k = 0; k < 40; ++k) EXPECT_EQ(tsc.to_ns(tb + 3000 + 3 * k), int64_t(mono + 1000 + k));
    // Results stay monotonic across the segment start, also for deltas that are not whole ns.
    int64_t prev = tsc.to_ns(tb - 100);
    for (uint64_t t = tb - 99; t < tb + 100; ++t) {
        const int64_t cur = tsc.to_ns(t);
        EXPECT_GE(cur, prev);
        prev = cur;
    }
}

// clock: the cached segment's inline path at its limits
TEST(ClockLod, ClockTheCachedSegmentsInlinePathAtItsLimits) {
    // Saturation just above a segment base near the top of int64.
    const uint64_t big = uint64_t(kTimeMax) - 1000;
    ClockMap top;
    top.add({0, big, 0});
    top.add({1000, big + 500, 0});  // slope 0.5
    EXPECT_EQ(top.to_ns(1000), int64_t(big + 500));
    EXPECT_EQ(top.to_ns(2000), kTimeMax);  // exactly big + 1000
    EXPECT_EQ(top.to_ns(1999), kTimeMax - 1);
    EXPECT_EQ(top.to_ns(2002), kTimeMax);  // saturates
    EXPECT_EQ(top.to_ns(~0ull), kTimeMax);
    // A (wire) base beyond int64 takes the general path and is clamped.
    ClockMap wire;
    wire.add({0, ~0ull - 10, 0});
    wire.add({10, ~0ull - 5, 0});
    EXPECT_EQ(wire.to_ns(5), kTimeMax);
    // A single sample: the cached segment follows set_ns_per_tick, a second sample and clear().
    ClockMap one;
    one.add({1000, 5000, 0});
    EXPECT_EQ(one.to_ns(3000), 7000);
    one.set_ns_per_tick(0.4);
    EXPECT_EQ(one.to_ns(3000), 5800);
    EXPECT_EQ(one.to_ns(1001), 5000);  // floor(0.4)
    EXPECT_EQ(one.to_ns(999), 4999);   // floor(-0.4): monotonic across the sample
    one.add({2000, 5500, 0});          // slope 0.5
    EXPECT_EQ(one.to_ns(3000), 6000);
    EXPECT_EQ(one.to_ns(1001), 5000);
    one.clear();
    EXPECT_EQ(one.to_ns(3001), 1200);  // no samples: ticks * ns_per_tick, truncated
}

// ping estimator: min RTT, freeze after history, explicit refinement
TEST(ClockLod, PingEstimatorMinRTTFreezeAfterHistoryExplicitRefinement) {
    PingEstimator p;
    EXPECT_FALSE(p.has_estimate());
    p.add(1000, 1000 + 400000, 5000000000ull + 1000 + 200000);  // rtt 400us, symmetric -> offset 5e9
    EXPECT_TRUE(p.has_estimate());
    EXPECT_EQ(p.best().offset_ns, 5000000000ll);
    p.add(2000000, 2000000 + 100000, 5000000000ull + 2000000 + 90000);  // rtt 100us, asymmetric by 40us
    EXPECT_EQ(p.best().rtt_ns, 100000);
    EXPECT_EQ(p.best().offset_ns, 5000000000ll + 40000);
    EXPECT_FALSE(p.frozen());
    p.history_done();
    for (int i = 0; i < 4; ++i)
        p.add(3000000 + i * 1000000, 3000000 + i * 1000000 + 200000, 5000000000ull + 3000000 + i * 1000000 + 100000);
    EXPECT_TRUE(p.frozen());
    EXPECT_EQ(p.current().rtt_ns, 100000);
    // A much better sample later is only offered.
    p.add(9000000, 9000000 + 10000, 5000000000ull + 9000000 + 5000 + 30000);
    EXPECT_EQ(p.current().rtt_ns, 100000);
    EXPECT_TRUE(p.refinement_available());
    auto v = p.apply_refinement();
    EXPECT_EQ(v.rtt_ns, 10000);
    EXPECT_EQ(p.current().offset_ns, 5000000000ll + 30000);
    EXPECT_FALSE(p.refinement_available());
}

TEST(ClockLod, AlignmentHelpers) {
    EXPECT_TRUE(same_clock_domain("a", 100, "a", 100 + 49'000'000));
    EXPECT_FALSE(same_clock_domain("a", 100, "a", 100 + 51'000'000));
    EXPECT_FALSE(same_clock_domain("a", 0, "b", 0));
    EXPECT_FALSE(same_clock_domain("", 0, "", 0));
    // Windows "<MachineGuid>-<boot seconds>": a +-1 s rounding flip is tolerated, the 50 ms realtime check decides.
    EXPECT_TRUE(same_clock_domain("guid-1700000000", 100, "guid-1700000001", 100 + 1'000'000));
    EXPECT_TRUE(same_clock_domain("guid-1700000001", 100, "guid-1700000000", 100));
    EXPECT_FALSE(same_clock_domain("guid-1700000000", 100, "guid-1700000002", 100));
    EXPECT_FALSE(same_clock_domain("guid-1700000000", 100, "guid-1700000001", 100 + 51'000'000));
    EXPECT_FALSE(same_clock_domain("guidA-1700000000", 100, "guidB-1700000000", 100));
    EXPECT_FALSE(same_clock_domain("guid-17000000x0", 100, "guid-1700000001", 100));
    EXPECT_EQ(realtime_alignment_offset(1000, 300), -700);
}

// ---------------------------------------------------------------------------------------------------------------
// LOD helper vs brute force
// ---------------------------------------------------------------------------------------------------------------
namespace {

ZoneLane make_lane(std::mt19937_64& rng, size_t n) {
    ZoneLane lane;
    std::vector<Zone> zs, conflicts, dups;
    int64_t t = 0;
    for (size_t i = 0; i < n; ++i) {
        int64_t gap = int64_t(rng() % 4 == 0 ? rng() % 100000 : rng() % 50);
        int64_t dur = int64_t(rng() % 10 == 0 ? rng() % 1000000 : rng() % 200);
        Zone z;
        z.begin = t + gap;
        z.end = z.begin + dur;
        z.name = uint32_t(i);  // distinct, no duplicates
        z.loc = 1;
        zs.push_back(z);
        t = z.end;
    }
    lane.merge(zs, 0, conflicts, dups);
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(conflicts.empty()));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(dups.empty()));
    return lane;
}

void check_lod(const ZoneLane& lane, const std::vector<Zone>& all, int64_t t0, int64_t t1, int64_t min_ns) {
    std::vector<const Zone*> vis;
    for (const Zone& z : all)
        if (z.end >= t0 && z.begin <= t1) vis.push_back(&z);
    std::vector<LodItem> items;
    lane.for_each_lod(t0, t1, min_ns, [&](const LodItem& it) { items.push_back(it); });
    size_t k = 0;
    for (const LodItem& it : items) {
        SVKT_THROW_ON_FAILURE(EXPECT_GE(it.count, 1));
        SVKT_THROW_ON_FAILURE(EXPECT_LE(k + it.count, vis.size()));
        EXPECT_EQ(it.begin, vis[k]->begin);
        SVKT_THROW_ON_FAILURE(EXPECT_NE(it.zone, nullptr));
        EXPECT_EQ(*it.zone, *vis[k]);
        int64_t end = vis[k]->end;
        if (it.count > 1) {
            for (uint64_t c = 0; c < it.count; ++c) {
                const Zone* z = vis[k + c];
                EXPECT_LT(z->duration(), min_ns);  // only sub-threshold zones are merged
                if (c > 0) {
                    EXPECT_LT(z->begin, end + min_ns);
                }  // gaps inside a run are < 1 px
                end = std::max(end, z->end);
            }
        }
        EXPECT_EQ(it.end, end);
        k += it.count;
    }
    EXPECT_EQ(k, vis.size());  // every visible zone is represented exactly once
    // Output size is bounded by the pixel count (plus wide zones, each at least one pixel).
    const double pixels = (double(t1) - double(t0)) / double(min_ns) + 1;
    size_t singles_wide = 0;
    for (const LodItem& it : items)
        if (it.count == 1 && it.end - it.begin >= min_ns) ++singles_wide;
    EXPECT_LE(double(items.size()), 2 * pixels + 2 + double(singles_wide));
}

}  // namespace

// lod: merged runs and visible ranges match brute force
TEST(ClockLod, LodMergedRunsAndVisibleRangesMatchBruteForce) {
    std::mt19937_64 rng(99);
    ZoneLane lane = make_lane(rng, 200000);  // > 12 blocks
    std::vector<Zone> all;
    for (const auto& b : lane.blocks()) all.insert(all.end(), b.z.begin(), b.z.end());
    ASSERT_GT(lane.blocks().size(), 10);
    const int64_t lo = all.front().begin, hi = all.back().end;
    for (int iter = 0; iter < 40; ++iter) {
        int64_t span = hi - lo;
        int64_t w = std::max<int64_t>(1, span >> (rng() % 20));
        int64_t a = lo - 1000 + int64_t(rng() % uint64_t(span + 2000));
        int64_t b = a + w;
        int64_t px = std::max<int64_t>(1, w / int64_t(100 + rng() % 2000));
        check_lod(lane, all, a, b, px);
    }
    check_lod(lane, all, lo, hi, (hi - lo) / 1920);
    check_lod(lane, all, kTimeMin, kTimeMax, int64_t(1) << 40);
    // visible-range helper
    for (int iter = 0; iter < 50; ++iter) {
        int64_t a = lo + int64_t(rng() % uint64_t(hi - lo)), b = a + int64_t(rng() % 1000000);
        size_t brute = 0, fast = 0;
        for (const Zone& z : all)
            if (z.end >= a && z.begin <= b) ++brute;
        lane.for_each_visible(a, b, [&](const Zone&) { ++fast; });
        EXPECT_EQ(fast, brute);
        // find_containing vs brute force
        const Zone* c = lane.find_containing(a);
        const Zone* bc = nullptr;
        for (const Zone& z : all)
            if (z.begin <= a && z.end >= a) bc = &z;
        EXPECT_EQ((c == nullptr), (bc == nullptr));
        if (c && bc) {
            EXPECT_EQ(*c, *bc);
        }
    }
}

// lod: full-width sweep cost is bounded by pixels, not zones
TEST(ClockLod, LodFullWidthSweepCostIsBoundedByPixelsNotZones) {
    // 1M tiny zones; a 2000 px view of everything must produce few items.
    ZoneLane lane;
    std::vector<Zone> zs, c, d;
    for (int i = 0; i < 1000000; ++i) {
        Zone z;
        z.begin = int64_t(i) * 100;
        z.end = z.begin + 50;
        z.loc = 1;
        z.name = uint32_t(i);
        zs.push_back(z);
    }
    lane.merge(zs, 0, c, d);
    ASSERT_EQ(lane.size(), 1000000);
    uint64_t items = 0, covered = 0;
    lane.for_each_lod(0, 100000000, 100000000 / 2000, [&](const LodItem& it) {
        ++items;
        covered += it.count;
    });
    EXPECT_LE(items, 4);  // one dense run
    EXPECT_EQ(covered, 1000000);
}

// instants: clustered iteration
TEST(ClockLod, InstantsClusteredIteration) {
    BlockSeries<Instant> s;
    for (int i = 0; i < 10000; ++i) {
        Instant e;
        e.t = int64_t(i) * 10;
        e.name = uint32_t(i);
        s.push(e);
    }
    s.flush(0);
    uint64_t total = 0, clusters = 0;
    s.for_each_cluster(0, 100000, 1000, [&](const Instant& first, int64_t tf, int64_t tl, uint64_t n) {
        EXPECT_EQ(first.t, tf);
        EXPECT_LT(tl - tf, 1000);
        total += n;
        ++clusters;
    });
    EXPECT_EQ(total, 10000);
    EXPECT_EQ(clusters, 100);
}

// series: out-of-order flush, near-duplicate handling and eviction
TEST(ClockLod, SeriesOutOfOrderFlushNearDuplicateHandlingAndEviction) {
    BlockSeries<Instant> s;
    for (int i = 0; i < 9000; ++i) {
        Instant e;
        e.t = int64_t(i) * 100;
        e.name = 1;
        EXPECT_TRUE(s.push(e));  // same name every 100 ns: tight loop, all distinct
    }
    EXPECT_EQ(s.size(), 9000);
    // Re-sent copies (another ingest epoch, with 30 ns mapping drift) of stored items are duplicates; new
    // interleaved ones are not.
    for (int i = 100; i < 200; ++i) {
        Instant e;
        e.t = int64_t(i) * 100 + 30;
        e.name = 1;
        e.epoch = 1;
        s.push(e);
        e.t = int64_t(i) * 100 + 50;
        e.name = 2;
        s.push(e);
    }
    std::vector<Instant> dups;
    s.flush(40, &dups);
    EXPECT_EQ(dups.size(), 100);
    EXPECT_EQ(s.size(), 9100);
    int64_t prev = kTimeMin;
    for (const auto& b : s.blocks())
        for (const auto& e : b) {
            EXPECT_GE(e.t, prev);
            prev = e.t;
        }
    EXPECT_EQ(s[5].t, 500);
    // The same drifted items from the stored items' own epoch are distinct events (a tight loop split across
    // ingests), not copies; an exact copy is a duplicate in any epoch.
    for (int i = 300; i < 310; ++i) {
        Instant e;
        e.t = int64_t(i) * 100 + 30;
        e.name = 1;
        s.push(e);
    }
    s.push(s[5]);
    dups.clear();
    s.flush(40, &dups);
    EXPECT_EQ(dups.size(), 1);
    EXPECT_EQ(s.size(), 9110);
    size_t before = s.size();
    EXPECT_TRUE(s.pop_front_block());
    EXPECT_EQ(s.size(), before - BlockSeries<Instant>::kBlockItems);
    EXPECT_EQ(s.lower_bound_index(0), 0);
}

// series: eviction by time keeps blocks, summaries and indices consistent
TEST(ClockLod, SeriesEvictionByTimeKeepsBlocksSummariesAndIndicesConsistent) {
    // Zone every 100 ns, 50 ns long; every third one Important, every 1000th a (level 0) fiber slice.
    ZoneLane l;
    constexpr int N = int(ZoneLane::kBlockZones) * 2 + 7000;
    for (int i = 0; i < N; ++i) {
        Zone z;
        z.begin = int64_t(i) * 100;
        z.end = z.begin + 50;
        z.level = i % 3 == 0 ? 2 : 0;
        z.flags = i % 1000 == 0 ? zflags::FiberSlice : uint8_t(0);
        if (i % 7 == 0) z.flags |= zflags::severity_bits(svkt::proto::Severity::Warning);
        ASSERT_EQ(l.append(z, 0), ZoneLane::AddResult::Appended);
    }
    auto check_consistent = [&](const ZoneLane& lane) {
        uint64_t idx = 0;
        int64_t prev = kTimeMin;
        for (size_t bi = 0; bi < lane.blocks().size(); ++bi) {
            const ZoneLane::Block& b = lane.blocks()[bi];
            SVKT_THROW_ON_FAILURE(EXPECT_FALSE(b.z.empty()));
            EXPECT_EQ(b.groups.size(), (b.z.size() + ZoneLane::kGroupZones - 1) / ZoneLane::kGroupZones);
            int64_t mn = kTimeMax, mx = kTimeMin;
            uint8_t lvl = 0, sev = 0;
            for (size_t i = 0; i < b.z.size(); ++i) {
                const Zone& z = b.z[i];
                EXPECT_GE(z.begin, prev);
                prev = z.begin;
                mn = std::min(mn, z.begin);
                mx = std::max(mx, z.end);
                lvl = std::max(lvl, z.level);
                sev = std::max(sev, uint8_t(z.severity()));
                EXPECT_EQ(lane.index_of(ZoneLane::Pos{uint32_t(bi), uint32_t(i)}), idx);
                EXPECT_EQ(lane.pos_of(idx), (ZoneLane::Pos{uint32_t(bi), uint32_t(i)}));
                ++idx;
            }
            EXPECT_EQ(b.min_begin, mn);
            EXPECT_EQ(b.max_end, mx);
            EXPECT_EQ(b.max_level, lvl);
            EXPECT_EQ(b.max_severity, sev);
        }
        EXPECT_EQ(idx, lane.size());
    };
    // Below Important, before zone 10000: the Important zones and the fiber slices stay.
    std::vector<Zone> out;
    size_t expect = 0;
    for (int i = 0; i < 10000; ++i) expect += (i % 3 != 0 && i % 1000 != 0) ? 1 : 0;
    EXPECT_EQ(l.evict_before(int64_t(10000) * 100, 2, &out), expect);
    EXPECT_EQ(out.size(), expect);
    EXPECT_EQ(l.size(), size_t(N) - expect);
    for (const Zone& z : out) EXPECT_TRUE((z.level < 2 && (z.flags & zflags::FiberSlice) == 0 && z.end < 1000000));
    check_consistent(l);
    EXPECT_EQ(l.find_containing(998 * 100 + 10), nullptr);    // zone 998 (level 0) went
    ASSERT_NE(l.find_containing(996 * 100 + 10), nullptr);    // zone 996 (Important) stayed
    ASSERT_NE(l.find_containing(10001 * 100 + 10), nullptr);  // after the horizon: untouched
    // Again with nothing left to remove there: a no-op.
    EXPECT_EQ(l.evict_before(int64_t(10000) * 100, 2), 0);
    // Everything that ended before zone 20000 began (the zone ending exactly at the horizon stays).
    out.clear();
    EXPECT_GT(l.evict_before(int64_t(20000) * 100 - 50, ZoneLane::kEvictAll, &out), 0);
    ASSERT_FALSE(l.empty());
    EXPECT_EQ(l.first_begin(), int64_t(19999) * 100);
    EXPECT_EQ(l.size(), size_t(N - 19999));
    check_consistent(l);
    size_t n = 0;
    l.for_each_visible(kTimeMin, kTimeMax, [&](const Zone&) { ++n; });
    EXPECT_EQ(n, l.size());
    // All of it, then appending again works.
    EXPECT_EQ(l.evict_before(kTimeMax, ZoneLane::kEvictAll), size_t(N - 19999));
    EXPECT_TRUE(l.empty());
    EXPECT_TRUE(l.blocks().empty());
    Zone z;
    z.begin = 5;
    z.end = 6;
    EXPECT_EQ(l.append(z, 0), ZoneLane::AddResult::Appended);
    check_consistent(l);

    // BlockSeries: filtered in place, block severities and indices follow, empty blocks go.
    BlockSeries<Instant> s;
    for (int i = 0; i < 4096 * 3; ++i) {
        Instant e;
        e.t = int64_t(i) * 10;
        e.level = i % 2 ? 2 : 0;
        if (i == 4 || i == 4101) e.flags = zflags::severity_bits(svkt::proto::Severity::Error);
        s.push(e);
    }
    const uint64_t gen = s.evict_generation();
    std::vector<Instant> gone;
    EXPECT_EQ(s.evict_before(4096 * 10 + 100, [](const Instant& e) { return e.level < 2; }, &gone), 2048 + 5);
    EXPECT_EQ(gone.size(), 2048 + 5);
    EXPECT_NE(s.evict_generation(), gen);
    EXPECT_EQ(s.size(), size_t(4096 * 3 - 2048 - 5));
    EXPECT_EQ(s.block_max_severity()[0], 0);                                      // its Error instant (4, level 0) went
    EXPECT_EQ(s.block_max_severity()[1], uint8_t(svkt::proto::Severity::Error));  // 4101 (Important) stayed
    EXPECT_EQ(s.lower_bound_index(0), 0);
    EXPECT_EQ(s[0].t, 10);
    // Everything before the third block: the first two blocks go whole.
    EXPECT_GT(s.evict_before(4096 * 2 * 10, [](const Instant&) { return true; }), 0);
    ASSERT_EQ(s.blocks().size(), 1);
    EXPECT_EQ(s.size(), 4096);
    EXPECT_EQ(s[0].t, 4096 * 2 * 10);
    EXPECT_EQ(s.lower_bound_index(4096 * 2 * 10 + 15), 2);
}

// wall clock: nearest clock sample, wall-clock steps, model fallback
TEST(ClockLod, WallClockNearestClockSampleWallClockStepsModelFallback) {
    ClockMap c;
    EXPECT_EQ(c.realtime_offset_at(123), 0);
    // realtime - monotonic is 1000 for the first two samples, then the wall clock steps forward by 500.
    c.add({1000, 10000, 11000});
    c.add({2000, 20000, 21000});
    c.add({3000, 30000, 31500});
    EXPECT_EQ(c.realtime_offset_at(-5), 1000);     // before the first sample (negative local times too)
    EXPECT_EQ(c.realtime_offset_at(14999), 1000);  // nearer to the first
    EXPECT_EQ(c.realtime_offset_at(15000), 1000);  // tie: the earlier sample
    EXPECT_EQ(c.realtime_offset_at(24000), 1000);
    EXPECT_EQ(c.realtime_offset_at(26000), 1500);  // after the step
    EXPECT_EQ(c.realtime_offset_at(1000000), 1500);
    EXPECT_EQ(c.realtime_offset_ns(), 1500);

    // A stream in a foreign clock domain, saved with its clock log: wall clock follows its own samples.
    Builder b;
    b.hello(1, 1.0, "other-machine-1");
    b.clock(10000, 10000, 1700000000000010000ull);
    b.clock(20000, 20000, 1700000000000020000ull);
    b.clock(30000, 30000, 1700000000000030500ull);  // wall clock stepped by 500 ns
    b.track(100, P::TrackKind::Thread, "main", 1);
    b.zone_msg(100, 0, 0, 0, 11000, 12000);
    TraceModel m;
    SourceId s = m.add_manual_source("test");
    m.feed(s, 0, b.out.data(), b.out.size());
    m.end_manual_source(s);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 1);
    const Stream& st = m.stream(0);
    int64_t w = 0;
    ASSERT_TRUE(st.wall_clock_ns(11000, w));
    EXPECT_EQ(w, 1700000000000011000ll);
    ASSERT_TRUE(st.wall_clock_ns(29000, w));
    EXPECT_EQ(w, 1700000000000029500ll);
    uint32_t used = 99;
    EXPECT_EQ(m.timeline_wall_clock_ns(st.to_timeline(11000), &used), 1700000000000011000ll);
    EXPECT_EQ(used, 0);
    // No streams: the consumer's clock (the timeline is its monotonic clock).
    TraceModel empty;
    const int64_t now = static_cast<int64_t>(monotonic_ns());
    const int64_t wall = empty.timeline_wall_clock_ns(now, &used);
    EXPECT_EQ(used, UINT32_MAX);
    const int64_t real = static_cast<int64_t>(realtime_ns());
    EXPECT_LE(wall, real + 1000000000ll);
    EXPECT_GE(wall, real - 1000000000ll);
}

// wall clock: save_svkt keeps the clock log (steps and drift), thinned; no samples stay none
TEST(ClockLod, WallClockSaveSvktKeepsTheClockLogStepsAndDriftThinnedNoSamplesStayNone) {
    // Stream 1: a 2 GHz tick counter, a sample every 100 ms for 400 s, the wall clock drifting 10 ppm against the
    // monotonic clock and stepping forward by one hour after 100 s. Stream 2: no clock sample at all.
    constexpr uint64_t kN = 4000, kStep = 1000;
    constexpr uint64_t kHour = 3600'000'000'000ull, kEpoch = 1'700'000'000'000'000'000ull;
    Builder b1;
    b1.hello(1, 0.5, "other-machine-1");
    for (uint64_t i = 0; i < kN; ++i) {
        const uint64_t mono = 1'000'000'000ull + i * 100'000'000ull;
        b1.clock(2 * mono, mono, kEpoch + mono + i * 1000 + (i >= kStep ? kHour : 0));
    }
    b1.track(100, P::TrackKind::Thread, "main", 1);
    for (uint64_t k = 0; k < 400; ++k) {
        const uint64_t tb = 1'000'000'000ull + k * 1'000'000'000ull + 500'000'000ull;
        b1.zone_msg(100, 0, 0, 0, 2 * tb, 2 * (tb + 1000 + k));
    }
    Builder b2;
    b2.hello(2, 1.0, "other-machine-2");
    b2.track(200, P::TrackKind::Thread, "main", 1);
    b2.zone_msg(200, 0, 0, 0, 5000, 6000);
    TraceModel m;
    SourceId s1 = m.add_manual_source("one"), s2 = m.add_manual_source("two");
    m.feed(s1, 0, b1.out.data(), b1.out.size());
    m.feed(s2, 0, b2.out.data(), b2.out.size());
    m.end_manual_source(s1);
    m.end_manual_source(s2);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 2);
    ASSERT_EQ(m.stream(0).clock.size(), kN);
    ASSERT_TRUE(m.stream(1).clock.empty());

    const svkt::test::TempPath tmp_path("test_reader_clock_log.svkt");
    std::string err;
    ASSERT_TRUE(save_svkt(m, tmp_path.str(), &err));
    TraceModel r;
    ASSERT_TRUE(r.load_file(tmp_path.str(), &err));
    ASSERT_EQ(r.streams().size(), 2);
    const Stream& a = m.stream(0);
    const Stream& ra = r.stream(0);
    ASSERT_EQ(ra.info.instance_id, 1);
    EXPECT_LT(ra.clock.size(), kN / 10);  // thinned: 10 ppm drift is 100 us per 10 s
    EXPECT_GE(ra.clock.size(), 2 * 40);
    EXPECT_TRUE(ra.synchronized());
    EXPECT_EQ(ra.clock.realtime_offset_ns(), a.clock.realtime_offset_ns());
    EXPECT_EQ(ra.zone_count(), a.zone_count());
    EXPECT_EQ(ra.first_ns(), a.first_ns());
    EXPECT_EQ(ra.last_ns(), a.last_ns());
    int64_t worst = 0;
    for (int64_t t = 0; t < 42'000'000'000ll; t += 7'000'001) {
        int64_t w0 = 0, w1 = 0;
        ASSERT_TRUE(a.wall_clock_ns(t, w0));
        ASSERT_TRUE(ra.wall_clock_ns(t, w1));
        worst = std::max(worst, w1 > w0 ? w1 - w0 : w0 - w1);
    }
    EXPECT_LE(worst, 200'000);  // drift between kept samples; the one-hour step is where it was
    // Around the step: the nearest-sample rule switches between the same two samples as before the save.
    const int64_t before = 1'000'000'000ll + int64_t(kStep - 1) * 100'000'000ll;
    for (int64_t t : {before, before + 49'999'999, before + 50'000'001, before + 100'000'000}) {
        int64_t w0 = 0, w1 = 0;
        ASSERT_TRUE(a.wall_clock_ns(t, w0));
        ASSERT_TRUE(ra.wall_clock_ns(t, w1));
        EXPECT_EQ(w0, w1);
    }
    // No samples before the save: still none (no invented 1970 wall clock).
    const Stream& rb = r.stream(1);
    ASSERT_EQ(rb.info.instance_id, 2);
    EXPECT_TRUE(rb.clock.empty());
    int64_t w = 0;
    EXPECT_FALSE(rb.wall_clock_ns(5000, w));
    EXPECT_EQ(rb.first_ns(), 5000);
    EXPECT_EQ(rb.last_ns(), 6000);
}

// wall clock: formatting
TEST(ClockLod, WallClockFormatting) {
    EXPECT_EQ(format_wall_clock(0, 0, 3), "1970-01-01 00:00:00.000 UTC");
    EXPECT_EQ(format_wall_clock(1700000000123456789ll, 0, 3), "2023-11-14 22:13:20.123 UTC");
    EXPECT_EQ(format_wall_clock(1700000000123456789ll, 3600, 6), "2023-11-14 23:13:20.123456 +01:00");
    EXPECT_TRUE(format_wall_clock(1700000000123456789ll, -(5 * 3600 + 30 * 60), 9) ==
                "2023-11-14 16:43:20.123 456 789 -05:30");
    EXPECT_EQ(format_wall_clock(1700000000999999999ll, 0, 0, kWallTime), "22:13:20");  // truncated, not rounded
    EXPECT_EQ(format_wall_clock(1700000000000000000ll, 7200, 0, kWallDate), "2023-11-15");
    EXPECT_EQ(format_wall_clock(-1, 0, 3), "1969-12-31 23:59:59.999 UTC");
    EXPECT_EQ(format_wall_clock(951782400000000000ll, 0, 0, kWallDate), "2000-02-29");
    EXPECT_EQ(time_decimals_for_step(1), 9);
    EXPECT_EQ(time_decimals_for_step(1000), 6);
    EXPECT_EQ(time_decimals_for_step(250000000), 1);
    EXPECT_EQ(time_decimals_for_step(1000000000), 0);
    // The consumer's zone offset is a whole number of minutes within +-14 h.
    const int32_t tz = local_utc_offset_s(1700000000000000000ll);
    EXPECT_EQ(tz % 60, 0);
    EXPECT_GE(tz, -14 * 3600);
    EXPECT_LE(tz, 14 * 3600);
}
