// Robustness of the reader against adversarial / unusual input (review round 2): algorithmic complexity of the
// out-of-order paths, memory amplification, saturating time arithmetic and duplicate detection rules.
#include "builder.hpp"
#include "temp_path.hpp"

#include <doctest/doctest.h>
#include <svkt/reader/clock.hpp>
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

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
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

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// ClockMap (R2F-06)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: clock samples in any order give the same mapping as sorted ones") {
    std::mt19937_64 rng(7);
    std::vector<ClockSample> v;
    for (uint64_t i = 0; i < 3000; ++i)
        v.push_back(ClockSample{100000 + i * 1000 + rng() % 500, 50000 + i * 1003 + rng() % 400, kReal + i});
    ClockMap sorted, shuffled;
    for (const auto& s : v) CHECK(sorted.add(s));
    std::vector<ClockSample> sh = v;
    std::shuffle(sh.begin(), sh.end(), rng);
    for (const auto& s : sh) CHECK(shuffled.add(s));
    // Duplicates and samples that would make the mapping non-monotonic are rejected in either order.
    CHECK_FALSE(shuffled.add(v[17]));
    CHECK_FALSE(shuffled.add(ClockSample{v[17].ticks + 1, v[17].monotonic_ns, 0}));
    CHECK_FALSE(shuffled.add(ClockSample{v[17].ticks + 1, v[18].monotonic_ns + 5, 0}));
    REQUIRE(shuffled.size() == v.size());
    CHECK(shuffled.back().ticks == v.back().ticks);
    CHECK(shuffled.realtime_offset_ns() == sorted.realtime_offset_ns());
    std::vector<uint64_t> probes = {0, 1, v.front().ticks, v.back().ticks, v.back().ticks + 123456789, ~0ull};
    for (int k = 0; k < 20000; ++k) probes.push_back(rng() % (v.back().ticks + 200000));
    for (uint64_t t : probes) {
        const int64_t r = ref_to_ns(v, t);
        CHECK(sorted.to_ns(t) == r);
        CHECK(shuffled.to_ns(t) == r);
    }
    for (int k = 0; k < 2000; ++k) {
        const int64_t ns = int64_t(rng() % 4000000) - 100000;
        CHECK(sorted.to_ticks(ns) == shuffled.to_ticks(ns));
    }
    std::vector<ClockSample> walked;
    shuffled.for_each([&](const ClockSample& s) { walked.push_back(s); });
    REQUIRE(walked.size() == v.size());
    for (size_t i = 0; i < v.size(); ++i) CHECK(walked[i].ticks == v[i].ticks);
}

TEST_CASE("hardening: reverse-ordered clock samples are not quadratic") {
    // Was O(n) memmove + O(n) slope rebuild per sample: ~10 s for 50k samples.
    const auto t0 = std::chrono::steady_clock::now();
    ClockMap c;
    const uint64_t n = 50000;
    for (uint64_t i = 0; i < n; ++i) c.add(ClockSample{2000000000ull - 1000 * i, 2000000000ull - 1000 * i, kReal});
    CHECK(c.size() == n);
    CHECK(c.to_ns(2000000000ull - 500) == 2000000000ll - 500);
    CHECK(seconds_since(t0) < 2.0);

    // The same through the model (ClockSync messages in decreasing order).
    Builder b;
    b.hello(9, 1.0, "rev-domain");
    for (uint64_t i = 0; i < n; ++i) b.clock(2000000000ull - 1000 * i, 2000000000ull - 1000 * i, kReal);
    const auto t1 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    CHECK(m.stream(0).clock.size() == n);
    CHECK(seconds_since(t1) < 2.0);
}

TEST_CASE("hardening: ping refinement with extreme (wire) offsets") {
    PingEstimator p;
    // Frozen estimate: rtt 100, offset INT64_MAX - 10 (producer_mono - (send + recv) / 2, two's complement).
    const uint64_t big = uint64_t(1) << 63;
    for (size_t i = 0; i < PingEstimator::kFreezeTotal; ++i) p.add(0, 100, big + 39);
    REQUIRE(p.frozen());
    CHECK(p.current().offset_ns == kTimeMax - 10);
    // A much better sample at the other end of the range (offset INT64_MIN + 5): the offsets differ by ~2^64, not
    // by the 16 ns a wrapping subtraction would give, so a refinement is offered.
    p.add(0, 40, big + 25);
    CHECK(p.best().offset_ns == kTimeMin + 5);
    CHECK(p.refinement_available());
    CHECK(p.apply_refinement().offset_ns == kTimeMin + 5);
}

// ---------------------------------------------------------------------------------------------------------------
// Saturating durations (R2F-09)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: zone durations and counter buckets saturate on extreme times") {
    Zone z;
    z.begin = -2882022283184963584ll;
    z.end = kTimeMax;
    CHECK(z.duration() == kTimeMax);
    z.begin = kTimeMin;
    CHECK(z.duration() == kTimeMax);
    z.end = z.begin;
    CHECK(z.duration() == 0);
    ZoneLane lane;
    Zone w{kTimeMin, kTimeMax, 1, 1, 0, 0, 0, 0};
    CHECK(lane.append(w, 0) == ZoneLane::AddResult::Appended);
    CHECK(lane.max_duration() == kTimeMax);
    CHECK(lane.find_containing(0) != nullptr);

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
    REQUIRE(t != nullptr);
    REQUIRE(t->lanes().size() == 1);
    REQUIRE(t->lanes()[0].size() == 1);
    const Zone& mz = t->lanes()[0].blocks()[0].z[0];
    CHECK(mz.begin == kTimeMin);
    CHECK(mz.end == kTimeMax);
    CHECK(mz.duration() == kTimeMax);
    StatsOptions so;
    so.clip = true;
    auto st = m.range_statistics(kTimeMin, kTimeMax, so);
    REQUIRE(st.size() == 1);
    CHECK(st[0].total_ns > 0);
    CHECK(st[0].max_ns > 0);
    const CounterSeries& cs = m.stream(0).counters().at(0);
    uint64_t total = 0;
    cs.for_each_lod(kTimeMin, kTimeMax, 1000000,
                    [&](int64_t, int64_t, double, double, double, double, uint64_t n) { total += n; });
    CHECK(total == 2);
    // Chrome JSON never gets a negative "dur".
    const svkt::test::TempPath tmp_path("test_hardening_extreme.json");
    const std::string& path = tmp_path.str();
    ChromeJsonExporter ex(m);
    REQUIRE(ex.write(path));
    const std::string json = svkt::test::read_file(tmp_path.path());
    CHECK(json.find("\"dur\":-") == std::string::npos);
    CHECK(json.find("\"dur\":") != std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------
// BlockSeries duplicate lookup (R2F-05)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: many items at one timestamp merge without quadratic duplicate scans") {
    const int64_t T = 1000000;
    const uint32_t n = 40000;
    {
        BlockSeries<Instant> s;
        for (uint32_t i = 0; i < n; ++i) CHECK(s.push(Instant{T, 1 + i, 0, 0, 0, 1, 0}));
        s.push(Instant{T - 1, 999999, 0, 0, 0, 1, 0});  // late: everything after it is staged
        for (uint32_t i = 0; i < n; ++i) s.push(Instant{T, 100000 + i, 0, 0, 0, 1, 0});
        std::vector<Instant> dups;
        const auto t0 = std::chrono::steady_clock::now();
        s.flush(1000, &dups);
        CHECK(seconds_since(t0) < 1.0);  // was ~4 s
        CHECK(dups.empty());
        CHECK(s.size() == 2 * n + 1);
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
        CHECK(seconds_since(t0) < 1.0);  // was ~6 s
        CHECK(dups.size() == 100);
        CHECK(s.size() == 2 * n + 1);
    }
}

TEST_CASE("hardening: indexed duplicate lookup equals the brute-force rule") {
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
        CHECK(dups.size() == ref_dups);
        REQUIRE(got.size() == expect.size());
        bool same = true;
        for (size_t i = 0; i < got.size(); ++i) same = same && got[i] == expect[i];
        CHECK(same);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Counters of several threads (R2NU-1)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: counter min / max summaries stay right when blocks are evicted inside a history") {
    // Summaries are not updated while a stream is inside a history (flush_all skips it). Samples appended to the
    // last block there, then an eviction of the front blocks, must not leave that block's summary stale - also when
    // no later sample lands in that block (variant 0: the history ends right away; variant 1: the block was filled
    // up and the next samples start a new one). Variant 2: more samples go into the same block first.
    constexpr uint64_t kBlock = BlockSeries<CounterSample, 4096>::kBlockItems;
    for (int variant = 0; variant < 3; ++variant) {
        INFO("variant " << variant);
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
        REQUIRE(m.stream(0).counters().size() == 1);
        REQUIRE(m.stream(0).counters()[0].samples().blocks().size() == 3);
        Builder b2;
        b2.history_begin();
        b2.begin_events(100);
        const uint64_t n2 = variant == 1 ? kBlock - 100 : 50;
        for (uint64_t i = 0; i < n2; ++i, t += 10) b2.counter(4, t, i == 20 ? 1000.0 : i == 30 ? -1000.0 : 3.0);
        b2.end_events();
        feed(b2);  // into the last block, inside the history: not summarized yet
        REQUIRE(m.stream(0).counters()[0].samples().size() == 2 * kBlock + 100 + n2);
        CHECK(m.stream(0).counters()[0].max_value() == 6.0);
        m.evict_to(0);
        const CounterSeries& cs = m.stream(0).counters()[0];
        REQUIRE(cs.samples().blocks().size() == 1);  // the last block is never evicted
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
        CHECK(mn == -1000.0);
        CHECK(mx == 1000.0);
        CHECK(cs.min_value() == mn);
        CHECK(cs.max_value() == mx);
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
            INFO("bucket " << bucket);
            CHECK(n == cs.samples().size());
            CHECK(lmn == mn);
            CHECK(lmx == mx);
        }
    }
}

TEST_CASE("hardening: counter min / max keep the values of evicted samples") {
    // The viewer scales a counter plot by them: eviction must not shrink the scale. Variant 1: the evicted block is
    // still unsummarized (inside a history) when it goes.
    constexpr uint64_t kBlock = BlockSeries<CounterSample, 4096>::kBlockItems;
    for (int variant = 0; variant < 2; ++variant) {
        INFO("variant " << variant);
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
        REQUIRE(cs.samples().blocks().size() == 1);
        REQUIRE(cs.samples().blocks().front().front().t > 2000 + 9 * 10);  // the extremes are gone
        Builder b2;
        b2.begin_events(100);
        b2.counter(4, t, 3.0);
        b2.end_events();
        if (variant == 1) b2.history_end();
        feed(b2);
        m.end_manual_source(src);
        m.ingest_all();
        CHECK(cs.min_value() == -20.0);
        CHECK(cs.max_value() == 500.0);
    }
}

TEST_CASE("hardening: equal counter samples of different threads are not duplicates") {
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
    REQUIRE(s.counters().size() == 1);
    CHECK(s.counters()[0].samples().size() == 4);
    CHECK(s.duplicates_dropped() == 0);
    // A reconnect re-sending the same samples (same threads) is still deduplicated.
    ingest(m, b);
    CHECK(s.counters()[0].samples().size() == 4);
    CHECK(s.duplicates_dropped() == 4);
    // The recording thread survives a save / reload.
    const svkt::test::TempPath tmp_path("test_hardening_counters.svkt");
    const std::string& path = tmp_path.str();
    REQUIRE(save_svkt(m, path));
    TraceModel r;
    REQUIRE(r.load_file(path));
    std::error_code ec;
    CHECK(std::filesystem::remove(tmp_path.path(), ec));  // the finished file source released its handle
    REQUIRE(r.streams().size() == 1);
    REQUIRE(r.stream(0).counters().size() == 1);
    const auto& rs = r.stream(0).counters()[0].samples();
    REQUIRE(rs.size() == 4);
    CHECK(r.stream(0).duplicates_dropped() == 0);
    std::vector<uint64_t> ids;
    for (const auto& blk : rs.blocks())
        for (const CounterSample& c : blk) ids.push_back(r.track(c.track).id);
    CHECK(ids == std::vector<uint64_t>{100, 200, 100, 200});
}

// ---------------------------------------------------------------------------------------------------------------
// Memory amplification (R2F-03, R2F-04)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: payload arena pages start small (many streams with one payload each)") {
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
    REQUIRE(m.streams().size() == n);
    // Was 256 KiB of payload page per stream (512 MB here).
    CHECK(m.memory_usage() < size_t(n) * 16 * 1024);
    for (uint32_t i = 0; i < n; ++i) {
        const Track* t = m.find_track(i, 1);
        REQUIRE(t != nullptr);
        const Zone& z = t->lanes()[0].blocks()[0].z[0];
        Payload p = m.payload(i, z.payload);
        REQUIRE(p.args.size() == 1);
        CHECK(p.args[0].i == int64_t(i));
    }
}

TEST_CASE("hardening: payloads of all sizes survive page growth") {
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
    REQUIRE(t != nullptr);
    REQUIRE(t->lanes()[0].size() == texts.size());
    size_t i = 0, ok = 0;
    for (const auto& blk : t->lanes()[0].blocks())
        for (const Zone& z : blk.z) {
            Payload p = m.payload(0, z.payload);
            if (p.args.size() == 1 && p.args[0].s == texts[i]) ++ok;
            ++i;
        }
    CHECK(ok == texts.size());
}

TEST_CASE("hardening: deep zones on fresh tracks cannot allocate unbounded empty lanes") {
    Builder b = preamble();
    const uint32_t n = 3000;
    for (uint32_t i = 0; i < n; ++i) b.zone_msg(1000 + i, 1023, 0, 1, 5000 + i, 6000 + i);
    TraceModel m;
    ingest(m, b);
    CHECK(m.total_zones() == n);
    // Was ~100 KB of empty lanes per track (~300 MB here).
    CHECK(m.memory_usage() < 64u * 1024 * 1024);
    size_t in_lanes = 0, in_overflow = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const Track* t = m.find_track(0, 1000 + i);
        REQUIRE(t != nullptr);
        for (const auto& l : t->lanes()) in_lanes += l.size();
        for (const auto& l : t->overflow_lanes()) {
            in_overflow += l.size();
            for (const auto& blk : l.blocks())
                for (const Zone& z : blk.z) CHECK(z.depth == 1023);  // the recorded depth is kept
        }
    }
    CHECK(in_lanes + in_overflow == n);
    CHECK(in_lanes > 0);

    // Real deep nesting (every depth present) still gets its depth lanes.
    Builder c = preamble(2);
    c.begin_events(100);
    for (uint16_t d = 1024; d-- > 0;) c.zone(1, d, 0, 1, 10000 + d, 200000 - d);
    c.end_events();
    TraceModel m2;
    ingest(m2, c);
    const Track* t = m2.find_track(0, 100);
    REQUIRE(t != nullptr);
    CHECK(t->lanes().size() == 1024);
    CHECK(t->overflow_lanes().empty());
    CHECK(t->zone_count() == 1024);
}

// ---------------------------------------------------------------------------------------------------------------
// Open zone sets (R2F-07)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: a huge open zone set does not make every zone record slow") {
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
    CHECK(seconds_since(t0) < 2.0);  // was O(open x zones): ~4 s
    const Track* t = m.find_track(0, 100);
    REQUIRE(t != nullptr);
    CHECK(t->open_zones().size() == n_open - 2u);
    bool sorted = true, has_removed = false;
    for (size_t i = 0; i < t->open_zones().size(); ++i) {
        const Zone& o = t->open_zones()[i];
        if (o.depth == 30000 || o.depth == 5) has_removed = true;
        if (i && t->open_zones()[i - 1].depth >= o.depth) sorted = false;
    }
    CHECK(sorted);
    CHECK_FALSE(has_removed);
}

// ---------------------------------------------------------------------------------------------------------------
// Dropped ranges (R2F-08)
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("hardening: dropped ranges in any order give the same result; reverse order is not quadratic") {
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
    CHECK(ma.find_track(0, 100)->dropped_count() == mb.find_track(0, 100)->dropped_count());
    REQUIRE(da.size() == db.size());
    bool same = true, ordered = true;
    for (size_t i = 0; i < da.size(); ++i) {
        same = same && da[i].t_from == db[i].t_from && da[i].t_to == db[i].t_to && da[i].count == db[i].count;
        if (i > 1) ordered = ordered && db[i - 1].t_to < db[i].t_from;  // disjoint, sorted (index 0: unknown range)
    }
    CHECK(same);
    CHECK(ordered);

    // 99k reverse-ordered, non-touching ranges (each was inserted at the front: ~1e10 element moves).
    Builder b = preamble();
    const uint64_t n = 99000;
    for (uint64_t i = 0; i < n; ++i) b.dropped(100, 1, 10000 + 10 * (n - i), 10000 + 10 * (n - i) + 1);
    const auto t0 = std::chrono::steady_clock::now();
    TraceModel m;
    ingest(m, b);
    CHECK(seconds_since(t0) < 3.0);
    const Track* t = m.find_track(0, 100);
    REQUIRE(t != nullptr);
    CHECK(t->dropped().size() == n);
    CHECK(t->dropped_count() == n);
    CHECK(std::is_sorted(t->dropped().begin(), t->dropped().end(),
                         [](const DroppedRange& x, const DroppedRange& y) { return x.t_from < y.t_from; }));
}
