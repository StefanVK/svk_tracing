// Robustness of the reader against adversarial / unusual input (review round 2): algorithmic complexity of the
// out-of-order paths, memory amplification, saturating time arithmetic and duplicate detection rules.
#include "builder.hpp"
#include "key_files.hpp"
#include "temp_path.hpp"
#include "../client/perf_gate.hpp"  // svkt_test::kUnoptimized, kSanitized

#include <gtest/gtest.h>
#include <svkt/auth.hpp>
#include <svkt/reader/auth.hpp>
#include <svkt/reader/clock.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/series.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

constexpr uint64_t kReal = 1700000000000000000ull;

// Seconds since t0 as an optimized build would take them: the hang guards below separate the fixed code (well
// below their limits in Release: 0.67 s of 5 s, Windows) from the quadratic code they guard against (several
// times above). An unoptimized or sanitizer build runs several times slower (g++ 13 Debug under load: 5.5 s).
double seconds_since(std::chrono::steady_clock::time_point t0) {
    constexpr double kSlowdown = svkt_test::kUnoptimized || svkt_test::kSanitized ? 4.0 : 1.0;
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / kSlowdown;
}

Builder preamble(uint64_t instance = 1) {
    Builder b;
    b.hello(instance, 1.0, "hardening-domain");
    b.clock(1000, 1000, kReal + 1000);
    b.clock(1000000000000ull, 1000000000000ull, kReal + 1000000000000ull);
    b.str(1, "outer");
    b.str(2, "inner");
    b.str(3, "key");
    b.str(4, "queue");
    b.loc(1, 1);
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

// Reference piecewise-linear mapping over sorted samples (same arithmetic as ClockMap::to_ns).
int64_t ref_to_ns(const std::vector<ClockSample>& v, uint64_t ticks) {
    size_t idx = 0;
    while (idx < v.size() && v[idx].ticks <= ticks) ++idx;  // first sample with ticks > t
    size_t seg = idx == 0 ? 0 : std::min(idx - 1, v.size() - 2);
    const ClockSample& a = v[seg];
    const ClockSample& b = v[seg + 1];
    const double slope = double(b.monotonic_ns - a.monotonic_ns) / double(b.ticks - a.ticks);
    const double d = ticks >= a.ticks ? double(ticks - a.ticks) : -double(a.ticks - ticks);
    // The base stays an integer; the delta is floored (ClockMap::to_ns, 1 ns resolution at any uptime).
    const double r = std::floor(d * slope);
    if (r >= 9.2e18) return kTimeMax;
    if (r <= -9.2e18) return kTimeMin;
    return sat_add(int64_t(a.monotonic_ns), int64_t(r));
}

// The documented BlockSeries::flush semantics with a brute-force duplicate scan (reference for the indexed lookup).
template <class T>
std::vector<T> ref_flush(std::vector<T> old, std::vector<T> pending, int64_t tol, size_t* ndups) {
    std::stable_sort(pending.begin(), pending.end(), [](const T& a, const T& b) { return a.t < b.t; });
    auto equal_tol = [&](const T& a, const T& b) {
        T c = b;
        c.t = a.t;
        const int64_t d = sat_sub(a.t, b.t);
        // Within the tolerance only across ingest epochs; exact copies in any.
        bool epoch_ok = true;
        if constexpr (requires(const T& v) { v.epoch; }) epoch_ok = d == 0 || a.epoch != b.epoch;
        return d <= tol && d >= -tol && a == c && epoch_ok;
    };
    std::vector<T> out;
    size_t i = 0, j = 0;
    bool have_last = false;
    T last{};
    *ndups = 0;
    while (i < old.size() || j < pending.size()) {
        if (j >= pending.size() || (i < old.size() && old[i].t <= pending[j].t)) {
            last = old[i++];
            have_last = true;
            out.push_back(last);
            continue;
        }
        const T& x = pending[j++];
        bool dup = have_last && x == last;
        for (size_t k = 0; k < old.size() && !dup; ++k) dup = equal_tol(old[k], x);
        if (dup) {
            ++*ndups;
            continue;
        }
        last = x;
        have_last = true;
        out.push_back(x);
    }
    return out;
}

template <class T, uint32_t K>
std::vector<T> items(const BlockSeries<T, K>& s) {
    std::vector<T> v;
    for (const auto& b : s.blocks()) v.insert(v.end(), b.begin(), b.end());
    return v;
}

std::vector<Zone> lane_zones(const ZoneLane& l) {
    std::vector<Zone> v;
    for (const auto& b : l.blocks()) v.insert(v.end(), b.z.begin(), b.z.end());
    return v;
}

bool zone_less_ref(const Zone& a, const Zone& b) { return a.begin != b.begin ? a.begin < b.begin : a.end < b.end; }
bool overlaps_ref(const Zone& a, const Zone& b) { return a.begin < b.end && b.begin < a.end; }
// The documented ZoneLane duplicate rule (ZoneLane::dup_of).
bool dup_of_ref(const Zone& a, const Zone& b, int64_t tol) {
    if (a.name != b.name || a.loc != b.loc || ((a.flags ^ b.flags) & (zflags::FiberSlice | zflags::SeverityMask)) != 0)
        return false;
    if (a.begin == b.begin && a.end == b.end) return true;
    const int64_t db = a.begin - b.begin, de = a.end - b.end;
    return overlaps_ref(a, b) && db <= tol && db >= -tol && de <= tol && de >= -tol;
}

// ZoneLane::merge with a brute-force duplicate scan over the old zones (the reference for its indexed lookup).
std::vector<Zone> ref_merge(const std::vector<Zone>& old, std::vector<Zone> batch, int64_t tol,
                            std::vector<Zone>& conflicts, size_t& ndups) {
    std::sort(batch.begin(), batch.end(), zone_less_ref);
    std::vector<Zone> out;
    ndups = 0;
    size_t i = 0, j = 0;
    while (i < old.size() || j < batch.size()) {
        if (j >= batch.size() || (i < old.size() && !zone_less_ref(batch[j], old[i]))) {
            out.push_back(old[i++]);
            continue;
        }
        const Zone& n = batch[j++];
        bool dup = false;
        int checked = 0;
        for (size_t k = out.size(); k-- > 0 && checked < 16 && !dup; ++checked) {
            if (out[k].end < n.begin - tol && out[k].begin < n.begin - tol) break;
            dup = dup_of_ref(out[k], n, tol);
        }
        for (size_t k = i; !dup && k < old.size() && old[k].begin <= n.begin + tol; ++k)
            dup = dup_of_ref(old[k], n, tol);
        if (dup) {
            ++ndups;
            continue;
        }
        if ((!out.empty() && overlaps_ref(out.back(), n)) || (i < old.size() && overlaps_ref(old[i], n))) {
            conflicts.push_back(n);
            continue;
        }
        out.push_back(n);
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// ClockMap (R2F-06)
// ---------------------------------------------------------------------------------------------------------------
// hardening: clock samples in any order give the same mapping as sorted ones
TEST(Hardening, ClockSamplesInAnyOrderGiveTheSameMappingAsSortedOnes) {
    std::mt19937_64 rng(7);
    std::vector<ClockSample> v;
    for (uint64_t i = 0; i < 3000; ++i)
        v.push_back(ClockSample{100000 + i * 1000 + rng() % 500, 50000 + i * 1003 + rng() % 400, kReal + i});
    ClockMap sorted, shuffled;
    for (const auto& s : v) EXPECT_TRUE(sorted.add(s));
    std::vector<ClockSample> sh = v;
    std::shuffle(sh.begin(), sh.end(), rng);
    for (const auto& s : sh) EXPECT_TRUE(shuffled.add(s));
    // Duplicates and samples that would make the mapping non-monotonic are rejected in either order.
    EXPECT_FALSE(shuffled.add(v[17]));
    EXPECT_FALSE(shuffled.add(ClockSample{v[17].ticks + 1, v[17].monotonic_ns, 0}));
    EXPECT_FALSE(shuffled.add(ClockSample{v[17].ticks + 1, v[18].monotonic_ns + 5, 0}));
    ASSERT_EQ(shuffled.size(), v.size());
    EXPECT_EQ(shuffled.back().ticks, v.back().ticks);
    EXPECT_EQ(shuffled.realtime_offset_ns(), sorted.realtime_offset_ns());
    std::vector<uint64_t> probes = {0, 1, v.front().ticks, v.back().ticks, v.back().ticks + 123456789, ~0ull};
    for (int k = 0; k < 20000; ++k) probes.push_back(rng() % (v.back().ticks + 200000));
    for (uint64_t t : probes) {
        const int64_t r = ref_to_ns(v, t);
        EXPECT_EQ(sorted.to_ns(t), r);
        EXPECT_EQ(shuffled.to_ns(t), r);
    }
    for (int k = 0; k < 2000; ++k) {
        const int64_t ns = int64_t(rng() % 4000000) - 100000;
        EXPECT_EQ(sorted.to_ticks(ns), shuffled.to_ticks(ns));
    }
    std::vector<ClockSample> walked;
    shuffled.for_each([&](const ClockSample& s) { walked.push_back(s); });
    ASSERT_EQ(walked.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i) EXPECT_EQ(walked[i].ticks, v[i].ticks);
}

// hardening: reverse-ordered clock samples are not quadratic
TEST(Hardening, ReverseOrderedClockSamplesAreNotQuadratic) {
    // Was O(n) memmove + O(n) slope rebuild per sample: ~10 s for 50k samples.
    const auto t0 = std::chrono::steady_clock::now();
    ClockMap c;
    const uint64_t n = 50000;
    for (uint64_t i = 0; i < n; ++i) c.add(ClockSample{2000000000ull - 1000 * i, 2000000000ull - 1000 * i, kReal});
    EXPECT_EQ(c.size(), n);
    EXPECT_EQ(c.to_ns(2000000000ull - 500), 2000000000ll - 500);
    EXPECT_LT(seconds_since(t0), 2.0);

    // The same through the model (ClockSync messages in decreasing order).
    Builder b;
    b.hello(9, 1.0, "rev-domain");
    for (uint64_t i = 0; i < n; ++i) b.clock(2000000000ull - 1000 * i, 2000000000ull - 1000 * i, kReal);
    const auto t1 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_EQ(m.stream(0).clock.size(), n);
    EXPECT_LT(seconds_since(t1), 2.0);
}

// hardening: ping refinement with extreme (wire) offsets
TEST(Hardening, PingRefinementWithExtremeWireOffsets) {
    PingEstimator p;
    // Frozen estimate: rtt 100, offset INT64_MAX - 10 (producer_mono - (send + recv) / 2, two's complement).
    const uint64_t big = uint64_t(1) << 63;
    for (size_t i = 0; i < PingEstimator::kFreezeTotal; ++i) p.add(0, 100, big + 39);
    ASSERT_TRUE(p.frozen());
    EXPECT_EQ(p.current().offset_ns, kTimeMax - 10);
    // A much better sample at the other end of the range (offset INT64_MIN + 5): the offsets differ by ~2^64, not
    // by the 16 ns a wrapping subtraction would give, so a refinement is offered.
    p.add(0, 40, big + 25);
    EXPECT_EQ(p.best().offset_ns, kTimeMin + 5);
    EXPECT_TRUE(p.refinement_available());
    EXPECT_EQ(p.apply_refinement().offset_ns, kTimeMin + 5);
}

// ---------------------------------------------------------------------------------------------------------------
// Saturating durations (R2F-09)
// ---------------------------------------------------------------------------------------------------------------
// hardening: zone durations and counter buckets saturate on extreme times
TEST(Hardening, ZoneDurationsAndCounterBucketsSaturateOnExtremeTimes) {
    Zone z;
    z.begin = -2882022283184963584ll;
    z.end = kTimeMax;
    EXPECT_EQ(z.duration(), kTimeMax);
    z.begin = kTimeMin;
    EXPECT_EQ(z.duration(), kTimeMax);
    z.end = z.begin;
    EXPECT_EQ(z.duration(), 0);
    ZoneLane lane;
    Zone w{kTimeMin, kTimeMax, 1, 1, 0, 0, 0, 0};
    EXPECT_EQ(lane.append(w, 0), ZoneLane::AddResult::Appended);
    EXPECT_EQ(lane.max_duration(), kTimeMax);
    EXPECT_NE(lane.find_containing(0), nullptr);

    // Through the model: a huge Hello.ns_per_tick with one clock sample maps ticks far below / above the sample to
    // kTimeMin / kTimeMax (clamped).
    Builder b;
    b.hello(5, 1e12, "extreme-domain");
    b.clock(10000000, 0, kReal);
    b.str(1, "z");
    b.str(4, "c");
    b.track(1, P::TrackKind::Thread, "t", 1);
    b.begin_events(1);
    b.zone(1, 0, 0, 1, 1, 20000000);
    b.counter(4, 1, 1.0);
    b.counter(4, 20000000, 2.0);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track* t = m.find_track(0, 1);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->lanes().size(), 1);
    ASSERT_EQ(t->lanes()[0].size(), 1);
    const Zone& mz = t->lanes()[0].blocks()[0].z[0];
    EXPECT_EQ(mz.begin, kTimeMin);
    EXPECT_EQ(mz.end, kTimeMax);
    EXPECT_EQ(mz.duration(), kTimeMax);
    StatsOptions so;
    so.clip = true;
    auto st = m.range_statistics(kTimeMin, kTimeMax, so);
    ASSERT_EQ(st.size(), 1);
    EXPECT_GT(st[0].total_ns, 0);
    EXPECT_GT(st[0].max_ns, 0);
    const CounterSeries& cs = m.stream(0).counters().at(0);
    uint64_t total = 0;
    cs.for_each_lod(kTimeMin, kTimeMax, 1000000,
                    [&](int64_t, int64_t, double, double, double, double, uint64_t n) { total += n; });
    EXPECT_EQ(total, 2);
    // Chrome JSON never gets a negative "dur".
    const svkt::test::TempPath tmp_path("test_hardening_extreme.json");
    const std::string& path = tmp_path.str();
    ChromeJsonExporter ex(m);
    ASSERT_TRUE(ex.write(path));
    const std::string json = svkt::test::read_file(tmp_path.path());
    EXPECT_EQ(json.find("\"dur\":-"), std::string::npos);
    EXPECT_NE(json.find("\"dur\":"), std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------
// BlockSeries duplicate lookup (R2F-05)
// ---------------------------------------------------------------------------------------------------------------
// hardening: many items at one timestamp merge without quadratic duplicate scans
TEST(Hardening, ManyItemsAtOneTimestampMergeWithoutQuadraticDuplicateScans) {
    const int64_t T = 1000000;
    const uint32_t n = 40000;
    {
        BlockSeries<Instant> s;
        for (uint32_t i = 0; i < n; ++i) EXPECT_TRUE(s.push(Instant{T, 1 + i, 0, 0, 0, 1, 0}));
        s.push(Instant{T - 1, 999999, 0, 0, 0, 1, 0});  // late: everything after it is staged
        for (uint32_t i = 0; i < n; ++i) s.push(Instant{T, 100000 + i, 0, 0, 0, 1, 0});
        std::vector<Instant> dups;
        const auto t0 = std::chrono::steady_clock::now();
        s.flush(1000, &dups);
        EXPECT_LT(seconds_since(t0), 1.0);  // was ~4 s
        EXPECT_TRUE(dups.empty());
        EXPECT_EQ(s.size(), 2 * n + 1);
    }
    {
        BlockSeries<CounterSample> s;
        for (uint32_t i = 0; i < n; ++i) s.push(CounterSample{T, double(i), 3});
        s.push(CounterSample{T - 1, -1, 3});
        for (uint32_t i = 0; i < n; ++i) s.push(CounterSample{T, double(n + i), 3});
        // Re-sent copies (another ingest epoch, slightly different mapping) of stored samples are still found.
        for (uint32_t i = 0; i < 100; ++i) s.push(CounterSample{T + 400, double(i * 7), 3, 1});
        std::vector<CounterSample> dups;
        const auto t0 = std::chrono::steady_clock::now();
        s.flush(1000, &dups);
        EXPECT_LT(seconds_since(t0), 1.0);  // was ~6 s
        EXPECT_EQ(dups.size(), 100);
        EXPECT_EQ(s.size(), 2 * n + 1);
    }
}

// hardening: indexed duplicate lookup equals the brute-force rule
TEST(Hardening, IndexedDuplicateLookupEqualsTheBruteForceRule) {
    std::mt19937_64 rng(11);
    for (int round = 0; round < 40; ++round) {
        const int64_t span = round % 2 ? 3000 : 200000;  // dense rounds force the indexed path
        const int64_t tol = round % 3 == 0 ? 0 : 1000;
        std::vector<CounterSample> stored, pending;
        for (int i = 0; i < 600; ++i)
            stored.push_back(CounterSample{int64_t(rng() % uint64_t(span)), double(rng() % 5), uint32_t(rng() % 3)});
        std::sort(stored.begin(), stored.end(), [](const auto& a, const auto& b) { return a.t < b.t; });
        for (int i = 0; i < 400; ++i) {
            // Stored items are of epoch 0. Re-sent copies (shifted within / beyond tol) come mostly from another
            // epoch; some from the same one, where only exact copies count.
            if (rng() % 2) {
                CounterSample c = stored[rng() % stored.size()];
                c.t += int64_t(rng() % 2500) - 1250;
                c.epoch = rng() % 4 ? 1 : 0;
                pending.push_back(c);
            } else {
                pending.push_back(CounterSample{int64_t(rng() % uint64_t(span)), double(rng() % 5), uint32_t(rng() % 3),
                                                uint16_t(rng() % 2)});
            }
        }
        BlockSeries<CounterSample, 64> s;  // small blocks: the stored tail spans several blocks
        for (const auto& c : stored) s.push(c);
        // Stage everything after the stored data (as late arrivals do).
        for (const auto& c : pending) s.pending.push_back(c);
        std::vector<CounterSample> dups;
        s.flush(tol, &dups);
        size_t ref_dups = 0;
        // push() drops exact repeats of the last stored item; mirror that for the reference input.
        std::vector<CounterSample> stored_kept;
        for (const auto& c : stored)
            if (stored_kept.empty() || !(stored_kept.back() == c)) stored_kept.push_back(c);
        auto expect = ref_flush(stored_kept, pending, tol, &ref_dups);
        auto got = items(s);
        EXPECT_EQ(dups.size(), ref_dups);
        ASSERT_EQ(got.size(), expect.size());
        bool same = true;
        for (size_t i = 0; i < got.size(); ++i) same = same && got[i] == expect[i];
        EXPECT_TRUE(same);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Counters of several threads (R2NU-1)
// ---------------------------------------------------------------------------------------------------------------
// hardening: counter min / max summaries stay right when blocks are evicted inside a history
TEST(Hardening, CounterMinMaxSummariesStayRightWhenBlocksAreEvictedInsideAHistory) {
    // Summaries are not updated while a stream is inside a history (flush_all skips it). Samples appended to the
    // last block there, then an eviction of the front blocks, must not leave that block's summary stale - also when
    // no later sample lands in that block (variant 0: the history ends right away; variant 1: the block was filled
    // up and the next samples start a new one). Variant 2: more samples go into the same block first.
    constexpr uint64_t kBlock = BlockSeries<CounterSample, 4096>::kBlockItems;
    for (int variant = 0; variant < 3; ++variant) {
        SCOPED_TRACE(::testing::Message() << "variant " << variant);
        TraceModel m;
        const SourceId src = m.add_manual_source("test");
        auto feed = [&](const Builder& b) {
            m.feed(src, 0, b.out.data(), b.out.size());
            m.ingest(IngestBudget{1e9, ~0ull});
        };
        uint64_t t = 2000;
        Builder b1 = preamble();
        b1.begin_events(100);
        for (uint64_t i = 0; i < 2 * kBlock + 100; ++i, t += 10) b1.counter(4, t, double(i % 7));
        b1.end_events();
        feed(b1);  // live data: summarized
        ASSERT_EQ(m.stream(0).counters().size(), 1);
        ASSERT_EQ(m.stream(0).counters()[0].samples().blocks().size(), 3);
        Builder b2;
        b2.history_begin();
        b2.begin_events(100);
        const uint64_t n2 = variant == 1 ? kBlock - 100 : 50;
        for (uint64_t i = 0; i < n2; ++i, t += 10) b2.counter(4, t, i == 20 ? 1000.0 : i == 30 ? -1000.0 : 3.0);
        b2.end_events();
        feed(b2);  // into the last block, inside the history: not summarized yet
        ASSERT_EQ(m.stream(0).counters()[0].samples().size(), 2 * kBlock + 100 + n2);
        EXPECT_EQ(m.stream(0).counters()[0].max_value(), 6.0);
        m.evict_to(0);
        const CounterSeries& cs = m.stream(0).counters()[0];
        ASSERT_EQ(cs.samples().blocks().size(), 1);  // the last block is never evicted
        Builder b3;
        if (variant >= 1) {
            b3.begin_events(100);
            for (uint64_t i = 0; i < kBlock + 10; ++i, t += 10) b3.counter(4, t, double(i % 5));
            b3.end_events();
        }
        b3.history_end();
        feed(b3);
        m.end_manual_source(src);
        m.ingest_all();
        double mn = 0, mx = 0;
        bool first = true;
        for (const auto& blk : cs.samples().blocks())
            for (const CounterSample& c : blk) {
                mn = first ? c.v : std::min(mn, c.v);
                mx = first ? c.v : std::max(mx, c.v);
                first = false;
            }
        EXPECT_EQ(mn, -1000.0);
        EXPECT_EQ(mx, 1000.0);
        EXPECT_EQ(cs.min_value(), mn);
        EXPECT_EQ(cs.max_value(), mx);
        // Zoomed out (one bucket over everything) and per block-sized bucket.
        for (int64_t bucket : {int64_t(1) << 40, int64_t(kBlock) * 10, int64_t(kBlock) * 5}) {
            double lmn = 0, lmx = 0;
            bool any = false;
            uint64_t n = 0;
            cs.for_each_lod(kTimeMin, kTimeMax, bucket,
                            [&](int64_t, int64_t, double a, double b, double, double, uint64_t k) {
                                lmn = any ? std::min(lmn, a) : a;
                                lmx = any ? std::max(lmx, b) : b;
                                any = true;
                                n += k;
                            });
            SCOPED_TRACE(::testing::Message() << "bucket " << bucket);
            EXPECT_EQ(n, cs.samples().size());
            EXPECT_EQ(lmn, mn);
            EXPECT_EQ(lmx, mx);
        }
    }
}

// hardening: counter min / max keep the values of evicted samples
TEST(Hardening, CounterMinMaxKeepTheValuesOfEvictedSamples) {
    // The viewer scales a counter plot by them: eviction must not shrink the scale. Variant 1: the evicted block is
    // still unsummarized (inside a history) when it goes.
    constexpr uint64_t kBlock = BlockSeries<CounterSample, 4096>::kBlockItems;
    for (int variant = 0; variant < 2; ++variant) {
        SCOPED_TRACE(::testing::Message() << "variant " << variant);
        TraceModel m;
        const SourceId src = m.add_manual_source("test");
        auto feed = [&](const Builder& b) {
            m.feed(src, 0, b.out.data(), b.out.size());
            m.ingest(IngestBudget{1e9, ~0ull});
        };
        uint64_t t = 2000;
        Builder b1 = preamble();
        if (variant == 1) b1.history_begin();
        b1.begin_events(100);
        for (uint64_t i = 0; i < 3 * kBlock; ++i, t += 10)
            b1.counter(4, t, i == 7 ? 500.0 : i == 9 ? -20.0 : double(i % 5));
        b1.end_events();
        feed(b1);
        m.evict_to(0);
        const CounterSeries& cs = m.stream(0).counters()[0];
        ASSERT_EQ(cs.samples().blocks().size(), 1);
        ASSERT_GT(cs.samples().blocks().front().front().t, 2000 + 9 * 10);  // the extremes are gone
        Builder b2;
        b2.begin_events(100);
        b2.counter(4, t, 3.0);
        b2.end_events();
        if (variant == 1) b2.history_end();
        feed(b2);
        m.end_manual_source(src);
        m.ingest_all();
        EXPECT_EQ(cs.min_value(), -20.0);
        EXPECT_EQ(cs.max_value(), 500.0);
    }
}

// hardening: equal counter samples of different threads are not duplicates
TEST(Hardening, EqualCounterSamplesOfDifferentThreadsAreNotDuplicates) {
    Builder b = preamble();
    // Thread 200 reports first; thread 100's sample 300 ns earlier with the same value arrives late.
    b.begin_events(200);
    b.counter(4, 5300, 2.0);
    b.end_events();
    b.begin_events(100);
    b.counter(4, 5000, 2.0);
    b.end_events();
    // Same time and value from both threads, in order.
    b.begin_events(100);
    b.counter(4, 6000, 3.0);
    b.end_events();
    b.begin_events(200);
    b.counter(4, 6000, 3.0);
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Stream& s = m.stream(0);
    ASSERT_EQ(s.counters().size(), 1);
    EXPECT_EQ(s.counters()[0].samples().size(), 4);
    EXPECT_EQ(s.duplicates_dropped(), 0);
    // A reconnect re-sending the same samples (same threads) is still deduplicated.
    ingest(m, b);
    EXPECT_EQ(s.counters()[0].samples().size(), 4);
    EXPECT_EQ(s.duplicates_dropped(), 4);
    // The recording thread survives a save / reload.
    const svkt::test::TempPath tmp_path("test_hardening_counters.svkt");
    const std::string& path = tmp_path.str();
    ASSERT_TRUE(save_svkt(m, path));
    TraceModel r;
    ASSERT_TRUE(r.load_file(path));
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::remove(tmp_path.path(), ec));  // the finished file source released its handle
    ASSERT_EQ(r.streams().size(), 1);
    ASSERT_EQ(r.stream(0).counters().size(), 1);
    const auto& rs = r.stream(0).counters()[0].samples();
    ASSERT_EQ(rs.size(), 4);
    EXPECT_EQ(r.stream(0).duplicates_dropped(), 0);
    std::vector<uint64_t> ids;
    for (const auto& blk : rs.blocks())
        for (const CounterSample& c : blk) ids.push_back(r.track(c.track).id);
    EXPECT_EQ(ids, (std::vector<uint64_t>{100, 200, 100, 200}));
}

// ---------------------------------------------------------------------------------------------------------------
// Memory amplification (R2F-03, R2F-04)
// ---------------------------------------------------------------------------------------------------------------
// hardening: payload arena pages start small (many streams with one payload each)
TEST(Hardening, PayloadArenaPagesStartSmallManyStreamsWithOnePayloadEach) {
    Builder b;
    const uint32_t n = 2000;
    for (uint32_t i = 0; i < n; ++i) {
        b.hello(1000 + i, 1.0, "many-domain");
        b.str(3, "key");
        b.begin_events(1);
        b.zone(1, 0, 0, 3, 1000 + i, 2000 + i, {}, {TestArg::I(3, int64_t(i))});
        b.end_events();
    }
    TraceModel m;
    ingest(m, b);
    ASSERT_EQ(m.streams().size(), n);
    // Was 256 KiB of payload page per stream (512 MB here).
    EXPECT_LT(m.memory_usage(), size_t(n) * 16 * 1024);
    for (uint32_t i = 0; i < n; ++i) {
        const Track* t = m.find_track(i, 1);
        ASSERT_NE(t, nullptr);
        const Zone& z = t->lanes()[0].blocks()[0].z[0];
        Payload p = m.payload(i, z.payload);
        ASSERT_EQ(p.args.size(), 1);
        EXPECT_EQ(p.args[0].i, int64_t(i));
    }
}

// hardening: payloads of all sizes survive page growth
TEST(Hardening, PayloadsOfAllSizesSurvivePageGrowth) {
    std::mt19937_64 rng(3);
    Builder b = preamble();
    std::vector<std::string> texts;
    b.begin_events(100);
    for (int i = 0; i < 3000; ++i) {
        std::string s(size_t(rng() % 4000), char('a' + i % 26));
        texts.push_back(s);
        b.zone(1, 0, 0, 1, 10000 + uint64_t(i) * 100, 10000 + uint64_t(i) * 100 + 50, {}, {TestArg::S(3, s)});
        if (i % 500 == 499) {
            b.end_events();
            b.begin_events(100);
        }
    }
    b.end_events();
    TraceModel m;
    ingest(m, b);
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->lanes()[0].size(), texts.size());
    size_t i = 0, ok = 0;
    for (const auto& blk : t->lanes()[0].blocks())
        for (const Zone& z : blk.z) {
            Payload p = m.payload(0, z.payload);
            if (p.args.size() == 1 && p.args[0].s == texts[i]) ++ok;
            ++i;
        }
    EXPECT_EQ(ok, texts.size());
}

// hardening: deep zones on fresh tracks cannot allocate unbounded empty lanes
TEST(Hardening, DeepZonesOnFreshTracksCannotAllocateUnboundedEmptyLanes) {
    Builder b = preamble();
    const uint32_t n = 3000;
    for (uint32_t i = 0; i < n; ++i) b.zone_msg(1000 + i, 1023, 0, 1, 5000 + i, 6000 + i);
    TraceModel m;
    ingest(m, b);
    EXPECT_EQ(m.total_zones(), n);
    // Was ~100 KB of empty lanes per track (~300 MB here).
    EXPECT_LT(m.memory_usage(), 64u * 1024 * 1024);
    size_t in_lanes = 0, in_overflow = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const Track* t = m.find_track(0, 1000 + i);
        ASSERT_NE(t, nullptr);
        for (const auto& l : t->lanes()) in_lanes += l.size();
        for (const auto& l : t->overflow_lanes()) {
            in_overflow += l.size();
            for (const auto& blk : l.blocks())
                for (const Zone& z : blk.z) EXPECT_EQ(z.depth, 1023);  // the recorded depth is kept
        }
    }
    EXPECT_EQ(in_lanes + in_overflow, n);
    EXPECT_GT(in_lanes, 0);

    // Real deep nesting (every depth present) still gets its depth lanes.
    Builder c = preamble(2);
    c.begin_events(100);
    for (uint16_t d = 1024; d-- > 0;) c.zone(1, d, 0, 1, 10000 + d, 200000 - d);
    c.end_events();
    TraceModel m2;
    ingest(m2, c);
    const Track* t = m2.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->lanes().size(), 1024);
    EXPECT_TRUE(t->overflow_lanes().empty());
    EXPECT_EQ(t->zone_count(), 1024);
}

// ---------------------------------------------------------------------------------------------------------------
// Open zone sets (R2F-07)
// ---------------------------------------------------------------------------------------------------------------
// hardening: a huge open zone set does not make every zone record slow
TEST(Hardening, AHugeOpenZoneSetDoesNotMakeEveryZoneRecordSlow) {
    Builder b = preamble();
    const uint16_t n_open = 60000;
    b.begin_events(100);
    for (uint32_t d = 0; d < n_open; ++d) b.open_zone(1, uint16_t(d), 0, 1, 1000 + d);
    b.end_events();
    const uint32_t n_zones = 60000;
    b.begin_events(100);
    for (uint32_t i = 0; i < n_zones; ++i)
        b.zone(1, 0, 0, 2, 1000000 + uint64_t(i) * 10, 1000000 + uint64_t(i) * 10 + 5);
    b.end_events();
    // Completing two of the open zones removes exactly those.
    b.begin_events(100);
    b.zone(1, 30000, 0, 1, 1000 + 30000, 5000000);
    b.zone(1, 5, 0, 1, 1000 + 5, 6000000);
    b.end_events();
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_LT(seconds_since(t0), 2.0);  // was O(open x zones): ~4 s
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->open_zones().size(), n_open - 2u);
    bool sorted = true, has_removed = false;
    for (size_t i = 0; i < t->open_zones().size(); ++i) {
        const Zone& o = t->open_zones()[i];
        if (o.depth == 30000 || o.depth == 5) has_removed = true;
        if (i && t->open_zones()[i - 1].depth >= o.depth) sorted = false;
    }
    EXPECT_TRUE(sorted);
    EXPECT_FALSE(has_removed);
}

// ---------------------------------------------------------------------------------------------------------------
// Dropped ranges (R2F-08)
// ---------------------------------------------------------------------------------------------------------------
// hardening: dropped ranges in any order give the same result; reverse order is not quadratic
TEST(Hardening, DroppedRangesInAnyOrderGiveTheSameResultReverseOrderIsNotQuadratic) {
    std::mt19937_64 rng(5);
    struct R {
        uint64_t from, to, count;
    };
    std::vector<R> rs;
    for (int i = 0; i < 4000; ++i) {
        uint64_t a = 10000 + rng() % 4000000, len = rng() % 3000;
        int kind = int(rng() % 20);
        if (kind == 0) rs.push_back({0, 0, 1 + rng() % 9});       // unknown range
        else if (kind == 1) rs.push_back({0, a, 1 + rng() % 9});  // unknown start
        else if (kind == 2) rs.push_back({a, 0, 1 + rng() % 9});  // unknown end
        else rs.push_back({a, a + len, 1 + rng() % 9});
    }
    auto build = [&](const std::vector<R>& v) {
        Builder b = preamble();
        for (const R& r : v) b.dropped(100, r.count, r.from, r.to);
        return b;
    };
    std::vector<R> sorted = rs;
    std::sort(sorted.begin(), sorted.end(), [](const R& a, const R& b) {
        auto key = [](const R& r) { return r.from ? r.from : r.to; };
        return key(a) < key(b);
    });
    std::vector<R> shuffled = rs;
    std::shuffle(shuffled.begin(), shuffled.end(), rng);
    TraceModel ma, mb;
    ingest(ma, build(sorted));
    ingest(mb, build(shuffled));
    const auto& da = ma.find_track(0, 100)->dropped();
    const auto& db = mb.find_track(0, 100)->dropped();
    EXPECT_EQ(ma.find_track(0, 100)->dropped_count(), mb.find_track(0, 100)->dropped_count());
    ASSERT_EQ(da.size(), db.size());
    bool same = true, ordered = true;
    for (size_t i = 0; i < da.size(); ++i) {
        same = same && da[i].t_from == db[i].t_from && da[i].t_to == db[i].t_to && da[i].count == db[i].count;
        if (i > 1) ordered = ordered && db[i - 1].t_to < db[i].t_from;  // disjoint, sorted (index 0: unknown range)
    }
    EXPECT_TRUE(same);
    EXPECT_TRUE(ordered);

    // 99k reverse-ordered, non-touching ranges (each was inserted at the front: ~1e10 element moves).
    Builder b = preamble();
    const uint64_t n = 99000;
    for (uint64_t i = 0; i < n; ++i) b.dropped(100, 1, 10000 + 10 * (n - i), 10000 + 10 * (n - i) + 1);
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_LT(seconds_since(t0), 3.0);
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->dropped().size(), n);
    EXPECT_EQ(t->dropped_count(), n);
    EXPECT_TRUE(std::is_sorted(t->dropped().begin(), t->dropped().end(),
                               [](const DroppedRange& x, const DroppedRange& y) { return x.t_from < y.t_from; }));
}

// ---------------------------------------------------------------------------------------------------------------
// Producer id maps, streams per source (review round 3)
// ---------------------------------------------------------------------------------------------------------------
// hardening: high producer ids do not commit a dense id table per session
TEST(Hardening, HighProducerIdsDoNotCommitADenseIdTablePerSession) {
    // Each file stream id is a session with its own id maps. One record naming id 0xFFFFF grew both dense tables to
    // 2^20 entries (8 MiB per session; a file may hold 4096 sessions: 32 GiB from 200 KB).
    const uint32_t n = 32, hi = 0xFFFFF;
    TraceModel m;
    const SourceId src = m.add_manual_source("test");
    for (uint32_t i = 0; i < n; ++i) {
        Builder b;
        b.hello(5000 + i, 1.0, "ids-domain");
        b.str(hi, "x");
        b.loc(hi, hi);
        b.track(1, P::TrackKind::Thread, "t", 1);
        b.begin_events(1);
        b.instant(1, hi, hi, 1000 + i, {}, {TestArg::Id(hi - 1, hi - 2)});
        b.instant(1, hi - 3, 0, 2000 + i);  // undefined location: a placeholder
        b.end_events();
        m.feed(src, i, b.out.data(), b.out.size());
    }
    m.end_manual_source(src);
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), n);
    EXPECT_LT(m.memory_usage(), 4u * 1024 * 1024);  // was 256 MiB of id tables (counted since)
    for (uint32_t i = 0; i < n; ++i) {
        const Track* t = m.find_track(i, 1);
        ASSERT_NE(t, nullptr);
        ASSERT_EQ(t->instants().size(), 2);
        const Instant& a = t->instants().blocks()[0][0];
        EXPECT_EQ(m.str(a.name), "x");
        EXPECT_EQ(m.str(m.loc(a.loc).name), "x");
        Payload p = m.payload(i, a.payload);
        ASSERT_EQ(p.args.size(), 1);
        EXPECT_EQ(p.args[0].key, "<str 1048574>");
        EXPECT_EQ(p.args[0].s, "<str 1048573>");
        const Instant& b = t->instants().blocks()[0][1];
        EXPECT_EQ(m.str(m.loc(b.loc).name), "<loc 1048572>");
    }

    // An id stored in the hash map (far beyond the dense table) still resolves after the table grew over it, and a
    // later definition of it wins.
    Builder c;
    c.hello(77, 1.0, "ids-domain");
    c.str(5000, "far");
    c.str(5001, "far2");
    for (uint32_t id = 1; id < 6000; ++id)
        if (id != 5000 && id != 5001) c.str(id, "s" + std::to_string(id));
    c.str(5001, "redefined");
    c.track(1, P::TrackKind::Thread, "t", 1);
    c.begin_events(1);
    c.instant(1, 0, 5000, 1000);
    c.instant(1, 0, 5001, 1100);
    c.instant(1, 0, 4999, 1200);
    c.end_events();
    TraceModel m2;
    ingest(m2, c);
    const Track* t = m2.find_track(0, 1);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->instants().size(), 3);
    EXPECT_EQ(m2.str(t->instants().blocks()[0][0].name), "far");
    EXPECT_EQ(m2.str(t->instants().blocks()[0][1].name), "redefined");
    EXPECT_EQ(m2.str(t->instants().blocks()[0][2].name), "s4999");
}

// hardening: Hellos of ever new instances cannot create unbounded streams in one source
TEST(Hardening, HellosOfEverNewInstancesCannotCreateUnboundedStreamsInOneSource) {
    // Every stream with a clock sample scanned all streams for a placed one of its clock domain: O(streams^2),
    // ~20 s for 20000 Hellos of distinct domains.
    const uint32_t n = 20000;
    Builder b;
    for (uint32_t i = 0; i < n; ++i) {
        b.hello(100000 + i, 1.0, "domain-" + std::to_string(i));
        b.clock(1000, 1000, kReal + 1000 + uint64_t(i) * 1000000000ull);
    }
    // Data after a refused Hello belongs to the refused instance: discarded.
    b.track(1, P::TrackKind::Thread, "t", 1);
    b.zone_msg(1, 0, 0, 0, 5000, 6000);
    // A Hello of a known instance selects its stream again.
    b.hello(100000 + 5, 1.0, "domain-5");
    b.track(1, P::TrackKind::Thread, "t", 1);
    b.zone_msg(1, 0, 0, 0, 7000, 8000);
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_LT(seconds_since(t0), 5.0);
    ASSERT_EQ(m.streams().size(), 4096);
    EXPECT_EQ(m.stream(4095).info.instance_id, 100000 + 4095);
    EXPECT_EQ(m.stream(4095).malformed_count(), n - 4096);
    EXPECT_EQ(m.stream(4095).zone_count(), 0);
    EXPECT_EQ(m.stream(5).zone_count(), 1);
    EXPECT_EQ(m.total_zones(), 1);
}

// ---------------------------------------------------------------------------------------------------------------
// Save during a history (review round 3)
// ---------------------------------------------------------------------------------------------------------------
// hardening: flush_pending merges a history still being received, so a save holds it
TEST(Hardening, FlushPendingMergesAHistoryStillBeingReceivedSoASaveHoldsIt) {
    std::mt19937_64 rng(13);
    const uint32_t n = 3000;
    Builder b = preamble();
    b.history_begin(0);
    std::vector<uint64_t> begins;
    for (uint32_t i = 0; i < n; ++i) begins.push_back(10000 + uint64_t(i) * 100);
    std::shuffle(begins.begin(), begins.end(), rng);
    b.begin_events(100);
    for (uint64_t tb : begins) b.zone(1, 0, 1, 1, tb, tb + 50);
    b.instant(1, 1, 2, 9000);  // out of order on its track
    b.instant(1, 1, 2, 8000);
    b.message(9500, "late message");
    b.message(9400, "earlier message");
    b.end_events();
    TraceModel m;
    const SourceId src = m.add_manual_source("test");
    m.feed(src, 0, b.out.data(), b.out.size());
    m.ingest(IngestBudget{1e9, ~0ull});
    m.flush_pending();
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->zone_count(), n);
    EXPECT_EQ(t->instants().size(), 2);
    EXPECT_EQ(m.stream(0).messages().size(), 2);

    const svkt::test::TempPath tmp_path("test_hardening_history_save.svkt");
    ASSERT_TRUE(save_svkt(m, tmp_path.str()));
    {
        TraceModel r;
        ASSERT_TRUE(r.load_file(tmp_path.str()));
        ASSERT_EQ(r.streams().size(), 1);
        EXPECT_EQ(r.total_zones(), n);
        const Track* rt = r.find_track(0, 100);
        ASSERT_NE(rt, nullptr);
        EXPECT_EQ(rt->instants().size(), 2);
        EXPECT_EQ(r.stream(0).messages().size(), 2);
    }
    const svkt::test::TempPath json_path("test_hardening_history_save.json");
    {
        ChromeJsonExporter ex(m);
        ASSERT_TRUE(ex.write(json_path.str()));
    }
    const std::string json = svkt::test::read_file(json_path.path());
    size_t zones_in_json = 0;
    for (size_t p = json.find("\"ph\":\"X\""); p != std::string::npos; p = json.find("\"ph\":\"X\"", p + 1))
        ++zones_in_json;
    EXPECT_EQ(zones_in_json, n);

    // The rest of the history (with a re-sent copy) merges into what was merged early.
    Builder c;
    c.begin_events(100);
    for (uint32_t i = 0; i < 100; ++i)
        c.zone(1, 0, 1, 1, 10000 + uint64_t(n + i) * 100, 10000 + uint64_t(n + i) * 100 + 50);
    c.zone(1, 0, 1, 1, begins[7], begins[7] + 50);
    c.end_events();
    c.history_end();
    m.feed(src, 0, c.out.data(), c.out.size());
    m.end_manual_source(src);
    m.ingest_all();
    EXPECT_EQ(t->zone_count(), n + 100);
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 1);
    ASSERT_EQ(t->lanes().size(), 1);
    const std::vector<Zone> zs = lane_zones(t->lanes()[0]);
    EXPECT_EQ(zs.size(), n + 100);
    EXPECT_TRUE(std::is_sorted(zs.begin(), zs.end(), zone_less_ref));
    EXPECT_TRUE(t->overflow_lanes().empty());
}

// ---------------------------------------------------------------------------------------------------------------
// Late zones and overflow rows at one timestamp (review round 3)
// ---------------------------------------------------------------------------------------------------------------
// hardening: late zones next to many zones at one timestamp merge without quadratic duplicate scans
TEST(Hardening, LateZonesNextToManyZonesAtOneTimestampMergeWithoutQuadraticDuplicateScans) {
    const uint64_t T = 10000000;
    const uint32_t n = 80000;
    for (int variant = 0; variant < 2; ++variant) {
        SCOPED_TRACE(::testing::Message() << "variant " << variant);
        // Strings 1..2n: distinct names. In order: n zero-length zones at T; then n late ones: zero-length in
        // [T-900, T-1] (variant 0: each walked all n stored zones) or [T-k, T+500] overlapping the stored ones
        // (variant 1: duplicate candidates the early stop alone does not exclude; they conflict -> overflow rows).
        Builder b = preamble();
        b.begin_events(100);
        for (uint32_t i = 0; i < n; ++i) b.zone(1, 0, 0, 10 + (i % 2), T, T);
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t tb = T - 1 - (i % 900);
            b.zone(1, 0, 0, 20 + i, tb, variant == 0 ? tb : T + 500);
            if (i % 1000 == 999) {
                b.end_events();
                b.begin_events(100);
            }
        }
        b.end_events();
        const auto t0 = std::chrono::steady_clock::now();
        TraceModel m;
        ingest(m, b);
        EXPECT_LT(seconds_since(t0), 3.0);  // variant 0 was ~6 s (quadratic)
        EXPECT_EQ(m.total_zones(), 2 * n);
        EXPECT_EQ(m.stream(0).duplicates_dropped(), 0);
        if (variant == 1) {
            EXPECT_EQ(m.stream(0).overflow_count(), n);
        }
    }
}

// hardening: many zones at one timestamp in the overflow rows are not quadratic
TEST(Hardening, ManyZonesAtOneTimestampInTheOverflowRowsAreNotQuadratic) {
    // Zero-length CROSS_CONTEXT zones with distinct names never conflict: all land in overflow row 0, each insert
    // scanned (twice) every zone at that time and moved the block (~3.5 s for 20000).
    const uint32_t n = 40000;
    Builder b = preamble();
    b.begin_events(100);
    for (uint32_t i = 0; i < n; ++i) b.zone(1, 0, 0, 10 + i, 5000000, 5000000, {}, {}, P::flags::CrossContext);
    // A re-sent copy is still a duplicate.
    b.zone(1, 0, 0, 10 + 7, 5000000, 5000000, {}, {}, P::flags::CrossContext);
    b.end_events();
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_LT(seconds_since(t0), 3.0);
    EXPECT_EQ(m.stream(0).overflow_count(), n);
    EXPECT_EQ(m.stream(0).duplicates_dropped(), 1);
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->overflow_lanes().size(), 1);
    EXPECT_EQ(t->overflow_lanes()[0].size(), n);
}

// hardening: overflow inserts are time-sliced and complete over later ingest calls
TEST(Hardening, OverflowInsertsAreTimeSlicedAndCompleteOverLaterIngestCalls) {
    // Overlapping CROSS_CONTEXT zones staged by a history; its HistoryEnd is read by an ingest() with a tiny budget:
    // that call inserts only a slice and reports pending; later calls finish it.
    const uint32_t n = 60000;
    Builder b = preamble();
    b.history_begin(0);
    b.begin_events(100);
    for (uint32_t i = 0; i < n; ++i)
        b.zone(1, 0, 0, 10 + i, 100000 + uint64_t(i) * 10, 100000 + uint64_t(i) * 10 + 25, {}, {},
               P::flags::CrossContext);  // distinct names: overlapping, but no duplicates
    b.end_events();
    TraceModel m;
    const SourceId src = m.add_manual_source("test");
    m.feed(src, 0, b.out.data(), b.out.size());
    m.ingest(IngestBudget{1e9, ~0ull});
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->zone_count(), 0);  // staged
    Builder e;
    e.history_end();
    m.feed(src, 0, e.out.data(), e.out.size());
    m.end_manual_source(src);
    int calls = 0;
    bool first = true, sliced = false;
    for (; calls < 100000; ++calls) {
        const IngestStats st = m.ingest(IngestBudget{0.001, ~0ull});
        if (first && t->zone_count() > 0) {
            first = false;
            sliced = st.pending && t->zone_count() < n;
        }
        if (!st.pending) break;
    }
    EXPECT_TRUE(sliced);
    EXPECT_GT(calls, 1);
    EXPECT_EQ(t->zone_count(), n);
    EXPECT_EQ(m.stream(0).overflow_count(), n);
    for (const ZoneLane& l : t->overflow_lanes()) {
        const std::vector<Zone> zs = lane_zones(l);
        EXPECT_TRUE(std::is_sorted(zs.begin(), zs.end(), zone_less_ref));
    }
}

// hardening: the overlapping catch-all row stays cheap after one long zone
TEST(Hardening, TheOverlappingCatchAllRowStaysCheapAfterOneLongZone) {
    // One long zone widens the row's search window (max_duration): every insert scanned every zone of that window
    // (quadratic: ~6 s for 100k), and every draw / lookup walked them too.
    ZoneLane l;
    for (int i = 0; i < 33; ++i) l.force_insert(Zone{i, 1000000000000ll + i, 1, 1, 0, 0, 0, 0});
    ASSERT_TRUE(l.may_overlap());
    EXPECT_GE(l.max_duration(), 1000000000000ll);
    const int64_t base = 2000000000000ll;
    const uint32_t n = 100000;
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < n; ++i) l.force_insert(Zone{base + int64_t(i) * 100, base + int64_t(i) * 100 + 50, 2, 1});
    EXPECT_LT(seconds_since(t0), 1.0);
    ASSERT_EQ(l.size(), n + 33);
    const std::vector<Zone> zs = lane_zones(l);
    EXPECT_TRUE(std::is_sorted(zs.begin(), zs.end(), zone_less_ref));
    t0 = std::chrono::steady_clock::now();
    size_t found = 0, visible = 0, lod = 0;
    for (uint32_t k = 0; k < 2000; ++k) {
        const uint32_t i = n - 1 - k * 7;
        const int64_t mid = base + int64_t(i) * 100 + 25;
        const Zone* z = l.find_containing(mid);
        if (z && z->begin == base + int64_t(i) * 100) ++found;
        l.for_each_visible(mid, mid, [&](const Zone& v) { visible += v.name == 2 ? 1 : 0; });
        l.for_each_lod(mid - 30, mid + 30, 1, [&](const LodItem& it) { lod += it.count; });
    }
    EXPECT_LT(seconds_since(t0), 1.0);  // was a walk over ~100k zones per call
    EXPECT_EQ(found, 2000);
    EXPECT_EQ(visible, 2000);
    EXPECT_EQ(lod, 2000);
    // The long zones still show where they are.
    const Zone* lz = l.find_containing(500000000000ll);
    ASSERT_NE(lz, nullptr);
    EXPECT_EQ(lz->name, 1);
    size_t long_visible = 0;
    l.for_each_visible(500000000000ll, 500000000000ll, [&](const Zone&) { ++long_visible; });
    EXPECT_EQ(long_visible, 33);
    // Once the long zones are evicted the window shrinks again.
    EXPECT_EQ(l.evict_before(base, ZoneLane::kEvictAll), 33);
    EXPECT_EQ(l.max_duration(), 50);
}

// hardening: catch-all overflow row through the model: long zone, then many short ones
TEST(Hardening, CatchAllOverflowRowThroughTheModelLongZoneThenManyShortOnes) {
    const uint32_t n = 60000;
    Builder b = preamble();
    b.begin_events(100);
    const uint64_t L = 1000000000000ull;
    // Distinct names: overlapping zones of one name within the tolerance would be duplicates.
    for (uint32_t i = 0; i < 33; ++i) b.zone(1, 0, 0, 10 + i, 1000 + i, L + i, {}, {}, P::flags::CrossContext);
    for (uint32_t i = 0; i < 31; ++i) b.zone(1, 0, 0, 100 + i, 2 * L + i, 3 * L - i, {}, {}, P::flags::CrossContext);
    for (uint32_t i = 0; i < n; ++i)
        b.zone(1, 0, 0, 2, 2 * L + 1000 + uint64_t(i) * 100, 2 * L + 1000 + uint64_t(i) * 100 + 50, {}, {},
               P::flags::CrossContext);
    b.end_events();
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    EXPECT_LT(seconds_since(t0), 3.0);
    EXPECT_EQ(m.stream(0).overflow_count(), n + 64);
    const Track* t = m.find_track(0, 100);
    ASSERT_NE(t, nullptr);
    ASSERT_EQ(t->overflow_lanes().size(), 32);
    const ZoneLane& last = t->overflow_lanes().back();
    EXPECT_TRUE(last.may_overlap());
    const int64_t mid = int64_t(2 * L + 1000 + uint64_t(n / 2) * 100 + 25);
    const Zone* z = last.find_containing(mid);
    ASSERT_NE(z, nullptr);
    EXPECT_EQ(z->begin, mid - 25);
}

// hardening: ZoneLane::merge with the indexed duplicate lookup equals the brute-force rule
TEST(Hardening, ZoneLaneMergeWithTheIndexedDuplicateLookupEqualsTheBruteForceRule) {
    std::mt19937_64 rng(17);
    for (int round = 0; round < 60; ++round) {
        SCOPED_TRACE(::testing::Message() << "round " << round);
        const int64_t span = round % 2 ? 3000 : 400000;  // dense rounds force the indexed path
        const int64_t tol = round % 3 == 0 ? 0 : 1000;
        auto rnd_zone = [&](int64_t at, int64_t len) {
            Zone z;
            z.begin = at;
            z.end = at + len;
            z.name = uint32_t(1 + rng() % 3);
            z.loc = uint32_t(rng() % 2);
            z.flags = rng() % 4 == 0 ? zflags::severity_bits(P::Severity::Warning) : 0;
            return z;
        };
        std::vector<Zone> cand;
        for (int i = 0; i < 700; ++i) {
            const int64_t at = int64_t(rng() % uint64_t(span));
            cand.push_back(rnd_zone(at - at % 7, rng() % 3 ? 0 : int64_t(rng() % 4)));
        }
        std::sort(cand.begin(), cand.end(), zone_less_ref);
        ZoneLane lane;
        for (const Zone& z : cand) (void)lane.append(z, tol);
        const std::vector<Zone> old = lane_zones(lane);
        std::vector<Zone> batch;
        for (int i = 0; i < 500; ++i) {
            if (rng() % 2 && !old.empty()) {
                Zone c = old[rng() % old.size()];  // re-sent copy, shifted within / beyond tol
                const int64_t d = rng() % 3 ? 0 : int64_t(rng() % 2500) - 1250;
                c.begin += d;
                c.end += d + (rng() % 4 ? 0 : int64_t(rng() % 3));
                batch.push_back(c);
            } else {
                batch.push_back(rnd_zone(int64_t(rng() % uint64_t(span)), rng() % 2 ? 0 : int64_t(rng() % 2000)));
            }
        }
        std::vector<Zone> ref_conflicts;
        size_t ref_dups = 0;
        const std::vector<Zone> expect = ref_merge(old, batch, tol, ref_conflicts, ref_dups);
        std::vector<Zone> conflicts, dups;
        lane.merge(batch, tol, conflicts, dups);
        EXPECT_EQ(dups.size(), ref_dups);
        EXPECT_EQ(conflicts, ref_conflicts);
        EXPECT_EQ(lane_zones(lane), expect);
    }
}

// Authentication input from the network or from files (PROTOCOL 3.3): random and truncated AuthRequest /
// AuthResponse messages, random authorized_keys text, base64 and private key files never crash the decoder or the
// parsers, and never make a parser accept what it must not.
TEST(Hardening, AuthMessagesKeyTextBase64AndPrivateKeysFromRandomInputNeverCrash) {
    std::mt19937_64 rng(4711);
    const auto random_bytes = [&](size_t n) {
        std::vector<uint8_t> v(n);
        for (uint8_t& b : v) b = uint8_t(rng());
        return v;
    };
    struct Count : DecodeHandler {
        int requests = 0, responses = 0, malformed = 0;
        void on_auth_request(const AuthRequestMsg& m) override {
            ++requests;
            EXPECT_EQ(m.offered & 1u, 0u);  // id 0 never sets a bit
        }
        void on_auth_response(const AuthResponseMsg&) override { ++responses; }
        void on_malformed(uint8_t, const char*) override { ++malformed; }
    } h;
    const uint8_t types[] = {uint8_t(P::Msg::AuthRequest), uint8_t(P::Msg::AuthResponse)};
    for (int i = 0; i < 20000; ++i) {
        const std::vector<uint8_t> p = random_bytes(size_t(rng() % 200));
        decode_message(types[i & 1], p.data(), p.size(), h);
    }
    EXPECT_GT(h.requests + h.responses, 0);
    EXPECT_GT(h.malformed, 0);
    // Valid messages cut at every length and mutated at random: no crash.
    {
        uint8_t n[32] = {}, k[32] = {}, s[64] = {};
        Builder b;
        b.auth_request(n, {1, 2, 3});
        b.auth_password("user", "pass");
        b.auth_token("token");
        b.auth_key(k, n, s);
        for (int i = 0; i < 3000; ++i) {
            std::vector<uint8_t> v = b.out;
            for (int m = 0; m < 4; ++m) v[rng() % v.size()] = uint8_t(rng());
            v.resize(rng() % (v.size() + 1));
            StreamDecoder d(false);
            d.feed(v.data(), v.size(), h);
        }
    }
    // authorized_keys text: random lines built from the grammar's pieces; every key returned is usable.
    {
        const svkt::auth::Key32 seed = svkt::test::test_seed();
        svkt::auth::Key32 pk{};
        svkt::auth::ed25519_public_key(seed, pk);
        const std::string good = svkt::auth::format_public_key_line(pk, "c");
        const std::string pieces[] = {good,
                                      "ssh-ed25519 ",
                                      "ssh-rsa AAAA",
                                      "restrict ",
                                      "command=\"x y\" ",
                                      "#",
                                      "\r",
                                      "\n",
                                      " ",
                                      "\t",
                                      "AAAA",
                                      "=",
                                      "ssh-ed25519-cert-v01@openssh.com ",
                                      "\x01",
                                      "\xff"};
        size_t found = 0;
        for (int i = 0; i < 3000; ++i) {
            std::string text;
            const int parts = int(rng() % 12);
            for (int k = 0; k < parts; ++k) text += pieces[rng() % std::size(pieces)];
            if (rng() % 4 == 0) {
                const std::vector<uint8_t> r = random_bytes(size_t(rng() % 64));
                text.append(reinterpret_cast<const char*>(r.data()), r.size());
            }
            std::vector<svkt::auth::Key32> keys;
            svkt::auth::KeyFileCounts counts;
            svkt::auth::parse_public_keys(text, keys, &counts);
            for (const svkt::auth::Key32& key : keys) EXPECT_EQ(key, pk);  // the only key in any of the pieces
            found += keys.size();
        }
        EXPECT_GT(found, 0u);
    }
    // base64: random text decodes or not, never crashes; what decodes encodes back to the same text (strict).
    {
        const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/= \n-_";
        for (int i = 0; i < 20000; ++i) {
            std::string s(size_t(rng() % 24), ' ');
            for (char& c : s) c = alphabet[rng() % (sizeof(alphabet) - 1)];
            std::vector<uint8_t> out;
            if (svkt::auth::base64_decode(s, out)) EXPECT_EQ(svkt::auth::base64_encode(out.data(), out.size()), s);
            else EXPECT_TRUE(out.empty());
        }
    }
    // Private key files: random text, random base64 inside the armour, a valid key's binary mutated at random.
    {
        const svkt::auth::Key32 seed = svkt::test::test_seed();
        const std::vector<uint8_t> valid = svkt::test::openssh_key_binary(seed);
        KeyPair expect;
        std::string err;
        ASSERT_TRUE(parse_private_key(svkt::test::openssh_key_text(valid), "k", expect, &err)) << err;
        for (int i = 0; i < 5000; ++i) {
            std::string text;
            switch (i % 3) {
                case 0: {
                    const std::vector<uint8_t> r = random_bytes(size_t(rng() % 300));
                    text.assign(reinterpret_cast<const char*>(r.data()), r.size());
                    break;
                }
                case 1: text = svkt::test::openssh_key_text(random_bytes(size_t(rng() % 300))); break;
                default: {
                    std::vector<uint8_t> v = valid;
                    const int muts = 1 + int(rng() % 4);
                    for (int m = 0; m < muts; ++m) v[rng() % v.size()] = uint8_t(rng());
                    if (rng() % 3 == 0) v.resize(rng() % v.size());
                    text = svkt::test::openssh_key_text(v);
                    break;
                }
            }
            KeyPair k;
            err.clear();
            if (parse_private_key(text, "k", k, &err)) {
                // Only a change of what is not the key (the comment) may still load, and then it is the same key.
                EXPECT_EQ(k.seed, expect.seed);
                EXPECT_EQ(k.public_key, expect.public_key);
            } else {
                EXPECT_EQ(err.rfind("key file k ", 0), 0u) << err;
            }
        }
    }
}
