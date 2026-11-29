// Unit tests for the viewer's non-GUI logic: formatting, interval packing, PNG encoding, the synthetic generator
// (through the real TraceModel), and the incremental jobs (statistics / find / messages) against the model's own
// reference implementations.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "format.hpp"
#include "histogram_plot.hpp"
#include "jobs.hpp"
#include "png.hpp"
#include "prefs.hpp"
#include "synth.hpp"
#include "timeline.hpp"
#include "timeline_util.hpp"

#include "../../tests/reader/builder.hpp"  // wire message builder (header-only)

#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>

using namespace svkt::viewer;
using namespace svkt::reader;

TEST_CASE("format_duration picks sensible units") {
    CHECK(format_duration(0) == "0 ns");
    CHECK(format_duration(999) == "999 ns");
    CHECK(format_duration(1000) == "1.00 \xC2\xB5s");
    CHECK(format_duration(12345) == "12.3 \xC2\xB5s");
    CHECK(format_duration(999999) == "1.00 ms");
    CHECK(format_duration(2500000) == "2.50 ms");
    CHECK(format_duration(1500000000) == "1.50 s");
    CHECK(format_duration(-2500000) == "-2.50 ms");
    CHECK(format_duration(125ll * 1000000000ll) == "2 min 05 s");
    CHECK(format_duration(7322ll * 1000000000ll) == "2 h 02 min");
    CHECK(format_duration_precise(1234567) == "1.235 ms");
}

TEST_CASE("format_axis_time resolves the step") {
    CHECK(format_axis_time(0, 1000000000) == "0 s");
    CHECK(format_axis_time(1500000000, 500000000) == "1.5 s");
    CHECK(format_axis_time(12345678901ll, 1) == "12.345 678 901 s");
    CHECK(format_axis_time(12345678901ll, 1000) == "12.345678 s");
    CHECK(format_axis_time(206500000, 500000) == "0.2065 s");
    CHECK(format_axis_time(-2000000, 1000000) == "-0.002 s");
    CHECK(format_timestamp(1234567890) == "1.234567 s");
}

TEST_CASE("nice steps and values") {
    CHECK(nice_time_step(1.0, 80) == 100);
    CHECK(nice_time_step(1.0, 101) == 200);
    CHECK(nice_time_step(1000.0, 80) == 100000);
    CHECK(nice_time_step(0.001, 80) == 1);
    CHECK(nice_time_step(3e6, 100) == 500000000);
    CHECK(nice_value_step(10, 5) == doctest::Approx(2));
    CHECK(nice_value_step(0.7, 7) == doctest::Approx(0.1));
    CHECK(format_count(999) == "999");
    CHECK(format_count(1500) == "1.5k");
    CHECK(format_count(2500000) == "2.50M");
    CHECK(format_bytes(1536) == "1.5 KiB");
    CHECK(format_value(1234.6) == "1235");
    CHECK(format_value(0) == "0");
    CHECK(format_wallclock_utc(0) == "1970-01-01 00:00:00.000 UTC");
    CHECK(format_wallclock_utc(1700000000123000000ll) == "2023-11-14 22:13:20.123 UTC");
}

TEST_CASE("wall-clock axis: steps on clock boundaries and labels") {
    constexpr int64_t s = 1000000000ll, mn = 60 * s, h = 60 * mn, d = 24 * h;
    CHECK(nice_wall_step(1000.0, 80) == 100000);  // below a second: 1/2/5 x 10^k
    CHECK(nice_wall_step(5e6, 80) == 500000000);
    CHECK(nice_wall_step(1e7, 80) == s);
    CHECK(nice_wall_step(1.2e8, 100) == 15 * s);  // 12 s -> 15 s, not 20 s
    CHECK(nice_wall_step(4e8, 100) == mn);        // 40 s -> 1 min, not 50 s
    CHECK(nice_wall_step(1.5e10, 100) == 1800 * s);
    CHECK(nice_wall_step(1e11, 100) == 3 * h);
    CHECK(nice_wall_step(1e12, 100) == 2 * d);
    CHECK(nice_wall_step(5e16, 100) == 100000 * d);  // 5.8e4 days -> 10^5 days, the largest step that fits int64
    // The deepest zoom-out (4e17 ns/px): no nice step fits int64 any more, and the step stays at 10^5 days (no
    // signed overflow, no wrapped value).
    CHECK(nice_wall_step(4e17, 80) == 100000 * d);
    CHECK(nice_wall_step(4e17, 1e4) == 100000 * d);
    for (int64_t st :
         {int64_t(100000), int64_t(200000000), s, 15 * s, mn, 5 * mn, h, 3 * h, 12 * h, d, 2 * d, 5 * d, 100000 * d}) {
        const int64_t mi = wall_minor_step(st);
        CHECK(mi > 0);
        CHECK(mi < st);
        CHECK(st % mi == 0);
    }
    const int64_t t = 1700000000ll * s;  // 2023-11-14 22:13:20 (as local-zone ns)
    CHECK(format_wall_tick(t, 2 * d) == "2023-11-14");
    CHECK(format_wall_tick(t - (22 * h + 13 * mn + 20 * s), h) == "2023-11-14");  // midnight: the date
    CHECK(format_wall_tick(t - 20 * s, 5 * mn) == "22:13");
    CHECK(format_wall_tick(t, 10 * s) == "22:13:20");
    CHECK(format_wall_tick(t, 200000000) == "22:13:20");  // whole second below a second step
    CHECK(format_wall_tick(t + 400000000, 200000000) == ".4");
    CHECK(format_wall_tick(t + 482315000, 1000) == ".482315");
    CHECK(format_wall_tick(t + 482315700, 100) == ".482 315 7");
}

TEST_CASE("parse_duration and icontains") {
    int64_t v = 0;
    CHECK(parse_duration("12.5ms", v));
    CHECK(v == 12500000);
    CHECK(parse_duration(" -3 us ", v));
    CHECK(v == -3000);
    CHECK(parse_duration("100", v, 1e6));
    CHECK(v == 100000000);
    CHECK(parse_duration("2 s", v));
    CHECK(v == 2000000000);
    CHECK_FALSE(parse_duration("abc", v));
    CHECK_FALSE(parse_duration("5 parsecs", v));
    CHECK(icontains("Process_Request", "request"));
    CHECK(icontains("anything", ""));
    CHECK_FALSE(icontains("abc", "abcd"));
    CHECK(to_lower_ascii("MiXeD") == "mixed");
}

TEST_CASE("pack_intervals is optimal and bounded") {
    // Brute-force check against the maximum overlap on random interval sets.
    uint64_t rng = 99;
    auto rnd = [&](uint32_t n) {
        rng = svkt::proto::splitmix64(rng);
        return uint32_t(rng % n);
    };
    for (int iter = 0; iter < 200; ++iter) {
        std::vector<Interval> iv;
        const uint32_t n = 1 + rnd(60);
        for (uint32_t i = 0; i < n; ++i) {
            const int64_t b = rnd(1000);
            iv.push_back(Interval{b, b + 1 + rnd(200)});
        }
        // Maximum overlap (touching endpoints share a row: [a,b] and [b,c] do not overlap).
        uint32_t max_overlap = 0;
        for (int64_t t = 0; t < 1300; ++t) {
            uint32_t c = 0;
            for (const auto& x : iv) c += (x.begin <= t && t < x.end) ? 1 : 0;
            max_overlap = std::max(max_overlap, c);
        }
        uint32_t rows = 0;
        bool over = false;
        const auto row = pack_intervals(iv, 1000, &rows, &over);
        CHECK(rows == max_overlap);
        CHECK_FALSE(over);
        for (size_t i = 0; i < iv.size(); ++i)
            for (size_t j = i + 1; j < iv.size(); ++j)
                if (row[i] == row[j]) CHECK((iv[i].end <= iv[j].begin || iv[j].end <= iv[i].begin));
        // Bounded: never more rows than allowed, overlap reported.
        const auto row2 = pack_intervals(iv, 2, &rows, &over);
        CHECK(rows <= 2);
        for (uint32_t r : row2) CHECK(r < 2);
        CHECK(over == (max_overlap > 2));
    }
}

TEST_CASE("fiber names: short name and group key") {
    // GCC / Clang __PRETTY_FUNCTION__ and MSVC __FUNCSIG__ style.
    CHECK(fiber_short_name("async::Task<bool> Net::GatewayClient::fetchJson(std::string)") ==
          "Net::GatewayClient::fetchJson");
    CHECK(fiber_short_name("class async::Task<bool> __cdecl Store::Cache::remove(class std::basic_string<char,"
                           "struct std::char_traits<char>,class std::allocator<char> >)") == "Store::Cache::remove");
    CHECK(fiber_short_name("std::map<int, std::pair<int, int> > ns::f<std::vector<int> >(int)") ==
          "ns::f<std::vector<int> >");
    CHECK(fiber_short_name("bool Foo::operator()(int) const") == "Foo::operator()");
    CHECK(fiber_short_name("bool Foo::operator<(const Foo&) const") == "Foo::operator<");
    CHECK(fiber_short_name("Task<void> run()") == "run");
    CHECK(fiber_short_name("Task<int>* ns::make(int)") == "ns::make");
    // Lambdas: MSVC numbers them, g++ appends a marker to the function around them (kept, so that the lambda is not
    // named like that function).
    CHECK(fiber_short_name("struct Task __cdecl main::<lambda_1>::operator ()(int) const") ==
          "main::<lambda_1>::operator ()");
    CHECK(fiber_short_name("Net::Session::run(int)::<lambda(std::vector<int>)>") ==
          "Net::Session::run(int)::<lambda(std::vector<int>)>");
    CHECK(fiber_short_name("Task<void> run()::<lambda()>::<lambda(int)>") == "run()::<lambda()>::<lambda(int)>");
    // A short name is left alone (the client names TracedPromise coroutines with it).
    for (const char* n : {"Net::GatewayClient::fetchJson", "ns::f<std::vector<int> >", "Foo::operator()",
                          "main::<lambda_1>::operator ()", "run()::<lambda()>::<lambda(int)>"})
        CHECK(fiber_short_name(n) == n);
    // Cut off by the producer's 47-byte fiber name limit: a return type and a qualified name are still recognised.
    CHECK(fiber_short_name("async::Task<bool> Media::PreviewRenderer::rende") == "Media::PreviewRenderer::rende");
    CHECK(fiber_short_name("async::Task<std::vector<std::pair<int, std::str") ==
          "async::Task<std::vector<std::pair<int, std::str");
    // Plain names stay as they are.
    CHECK(fiber_short_name("conn 17") == "conn 17");
    CHECK(fiber_short_name("conn (retry)") == "conn (retry)");
    CHECK(fiber_short_name("") == "");
    CHECK(fiber_short_name("grab camera 2") == "grab camera 2");

    CHECK(fiber_group_key("conn 17") == "conn #");
    CHECK(fiber_group_key("conn 0x1f") == "conn #");
    CHECK(fiber_group_key("conn #17") == "conn #");
    CHECK(fiber_group_key("cam2 frame 7/12") == "cam2 frame #/#");
    CHECK(fiber_group_key("async::Task<bool> Net::Gateway::wait(int)") == "Net::Gateway::wait");
    CHECK(fiber_group_key("Foo::bar2(int)") == "Foo::bar2");
    CHECK(fiber_group_key("") == "(unnamed)");
    CHECK(fiber_group_key("17") == "#");

    // The client's name of a lambda coroutine (g++, clang: svkt::coroutine_name) is left alone, and its line is not
    // an id: two lambdas of one function are two groups.
    for (const char* n : {"Net::Session::run::<lambda:31>", "Foo::operator()::<lambda:58>", "<lambda:7>"}) {
        CHECK(fiber_short_name(n) == n);
        CHECK(fiber_group_key(n) == n);
    }
    CHECK(fiber_group_key("Net::Session::run::<lambda:31>") != fiber_group_key("Net::Session::run::<lambda:34>"));
    CHECK(fiber_group_key("conn 17 <lambda:31>") == "conn # <lambda:31>");
}

TEST_CASE("PNG encoder produces a valid stored-deflate PNG") {
    const int w = 37, h = 19;
    std::vector<uint8_t> px(size_t(w) * h * 3);
    for (size_t i = 0; i < px.size(); ++i) px[i] = uint8_t(i * 7 + 3);
    const auto png = encode_png(w, h, 3, px.data(), false);
    REQUIRE(png.size() > 8 + 25 + 12);
    CHECK(std::memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) == 0);
    // Walk the chunks and verify the CRCs.
    size_t pos = 8;
    std::vector<uint8_t> idat;
    int chunks = 0;
    auto be32 = [&](size_t p) {
        return (uint32_t(png[p]) << 24) | (uint32_t(png[p + 1]) << 16) | (uint32_t(png[p + 2]) << 8) | png[p + 3];
    };
    while (pos + 12 <= png.size()) {
        const uint32_t len = be32(pos);
        const std::string type(reinterpret_cast<const char*>(&png[pos + 4]), 4);
        CHECK(crc32(&png[pos + 4], len + 4) == be32(pos + 8 + len));
        if (type == "IHDR") {
            CHECK(be32(pos + 8) == uint32_t(w));
            CHECK(be32(pos + 12) == uint32_t(h));
        }
        if (type == "IDAT") idat.insert(idat.end(), png.begin() + long(pos + 8), png.begin() + long(pos + 8 + len));
        pos += 12 + len;
        ++chunks;
    }
    CHECK(pos == png.size());
    CHECK(chunks == 3);
    // Inflate the stored blocks and compare with filter-0 scanlines.
    REQUIRE(idat.size() > 6);
    CHECK((idat[0] * 256 + idat[1]) % 31 == 0);
    std::vector<uint8_t> raw;
    size_t p = 2;
    for (;;) {
        const uint8_t hdr = idat[p];
        const uint16_t n = uint16_t(idat[p + 1] | (idat[p + 2] << 8));
        const uint16_t nn = uint16_t(idat[p + 3] | (idat[p + 4] << 8));
        CHECK(uint16_t(~n) == nn);
        raw.insert(raw.end(), idat.begin() + long(p + 5), idat.begin() + long(p + 5 + n));
        p += 5 + n;
        if (hdr & 1) break;
    }
    const uint32_t adler =
        (uint32_t(idat[p]) << 24) | (uint32_t(idat[p + 1]) << 16) | (uint32_t(idat[p + 2]) << 8) | idat[p + 3];
    CHECK(adler == adler32(raw.data(), raw.size()));
    REQUIRE(raw.size() == size_t(h) * (size_t(w) * 3 + 1));
    for (int y = 0; y < h; ++y) {
        CHECK(raw[size_t(y) * (w * 3 + 1)] == 0);
        CHECK(std::memcmp(&raw[size_t(y) * (w * 3 + 1) + 1], &px[size_t(y) * w * 3], size_t(w) * 3) == 0);
    }
    CHECK(crc32(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xCBF43926u);
    CHECK(adler32(reinterpret_cast<const uint8_t*>("Wikipedia"), 9) == 0x11E60398u);
}

namespace {

struct Loaded {
    TraceModel m;
    uint64_t zones = 0, slices = 0, events = 0;
};

void load_synth(Loaded& L, const SynthOptions& so) {
    const SourceId src = L.m.add_manual_source("test");
    SynthGenerator gen(so, [&](uint32_t sid, std::vector<uint8_t>&& b) { L.m.feed(src, sid, b.data(), b.size()); });
    while (gen.step(50000)) L.m.ingest(IngestBudget{2.0, ~0ull});  // interleave like the viewer does
    gen.finish();
    L.m.end_manual_source(src);
    L.m.ingest_all();
    L.zones = gen.zones();
    L.slices = gen.fiber_slices();
    L.events = gen.events();
}

}  // namespace

TEST_CASE("synthetic generator feeds a consistent multi-process trace") {
    for (bool history : {false, true}) {
        CAPTURE(history);
        Loaded L;
        SynthOptions so;
        so.zones = 150000;
        so.streams = 3;
        so.threads = 6;
        so.fibers = 4;
        so.history = history;
        so.batch_bytes = 64 * 1024;
        load_synth(L, so);
        CHECK(L.zones >= so.zones);
        REQUIRE(L.m.streams().size() == 3);
        CHECK(L.m.total_zones() == L.zones + L.slices);
        CHECK(L.m.total_events() == L.events);
        uint64_t dups = 0, malformed = 0, overflow = 0;
        bool have_open = false, have_dropped = false, have_tiers = false, have_fiber = false, have_counters = true;
        for (const auto& s : L.m.streams()) {
            dups += s->duplicates_dropped();
            malformed += s->malformed_count();
            overflow += s->overflow_count();
            CHECK(s->frame_sets().size() == 1);
            have_counters = have_counters && s->counters().size() == 2;
            CHECK(s->messages().size() > 0);
            CHECK(s->synchronized());
        }
        CHECK(dups == 0);
        CHECK(malformed == 0);
        CHECK(overflow > 0);  // CROSS_CONTEXT zones
        CHECK(have_counters);
        for (const auto& t : L.m.tracks()) {
            if (!t->open_zones().empty()) have_open = true;
            if (!t->dropped().empty()) have_dropped = true;
            if (!t->tier_coverage().empty()) have_tiers = true;
            if (t->is_fiber() && t->zone_count() > 0) have_fiber = true;
        }
        CHECK(have_open);
        CHECK(have_dropped);
        CHECK(have_tiers);
        CHECK(have_fiber);
        // Flows: chains exist, and at least one crosses processes.
        CHECK(L.m.flow_point_count() != 0);
        bool cross = false;
        std::set<uint64_t> ids;
        size_t n = 0;
        L.m.for_each_flow_point([&](uint32_t, const FlowPointData& fp) {
            if (n++ % 7 == 0 && ids.size() < 3000) ids.insert(fp.flow_id);
        });
        for (uint64_t id : ids) {
            const auto chain = L.m.flow_chain(id);
            std::set<uint32_t> streams;
            for (const auto& p : chain) streams.insert(p.stream);
            if (streams.size() > 1) cross = true;
        }
        CHECK(cross);
    }
}

TEST_CASE("realtime synthetic data follows the consumer clock") {
    TraceModel m;
    const SourceId src = m.add_manual_source("rt");
    SynthOptions so;
    so.realtime = true;
    so.streams = 2;
    so.threads = 3;
    so.gap_scale = 4;
    // Read before the generator anchors its stream time (in its constructor) to the consumer clock: construction can
    // take milliseconds (sanitizer builds).
    const int64_t t0 = int64_t(monotonic_ns());
    SynthGenerator gen(so, [&](uint32_t sid, std::vector<uint8_t>&& b) { m.feed(src, sid, b.data(), b.size()); });
    gen.step_until(300000000);  // pretend 300 ms have passed
    m.ingest_all();
    REQUIRE(m.streams().size() == 2);
    CHECK(m.total_zones() > 100);
    // Same clock domain as this process: placed 1:1 on the consumer timeline, never in the future of t0 + 300 ms.
    CHECK(m.timeline_last() <= t0 + 300000000 + 50000000);
    CHECK(m.timeline_first() >= t0 - 1000000);
    const uint64_t before = m.total_zones();
    gen.step_until(600000000);
    m.ingest_all();
    CHECK(m.total_zones() > before);
}

namespace {

std::map<std::string, std::pair<uint64_t, int64_t>> as_map(const std::vector<NameStats>& v) {
    std::map<std::string, std::pair<uint64_t, int64_t>> out;
    for (const auto& r : v) out[r.name] = {r.count, r.total_ns};
    return out;
}
std::map<std::string, std::pair<uint64_t, int64_t>> as_map(const std::vector<StatsRow>& v) {
    std::map<std::string, std::pair<uint64_t, int64_t>> out;
    for (const auto& r : v) out[r.name == "<unnamed>" ? std::string() : r.name] = {r.count, r.total_ns};
    return out;
}

}  // namespace

TEST_CASE("incremental statistics match the model's range_statistics") {
    Loaded L;
    SynthOptions so;
    so.zones = 120000;
    load_synth(L, so);
    const int64_t f = L.m.timeline_first(), l = L.m.timeline_last();
    struct R {
        int64_t a, b;
    };
    const R ranges[] = {{f, l}, {f + (l - f) / 3, f + (l - f) / 3 + (l - f) / 50}, {kTimeMin, kTimeMax}};
    for (const R& r : ranges) {
        for (bool clip : {false, true}) {
            StatsJob job;
            StatsJob::Params p;
            p.t0 = r.a;
            p.t1 = r.b;
            p.clip = clip;
            job.start(L.m, p);
            int steps = 0;
            // A tiny budget forces many resumptions (exercises the resume-by-time logic).
            while (!job.advance(L.m, 0.0)) ++steps;
            if (sat_sub(r.b, r.a) > (l - f) / 2) CHECK(steps > 10);  // saturating: {kTimeMin, kTimeMax}
            StatsOptions so2;
            so2.clip = clip;
            const auto ref =
                as_map(L.m.range_statistics(r.a == kTimeMin ? kTimeMin : r.a, r.b == kTimeMax ? kTimeMax : r.b, so2));
            const auto got = as_map(job.results());
            CHECK(got == ref);
            // The same distributions (percentiles), bucket for bucket.
            std::map<std::string, const DurationHistogram*> ref_hist;
            const auto ref_rows =
                L.m.range_statistics(r.a == kTimeMin ? kTimeMin : r.a, r.b == kTimeMax ? kTimeMax : r.b, so2);
            for (const auto& row : ref_rows) ref_hist[row.name] = &row.hist;
            for (const StatsRow& row : job.results()) {
                const auto it = ref_hist.find(row.name == "<unnamed>" ? std::string() : row.name);
                REQUIRE(it != ref_hist.end());
                CHECK(row.hist == *it->second);
                CHECK(row.hist.count() == row.count);
                CHECK(row.hist.min_value() == row.min_ns);
                CHECK(row.hist.max_value() == row.max_ns);
            }
        }
    }
}

TEST_CASE("duration histogram on a log axis: bins keep the counts, ticks are round") {
    DurationHistogram h;
    LogBins lb = log_bins(h, 50);
    CHECK(lb.counts.size() == 50);
    CHECK(lb.max_count() == 0);
    // Log-uniform from 1 us to 10 ms, plus one outlier at 1 s: spread smoothly, the outlier in the last bin.
    for (int i = 0; i < 40000; ++i) h.add(int64_t(std::pow(10.0, 3.0 + 4.0 * (i + 0.5) / 40000)));
    h.add(1000000000);
    lb = log_bins(h, 100);
    double sum = 0;
    for (double c : lb.counts) {
        CHECK(c >= 0);
        sum += c;
    }
    CHECK(sum == doctest::Approx(double(h.count())).epsilon(1e-9));
    CHECK(lb.x0 == doctest::Approx(std::log2(double(h.min_value()))));
    CHECK(lb.x1 == doctest::Approx(std::log2(1e9 + 1)));
    CHECK(lb.counts.back() == doctest::Approx(1.0));
    // No sawtooth from the buckets' uneven widths on a log axis: neighbouring bins of the log-uniform part are
    // within 25 % of each other (one bucket per bin would differ by up to 2x between the ends of a power of two).
    const int b0 = int((std::log2(2e3) - lb.x0) / (lb.x1 - lb.x0) * 100),
              b1 = int((std::log2(5e6) - lb.x0) / (lb.x1 - lb.x0) * 100);
    for (int i = b0; i < b1; ++i)
        CHECK(lb.counts[size_t(i + 1)] == doctest::Approx(lb.counts[size_t(i)]).epsilon(0.25));
    // A single value: one bar in the middle of an axis one power of two wide, whose bins are no narrower than a
    // bucket (at most 1 / log2(17/16) = 11.4 per power of two).
    for (int n : {6, 7, 200}) {
        DurationHistogram one;
        one.add(1000, 5);
        lb = log_bins(one, n);
        CHECK(lb.x1 - lb.x0 == doctest::Approx(1.0));
        CHECK(lb.counts.size() == size_t(std::min(n, 11)));
        CHECK(lb.counts[lb.counts.size() / 2] == doctest::Approx(5.0));
    }
    // Few zones: one bar per occupied bucket, none split over two bins, none outside the axis.
    DurationHistogram few;
    for (int64_t d : {101000, 104000, 117000, 131000}) few.add(d);
    lb = log_bins(few, 200);
    CHECK(lb.counts.size() <= 12);
    size_t bars = 0;
    double few_sum = 0;
    for (double c : lb.counts) {
        CHECK((c == 0 || c == 1 || c == 2));
        bars += c > 0;
        few_sum += c;
    }
    CHECK(few_sum == 4);
    CHECK(bars >= 3);
    CHECK(bars <= 4);
    // Ticks: powers of ten over wide axes, 1-2-5 over narrow ones.
    const auto wide = log_ticks(std::log2(500.0), std::log2(2e7));
    REQUIRE(wide.size() == 5);
    CHECK(wide.front() == doctest::Approx(1e3));
    CHECK(wide.back() == doctest::Approx(1e7));
    const auto narrow = log_ticks(std::log2(150.0), std::log2(600.0));
    REQUIRE(narrow.size() == 2);
    CHECK(narrow[0] == doctest::Approx(200.0));
    CHECK(narrow[1] == doctest::Approx(500.0));
    CHECK(format_tick(1e3) == "1 \xC2\xB5s");
    CHECK(format_tick(2e7) == "20 ms");
    CHECK(format_tick(500) == "500 ns");
}

TEST_CASE("find job and message index") {
    Loaded L;
    SynthOptions so;
    so.zones = 80000;
    load_synth(L, so);
    // Exact name: count equals the per-name statistics.
    FindJob fj;
    fj.start(L.m, "infer", true, false);
    while (!fj.advance(L.m, 0.0)) {
    }
    const auto stats = L.m.range_statistics(kTimeMin, kTimeMax);
    uint64_t expect = 0;
    for (const auto& r : stats)
        if (r.name == "infer") expect = r.count;
    CHECK(expect > 0);
    CHECK(fj.total_matches() == expect);
    CHECK(std::is_sorted(fj.hits().begin(), fj.hits().end(),
                         [](const FindHit& a, const FindHit& b) { return a.begin_tl < b.begin_tl; }));
    for (size_t i = 0; i < fj.hits().size(); i += 97) {
        const Zone* z = L.m.resolve(fj.hits()[i].ref);
        REQUIRE(z != nullptr);
        CHECK(L.m.zone_name(*z) == "infer");
    }
    // Substring, case-insensitive: "TILE_" matches the runtime names.
    fj.start(L.m, "TILE_", false, false);
    while (!fj.advance(L.m, 0.5)) {
    }
    CHECK(fj.total_matches() > 0);
    const uint64_t gen = fj.generation();
    fj.clear();
    CHECK(fj.generation() != gen);

    MessageIndex mi;
    uint64_t total = 0;
    for (const auto& s : L.m.streams()) total += s->messages().size();
    int updates = 0;
    for (int i = 0; i < 100000 && (mi.rows().empty() || mi.building()); ++i, ++updates) mi.update(L.m, 0.0, 0);
    CHECK(mi.rows().size() == total);
    CHECK(std::is_sorted(mi.rows().begin(), mi.rows().end(),
                         [](const MessageRow& a, const MessageRow& b) { return a.t_tl < b.t_tl; }));
    // The budgeted k-way merge gives exactly the stable order of the concatenated per-stream lists.
    {
        std::vector<MessageRow> expect_rows;
        for (const auto& s : L.m.streams())
            for (uint64_t i = 0; i < s->messages().size(); ++i)
                expect_rows.push_back(MessageRow{s->to_timeline(s->messages()[i].t), s->index, i});
        std::stable_sort(expect_rows.begin(), expect_rows.end(),
                         [](const MessageRow& a, const MessageRow& b) { return a.t_tl < b.t_tl; });
        REQUIRE(expect_rows.size() == mi.rows().size());
        size_t mismatches = 0;
        for (size_t i = 0; i < expect_rows.size(); ++i)
            if (expect_rows[i].stream != mi.rows()[i].stream || expect_rows[i].index != mi.rows()[i].index)
                ++mismatches;
        CHECK(mismatches == 0);
        // With a zero budget every update does a bounded slice: the merge took more than one update.
        CHECK(updates > int(total / 512));
    }
    mi.set_filter("00 FRAMES", 0);
    for (int i = 0; i < 1000; ++i) {
        mi.update(L.m, 0.0, 0);
        if (!mi.building()) break;
    }
    CHECK(mi.rows().size() > 0);
    CHECK(mi.rows().size() <= total);
    mi.set_filter("", 2);  // Important+ only
    for (int i = 0; i < 1000; ++i) {
        mi.update(L.m, 0.0, 0);
        if (!mi.building()) break;
    }
    for (const auto& r : mi.rows()) CHECK(L.m.stream(r.stream).messages()[r.index].level >= 2);
}

TEST_CASE("find job skips the given processes") {
    Loaded L;
    SynthOptions so;
    so.zones = 30000;
    so.streams = 3;
    load_synth(L, so);
    REQUIRE(L.m.streams().size() == 3);
    auto run = [&](FindJob& fj, std::vector<uint32_t> skip) {
        fj.start(L.m, "infer", true, false, FindJob::Keep::Earliest, false, std::move(skip));
        while (!fj.advance(L.m, 0.0)) {
        }
    };
    // Matches per process, all processes searched.
    FindJob all;
    run(all, {});
    std::vector<uint64_t> per_stream(3, 0);
    for (const FindHit& h : all.hits()) ++per_stream[L.m.track(h.ref.track).stream];
    REQUIRE(all.total_matches() == all.hits().size());  // (not truncated: the counts below are complete)
    for (uint64_t n : per_stream) CHECK(n > 0);
    // Process 1 skipped: only matches of 0 and 2, and all of them.
    FindJob fj;
    run(fj, {1});
    CHECK(fj.skip_streams() == std::vector<uint32_t>{1});
    CHECK(fj.total_matches() == per_stream[0] + per_stream[2]);
    for (const FindHit& h : fj.hits()) CHECK(L.m.track(h.ref.track).stream != 1);
    // Every process skipped: finished at once, no matches.
    fj.start(L.m, "infer", true, false, FindJob::Keep::Earliest, false, {0, 1, 2});
    CHECK_FALSE(fj.running());
    CHECK(fj.has_results());
    CHECK(fj.total_matches() == 0);
    CHECK(fj.hits().empty());
}

TEST_CASE("find job keeps the first matches of the sort order when the list is truncated") {
    Loaded L;
    SynthOptions so;
    so.zones = 300000;
    load_synth(L, so);
    // A one-letter query that matches more than kMaxHits zones.
    FindJob fj;
    std::string query;
    for (const char* q : {"e", "a", "i", "o", "r", "n", "t"}) {
        fj.start(L.m, q, false, false);
        while (!fj.advance(L.m, 0.0)) {
        }
        if (fj.truncated()) {
            query = q;
            break;
        }
    }
    REQUIRE_MESSAGE(!query.empty(), "no query matched more than kMaxHits zones");
    // Reference: begin (timeline) and duration of all matching non-fiber zones.
    std::vector<int64_t> all_begin, all_dur;
    ZoneScan scan;
    scan.reset(L.m, {}, ZoneScan::Range{});
    WorkBudget budget(1e9);
    while (!scan.run(L.m, budget, [&](uint32_t ti, int32_t, const Zone& z) {
        if ((z.flags & zflags::FiberSlice) != 0 || !icontains(L.m.zone_name(z), query)) return;
        all_begin.push_back(L.m.stream(L.m.track(ti).stream).to_timeline(z.begin));
        all_dur.push_back(z.duration());
    })) {
    }
    REQUIRE(all_dur.size() > FindJob::kMaxHits);
    // The kept keys must be exactly the first kMaxHits keys of the keep order.
    auto first_n = [](std::vector<int64_t> v, bool descending) {
        if (descending) std::sort(v.begin(), v.end(), std::greater<>());
        else std::sort(v.begin(), v.end());
        v.resize(FindJob::kMaxHits);
        return v;
    };
    using K = FindJob::Keep;
    for (const K keep : {K::Earliest, K::Latest, K::Shortest, K::Longest}) {
        CAPTURE(int(keep));
        fj.start(L.m, query, false, false, keep);
        while (!fj.advance(L.m, 0.0)) {
        }
        CHECK(fj.keep() == keep);
        CHECK(fj.total_matches() == all_dur.size());
        REQUIRE(fj.hits().size() == FindJob::kMaxHits);
        CHECK(std::is_sorted(fj.hits().begin(), fj.hits().end(),
                             [](const FindHit& a, const FindHit& b) { return a.begin_tl < b.begin_tl; }));
        const bool by_dur = keep == K::Shortest || keep == K::Longest;
        const bool desc = keep == K::Latest || keep == K::Longest;
        std::vector<int64_t> kept;
        for (const FindHit& h : fj.hits()) kept.push_back(by_dur ? h.duration : h.begin_tl);
        kept = first_n(std::move(kept), desc);
        CHECK(kept == first_n(by_dur ? all_dur : all_begin, desc));
        if (keep == K::Longest) CHECK(kept.front() == fj.max_ns());
        if (keep == K::Shortest) CHECK(kept.front() == fj.min_ns());
    }
}

TEST_CASE("find job by name: exactly that name, whole and case-sensitive, no arguments; the unnamed zones") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    using svkt::test::TestArg;
    TraceModel m;
    const SourceId src = m.add_manual_source("by-name");
    Builder b;
    b.hello(8, 1.0, "find-name-domain");
    b.clock(0, 0, 1700000000000000000ull);
    // Two names longer than the Find field (255 bytes) that differ only after 300 bytes.
    const std::string common(300, 'n');
    const std::string long_a = common + "<int>", long_b = common + "<float>";
    b.str(1, "decode");
    b.str(2, "decode_header");
    b.str(3, "Decode");
    b.str(4, "other");
    b.str(5, long_a);
    b.str(6, long_b);
    b.str(7, "what");
    for (uint32_t i = 1; i <= 6; ++i) b.loc(i, i, 0, 0, 10 + i, 0, 1);
    b.loc(7, 0, 0, 0, 20, 0, 1);  // no name
    b.track(1, P::TrackKind::Thread, "main", 1);
    // Zone i lasts 1000 + i ns.
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 10000, 11000);                                 // 0 decode
    b.zone(1, 0, 2, 0, 20000, 21001);                                 // 1 decode_header
    b.zone(1, 0, 3, 0, 30000, 31002);                                 // 2 Decode
    b.zone(1, 0, 4, 0, 40000, 41003, {}, {TestArg::S(7, "decode")});  // 3 other, what=decode
    b.zone(1, 0, 5, 0, 50000, 51004);                                 // 4 long a
    b.zone(1, 0, 6, 0, 60000, 61005);                                 // 5 long b
    b.zone(1, 0, 7, 0, 70000, 71006);                                 // 6 unnamed
    b.zone(1, 0, 1, 0, 80000, 81007);                                 // 7 decode
    b.end_events();
    m.feed(src, 0, b.out.data(), b.out.size());
    m.end_manual_source(src);
    m.ingest_all();
    REQUIRE(m.total_zones() == 8);

    FindJob fj;
    using V = std::vector<int>;
    auto ids = [&] {
        while (!fj.advance(m, 0.0)) {
        }
        V out;
        for (const FindHit& h : fj.hits()) out.push_back(int(h.duration - 1000));
        CHECK(fj.total_matches() == out.size());
        return out;
    };
    auto by_name = [&](const std::string& name) {
        fj.start_name(m, name, false);
        CHECK(fj.by_name());
        CHECK(fj.active());
        return ids();
    };
    CHECK(by_name("decode") == V{0, 7});
    CHECK(by_name("Decode") == V{2});
    CHECK(by_name(long_a) == V{4});
    CHECK(by_name(long_b) == V{5});
    CHECK(by_name("") == V{6});  // (the Statistics row "<unnamed>")
    CHECK(by_name("<unnamed>").empty());
    // Another keep order or other skipped processes: still by name.
    fj.start_name(m, "decode", false);
    ids();
    fj.restart(m, FindJob::Keep::Longest, {});
    CHECK(fj.by_name());
    CHECK(ids() == V{0, 7});
    // A text search is still by part of the name and by argument, case-insensitive.
    fj.start(m, "decode", false, false, FindJob::Keep::Earliest, true);
    CHECK_FALSE(fj.by_name());
    CHECK(ids() == V{0, 1, 2, 3, 7});
    fj.start(m, common.substr(0, 255), false, false, FindJob::Keep::Earliest, false);
    CHECK(ids() == V{4, 5});

    // Statistics marks the unnamed row (a zone really named "<unnamed>" would have a row of its own).
    StatsJob sj;
    StatsJob::Params params;
    params.t0 = m.timeline_first();
    params.t1 = m.timeline_last();
    sj.start(m, params);
    while (!sj.advance(m, 0.0)) {
    }
    size_t unnamed = 0;
    for (const StatsRow& r : sj.results())
        if (r.unnamed) {
            ++unnamed;
            CHECK(r.name == "<unnamed>");
            CHECK(r.count == 1);
        }
    CHECK(unnamed == 1);
}

TEST_CASE("find job matches zone arguments: key, value and key=value") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    using svkt::test::TestArg;
    TraceModel m;
    const SourceId src = m.add_manual_source("args");
    Builder b;
    b.hello(7, 1.0, "find-args-domain");
    b.clock(0, 0, 1700000000000000000ull);
    b.str(1, "grab");
    b.str(2, "Camera");
    b.str(3, "exposure_us");
    b.str(4, "left");
    b.str(5, "score");
    b.str(6, "left_join");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.loc(2, 6, 0, 0, 11, 0, 1);
    b.track(1, P::TrackKind::Thread, "main", 1);
    // Zone i lasts 1000 + i ns (its identity below).
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 10000, 11000, {}, {TestArg::Id(2, 4), TestArg::I(3, 1500)});      // Camera=left (string id)
    b.zone(1, 0, 1, 0, 20000, 21001, {}, {TestArg::S(2, "Right"), TestArg::I(3, -20)});  // Camera=Right (inline)
    b.zone(1, 0, 1, 0, 30000, 31002, {}, {TestArg::F(5, 0.25), TestArg::B(2, true)});
    b.zone(1, 0, 1, 0, 40000, 41003, {{1, 42}});  // a payload with a flow and no arguments
    b.zone(1, 0, 2, 0, 50000, 51004);             // named "left_join", no payload
    b.end_events();
    m.feed(src, 0, b.out.data(), b.out.size());
    m.end_manual_source(src);
    m.ingest_all();
    REQUIRE(m.total_zones() == 5);

    FindJob fj;
    // The zones found (by index), in time order; `by_arg` receives those found through an argument.
    auto find = [&](const char* query, bool exact, bool args, std::vector<int>* by_arg = nullptr) {
        fj.start(m, query, exact, false, FindJob::Keep::Earliest, args);
        while (!fj.advance(m, 0.0)) {
        }
        std::vector<int> out;
        uint64_t n_by_arg = 0;
        for (const FindHit& h : fj.hits()) {
            out.push_back(int(h.duration - 1000));
            if (h.by_arg) {
                ++n_by_arg;
                if (by_arg) by_arg->push_back(int(h.duration - 1000));
            }
        }
        CHECK(fj.total_matches() == out.size());
        CHECK(fj.matches_by_arg() == n_by_arg);
        CHECK(fj.args() == args);
        return out;
    };
    using V = std::vector<int>;
    // Names only: as before.
    CHECK(find("left", false, false) == V{4});
    CHECK(find("grab", false, false) == V{0, 1, 2, 3});
    // With arguments: the value of a string-id argument; a zone found by its name is not "by argument".
    V by_arg;
    CHECK(find("left", false, true, &by_arg) == V{0, 4});
    CHECK(by_arg == V{0});
    by_arg.clear();
    CHECK(find("grab", false, true, &by_arg) == V{0, 1, 2, 3});
    CHECK(by_arg.empty());
    // Keys, inline strings, numbers and booleans as the panels show them; case-insensitive.
    CHECK(find("camera", false, true) == V{0, 1, 2});
    CHECK(find("RIGHT", false, true) == V{1});
    CHECK(find("1500", false, true) == V{0});
    CHECK(find("-20", false, true) == V{1});
    CHECK(find("0.25", false, true) == V{2});
    CHECK(find("true", false, true) == V{2});
    // key=value: the query spans the '='.
    CHECK(find("camera=ri", false, true) == V{1});
    CHECK(find("a=l", false, true) == V{0});
    CHECK(find("exposure_us=-20", false, true) == V{1});
    CHECK(find("camera=left_join", false, true).empty());
    // Exact: the whole key, value or key=value.
    CHECK(find("LEFT", true, true) == V{0});
    CHECK(find("camera=right", true, true) == V{1});
    CHECK(find("score=0.25", true, true) == V{2});
    CHECK(find("camera=ri", true, true).empty());
    CHECK(find("exposure", true, true).empty());
    CHECK(find("exposure_us", true, true) == V{0, 1});

    // arg_matches on its own: keys and values holding a '='.
    Arg a;
    a.key = "k=v";
    a.type = P::ArgType::StrInline;
    a.s = "x=y";
    CHECK(arg_matches(a, "k=v=x=y", true));
    CHECK_FALSE(arg_matches(a, "k=v=x", true));
    CHECK(arg_matches(a, "v=x", false));
    CHECK(arg_matches(a, "=", false));
    CHECK_FALSE(arg_matches(a, "y=x", false));

    // for_each_arg: recorded order, stops when asked, nothing for a payload without arguments.
    const Track& t = m.track(0);
    std::vector<std::string> seen;
    int calls = 0;
    for (const ZoneLane& lane : t.lanes()) {
        for (ZoneLane::Pos p = lane.first_visible(kTimeMin); lane.valid(p); lane.next(p)) {
            const Zone& z = lane.at(p);
            m.for_each_arg(t.stream, z.payload, [&](const Arg& x) {
                seen.push_back(std::string(x.key) + "=" + format_arg_value(x));
                return true;
            });
            m.for_each_arg(t.stream, z.payload, [&](const Arg&) {
                ++calls;
                return false;
            });
        }
    }
    CHECK(seen == std::vector<std::string>{"Camera=left", "exposure_us=1500", "Camera=Right", "exposure_us=-20",
                                           "score=0.25", "Camera=true"});
    CHECK(calls == 3);
}

TEST_CASE("timeline flow cache follows live flow points incrementally") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    TraceModel m;
    const SourceId src = m.add_manual_source("live");
    auto feed = [&](const Builder& b) {
        m.feed(src, 0, b.out.data(), b.out.size());
        m.ingest();
        m.flush_pending();
    };
    Builder b;
    b.hello(9, 1.0, "flow-domain");
    b.clock(0, 0, 1700000000000000000ull);
    b.clock(4000000000ull, 4000000000ull, 1700000004000000000ull);
    b.str(1, "loop");
    b.loc(1, 1);
    b.track(1, P::TrackKind::Thread, "main", 1);
    b.zone_msg(1, 0, 1, 0, 1000, 3000000000ull);
    b.begin_events(1);
    b.flow(1, 0x101, 5000);
    b.end_events();
    feed(b);
    const ZoneRef ref{m.find_track(0, 1)->index, 0, 1000};
    Timeline tl(m);
    CHECK(tl.flows_of(ref) == std::vector<uint64_t>{0x101});
    Builder c;
    c.begin_events(1);
    c.flow(1, 0x102, 6000);           // inside the zone: picked up without a full rescan
    c.flow(1, 0x103, 3500000000ull);  // outside
    c.end_events();
    feed(c);
    CHECK(tl.flows_of(ref) == std::vector<uint64_t>{0x101, 0x102});
    CHECK(tl.flows_of(ref) == m.zone_flows(ref));
    // clear() drops all flow points: the cache starts over.
    m.clear();
    CHECK(tl.flows_of(ref).empty());
}

TEST_CASE("timeline flow cache keeps the selection's entry while the mouse moves over other zones") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    TraceModel m;
    const SourceId src = m.add_manual_source("lru");
    Builder b;
    b.hello(9, 1.0, "flow-domain");
    b.clock(0, 0, 1700000000000000000ull);
    b.str(1, "work");
    b.loc(1, 1);
    b.track(1, P::TrackKind::Thread, "main", 1);
    b.track(2, P::TrackKind::Thread, "other", 2);
    // A long zone S with flows of its own, and short zones on another thread, each with a flow.
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 1000, 900000, {{1, 0x500}, {3, 0x501}});
    b.end_events();
    b.begin_events(2);
    for (uint64_t i = 0; i < 8; ++i) b.zone(1, 0, 1, 0, 2000 + i * 1000, 2500 + i * 1000, {{1, 0x600 + i}});
    b.end_events();
    m.feed(src, 0, b.out.data(), b.out.size());
    m.end_manual_source(src);
    m.ingest_all();
    const ZoneRef s{m.find_track(0, 1)->index, 0, 1000};
    const uint32_t other = m.find_track(0, 2)->index;
    Timeline tl(m);
    CHECK(tl.flows_of(s) == m.zone_flows(s));
    const uint64_t scans0 = tl.flow_cache_full_scans();
    // A frame: the hovered zone (a new one each time), then the Selection panel's query of the selection.
    for (uint64_t i = 0; i < 8; ++i) {
        const ZoneRef hz{other, 0, int64_t(2000 + i * 1000)};
        CHECK(tl.flows_of(hz) == std::vector<uint64_t>{0x600 + i});
        CHECK(tl.flows_of(s) == m.zone_flows(s));
    }
    CHECK(tl.flow_cache_full_scans() == scans0 + 8);  // one per hovered zone; the selection's never again
}

TEST_CASE("selection history skips an item whose fiber slot was retired or reused for another fiber") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    TraceModel m;
    const SourceId src = m.add_manual_source("history");
    auto feed = [&](const Builder& x) {
        m.feed(src, 0, x.out.data(), x.out.size());
        m.ingest();
        m.flush_pending();
    };
    Builder b;
    b.hello(12, 1.0, "history-domain");
    b.clock(0, 0, 1700000000000000000ull);
    b.str(1, "work");
    b.loc(1, 1);
    b.track(1, P::TrackKind::Thread, "main", 1);
    b.track(0x300, P::TrackKind::Fiber, "fetch", 0, 1, 500);
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 100, 200);
    b.zone(1, 0, 1, 0, 5000, 6000);
    b.end_events();
    b.begin_events(0x300);
    b.instant(1, 1, 0, 1000, {}, {}, P::severity_to_flags(P::Severity::Warning));
    b.end_events();
    b.track_end(0x300, 1500);
    feed(b);
    const uint32_t main = m.find_track(0, 1)->index, slot = m.find_track(0, 0x300)->index;
    Timeline tl(m);
    tl.set_view(m.stream(0).to_timeline(0), 1.0);
    REQUIRE(tl.goto_problem(true));
    REQUIRE(tl.current_problem().kind == ItemKind::Instant);
    REQUIRE(tl.current_problem().track == slot);
    tl.select(ZoneRef{main, 0, 5000}, false);
    // While the fiber is there: back to its instant and forward again.
    REQUIRE(tl.can_go_back());
    REQUIRE(tl.go_back());
    CHECK(tl.current_problem().kind == ItemKind::Instant);
    REQUIRE(tl.go_forward());
    CHECK(tl.selected() == ZoneRef{main, 0, 5000});
    // Evicted: the fiber retires (its slot waits for reuse), then another fiber takes the slot.
    m.evict_to(0);
    REQUIRE(m.track(slot).retired());
    CHECK_FALSE(tl.can_go_back());
    Builder c;
    c.track(0x400, P::TrackKind::Fiber, "other", 0, 1, 7000);
    c.begin_events(0x400);
    c.instant(1, 1, 0, 7500);
    c.end_events();
    feed(c);
    REQUIRE(m.find_track(0, 0x400));
    REQUIRE(m.find_track(0, 0x400)->index == slot);
    CHECK_FALSE(tl.can_go_back());
    CHECK_FALSE(tl.go_back());
}

TEST_CASE("one_line: single-line text stops at the first control character") {
    CHECK(one_line("plain name") == "plain name");
    CHECK(one_line("ab\ncd") == "ab");
    CHECK(one_line("tab\there") == "tab");
    CHECK(one_line("esc\x1b[31m") == "esc");
    CHECK(one_line("del\x7f!") == "del");
    CHECK(one_line("\nfirst") == "");
    CHECK(one_line("caf\xc3\xa9 \xe2\x86\x92 ok") == "caf\xc3\xa9 \xe2\x86\x92 ok");  // UTF-8 passes unchanged
    CHECK(one_line("") == "");
}

// ---------------------------------------------------------------------------------------------------------------
// Round 3 regressions
// ---------------------------------------------------------------------------------------------------------------
TEST_CASE("overflow-safe time helpers") {
    CHECK(sat_llround(1e30) == INT64_MAX);
    CHECK(sat_llround(-1e30) == INT64_MIN);
    CHECK(sat_llround(std::nan("")) == 0);
    CHECK(sat_llround(-2.5) == -3);
    CHECK(mid_point(INT64_MIN, INT64_MAX) == -1);
    CHECK(mid_point(INT64_MAX, INT64_MAX) == INT64_MAX);
    CHECK(mid_point(-7, 4) == -2);
    CHECK(sat_mul(4611686018427387904ll, 2) == INT64_MAX);
    CHECK(sat_mul(-4611686018427387904ll, 3) == INT64_MIN);
    CHECK(sat_mul(-12345, 1000) == -12345000);
    // UTF-8 prefixes never split a character.
    const std::string s = "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80z";  // a, e-acute, euro, emoji, z
    CHECK(utf8_prefix_bytes(s, 0) == 0);
    CHECK(utf8_prefix_bytes(s, 1) == 1);
    CHECK(utf8_prefix_bytes(s, 2) == 3);
    CHECK(utf8_prefix_bytes(s, 3) == 6);
    CHECK(utf8_prefix_bytes(s, 4) == 10);
    CHECK(utf8_prefix_bytes(s, 99) == s.size());
    CHECK(name_hash(std::string(70000, 'x')) != name_hash(std::string(70001, 'x')));
}

TEST_CASE("message rows resolve to their own message after late messages shift positions") {
    namespace P = svkt::proto;
    using svkt::test::Builder;
    TraceModel m;
    const SourceId src = m.add_manual_source("live");
    Builder b;
    b.hello(3, 1.0, "msg-domain");
    b.clock(0, 0, 1700000000000000000ull);
    b.clock(4000000000ull, 4000000000ull, 1700000004000000000ull);
    b.track(1, P::TrackKind::Thread, "camera", 1);
    b.track(2, P::TrackKind::Thread, "worker", 2);
    b.begin_events(1);
    for (int i = 0; i < 2000; ++i) b.message(uint64_t(i) * 1000 + 500, "camera " + std::to_string(i));
    b.end_events();
    m.feed(src, 0, b.out.data(), b.out.size());
    m.ingest_all();
    MessageIndex mi;
    for (int i = 0; i < 100000 && (mi.rows().empty() || mi.building()); ++i) mi.update(m, 1000.0, 0);
    REQUIRE(mi.rows().size() == 2000);
    // The second thread's batch arrives later (normal per-thread batching), interleaved in time: positions shift.
    Builder c;
    c.begin_events(2);
    for (int i = 0; i < 2000; ++i) c.message(uint64_t(i) * 1000 + 100, "worker " + std::to_string(i));
    c.end_events();
    m.feed(src, 0, c.out.data(), c.out.size());
    m.ingest_all();
    const Stream& st = m.stream(0);
    REQUIRE(st.messages().size() == 4000);
    size_t moved = 0;
    for (size_t i = 0; i < mi.rows().size(); ++i) {
        const MessageRow& r = mi.rows()[i];
        if (r.index < st.messages().size() && st.messages()[r.index].t != r.t_local) ++moved;
        const LogMessage* lm = MessageIndex::resolve(m, r);
        REQUIRE(lm != nullptr);
        CHECK(lm->t == r.t_local);
        CHECK(lm->track == r.track);
        CHECK(m.message_text(0, *lm) == "camera " + std::to_string(i));
    }
    CHECK(moved > 1000);  // the stale positions really point at other messages
    // The next rebuild picks the new messages up.
    for (int i = 0; i < 100000 && (mi.building() || mi.rows().size() != 4000); ++i) mi.update(m, 1000.0, 0);
    CHECK(mi.rows().size() == 4000);
}

TEST_CASE("process metrics: every sys.* counter the library records has a tooltip help text") {
    // The Windows and Linux sets of src/client/metrics.cpp.
    for (const char* name :
         {"sys.mem.working_set MiB", "sys.mem.private MiB", "sys.mem.rss MiB", "sys.mem.anon MiB", "sys.cpu %",
          "sys.cpu.kernel %", "sys.machine.cpu %", "sys.machine.mem.used MiB", "sys.page_faults /s",
          "sys.page_faults.major /s", "sys.ctx_switches.voluntary /s", "sys.ctx_switches.involuntary /s", "sys.threads",
          "sys.handles", "sys.io.read MiB/s", "sys.io.write MiB/s"}) {
        INFO(name);
        CHECK(Timeline::is_system_counter(name));
        CHECK(Timeline::system_counter_help(name) != nullptr);
    }
    CHECK(Timeline::system_counter_help("sys.unknown") == nullptr);
    CHECK(Timeline::system_counter_help("queue depth") == nullptr);
}

TEST_CASE("SystemInfo: whole-machine plots scale to the machine's capacity; the summary names the machine") {
    StreamInfo none;
    CHECK(Timeline::system_counter_ceiling("sys.machine.mem.used MiB", none) == 0);
    CHECK(Timeline::system_summary(none).empty());
    StreamInfo info;
    info.system = {{"os", "TestOS 2"},           {"arch", "x86_64"},    {"cpu", "Test CPU"}, {"logical_cpus", "12"},
                   {"ram_bytes", "34359738368"}, {"page_size", "4096"}, {"gpu", "none"}};
    CHECK(Timeline::system_counter_ceiling("sys.machine.mem.used MiB", info) == 32768.0);
    CHECK(Timeline::system_counter_ceiling("sys.machine.cpu %", info) == 1200.0);
    // Process metrics keep their own scale (a busy thread must not look flat against all cores).
    CHECK(Timeline::system_counter_ceiling("sys.cpu %", info) == 0);
    CHECK(Timeline::system_counter_ceiling("sys.mem.working_set MiB", info) == 0);
    CHECK(Timeline::system_summary(info) == "TestOS 2, x86_64\nTest CPU, 12 logical CPUs\n32.0 GiB RAM\ngpu: none");
    // A value that is not a number counts as absent (PROTOCOL 4).
    info.system = {{"ram_bytes", "lots"}, {"logical_cpus", "-1"}};
    CHECK(Timeline::system_counter_ceiling("sys.machine.mem.used MiB", info) == 0);
    CHECK(Timeline::system_counter_ceiling("sys.machine.cpu %", info) == 0);
}

TEST_CASE("statistics data version follows process time offsets") {
    Loaded L;
    SynthOptions so;
    so.zones = 5000;
    so.streams = 2;
    load_synth(L, so);
    const uint64_t v0 = stats_data_version(L.m);
    CHECK(stats_data_version(L.m) == v0);
    L.m.set_user_offset(0, 3600000000000ll);
    CHECK(stats_data_version(L.m) != v0);
    L.m.set_user_offset(0, 0);
    CHECK(stats_data_version(L.m) == v0);
    StatsJob job;
    StatsJob::Params params;
    params.t0 = L.m.timeline_first();
    params.t1 = L.m.timeline_last();
    job.start(L.m, params);
    CHECK(job.data_version() == v0);
}

TEST_CASE("settings file: format, parse, malformed lines, unknown keys") {
    TimelineSettings s;
    s.flow_labels = true;
    s.hide_idle_tracks = false;
    s.time_axis = TimeAxis::Utc;
    s.lod_px = 3.5f;
    s.max_depth_shown = 7;
    // Names with the list's separator, the escape character, spaces, control characters and UTF-8.
    s.pinned = {"counter:sys.cpu",       "thread:a,b",       "fibers:100%",
                "counter: queue depth ", "thread:tab\there", "counter:\xe6\xb8\xac\xe8\xa9\xa6"};
    s.hidden_counters = {"sys.mem.rss"};
    s.problems_errors_only = true;
    s.pinned_band_share = 0.3f;
    s.idle_linger_s = 2.5f;
    s.sticky_process_headers = false;
    s.remote_hosts = {"ssh://op@line3", "ssh://cell-7"};
    s.ingest_budget_ms = 12.5f;
    s.memory_budget_mib = 2048.5f;
    TimelineSettings r;
    CHECK(parse_prefs(format_prefs(s), r) == 21);  // every field
    CHECK(r == s);
    CHECK(format_prefs(s).find("remote_hosts=ssh://op@line3,ssh://cell-7\n") != std::string::npos);
    CHECK(format_prefs(s).find("pinned=counter:sys.cpu,thread:a%2Cb,fibers:100%25,counter:%20queue%20depth%20,"
                               "thread:tab%09here,") != std::string::npos);
    CHECK(format_prefs(s).find("pinned_counters") == std::string::npos);  // (read only)
    // Lists: empty value = empty list; empty names and duplicates dropped; a bad escape keeps the list as it was.
    TimelineSettings l;
    CHECK(parse_prefs("pinned=x,,y,x,%41\nhidden_counters=", l) == 2);
    CHECK(l.pinned == std::vector<std::string>{"x", "y", "A"});
    CHECK(l.hidden_counters.empty());
    CHECK(parse_prefs("pinned=a%4\nhidden_counters=b%zz", l) == 0);
    CHECK(l.pinned == std::vector<std::string>{"x", "y", "A"});
    // The older key of counter plots pinned in all processes: taken over into "pinned", after what it holds.
    TimelineSettings o;
    o.pinned = {"thread:main", "counter:queue"};
    CHECK(parse_prefs("pinned_counters=load,queue,%41", o) == 1);
    CHECK(o.pinned == std::vector<std::string>{"thread:main", "counter:queue", "counter:load", "counter:A"});
    // Pin texts: kind and name (a name may hold ':'); anything else is not a pin.
    Timeline::PinKind kind = Timeline::PinKind::Counter;
    std::string name;
    CHECK(Timeline::parse_pin_text("fibers:ns::run(#)", kind, name));
    CHECK((kind == Timeline::PinKind::Fibers && name == "ns::run(#)"));
    CHECK(Timeline::pin_text(Timeline::PinKind::Thread, "main") == "thread:main");
    for (const char* bad : {"thread:", "main", "zone:x", ""}) CHECK(!Timeline::parse_pin_text(bad, kind, name));

    // CRLF, blanks, comments, spaces around '=': read. Malformed values keep the default; numbers are clamped.
    TimelineSettings d;
    std::string unknown;
    const size_t n = parse_prefs(
        "# comment\r\n\r\n  flow_names = 1 \r\n"
        "animate_highlights=maybe\n"
        "time_axis=mars\n"
        "max_depth_shown=-3\n"
        "max_flows_in_view=99999999999999999999999\n"
        "merge_zones_below_px=nan\n"
        "expand_fiber_groups_up_to=2\n"
        "no equals sign\n"
        "future_key=42\n",
        d, &unknown);
    CHECK(n == 3);
    CHECK(d.flow_labels);
    CHECK(d.animate_highlights == TimelineSettings{}.animate_highlights);
    CHECK(d.time_axis == TimeAxis::Relative);
    CHECK(d.max_depth_shown == 0);
    CHECK(d.max_flows_in_view == 1000000);
    CHECK(d.lod_px == TimelineSettings{}.lod_px);
    CHECK(d.fiber_group_auto_open == 2);
    CHECK(unknown == "future_key=42\n");
    TimelineSettings big;
    CHECK(parse_prefs("merge_zones_below_px=100", big) == 1);
    CHECK(big.lod_px == 6.0f);
    // The budgets: clamped as the command line's; a non-finite value keeps the default.
    TimelineSettings b;
    CHECK(parse_prefs("ingest_budget_ms=0\nmemory_budget_mib=-5", b) == 2);
    CHECK(b.ingest_budget_ms == 0.5f);
    CHECK(b.memory_budget_mib == 0.0f);
    CHECK(parse_prefs("ingest_budget_ms=1e9\nmemory_budget_mib=1e30", b) == 2);
    CHECK(b.ingest_budget_ms == 100.0f);
    CHECK(b.memory_budget_mib == float(SIZE_MAX >> 20));
    CHECK(parse_prefs("ingest_budget_ms=inf\nmemory_budget_mib=nan", b) == 0);
    CHECK(b.memory_budget_mib == float(SIZE_MAX >> 20));
}

TEST_CASE("settings file: saves what the user changes, not the command line's values; keeps unknown keys") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("svkt_viewer_prefs_" + std::to_string(current_pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    const fs::path path = dir / "sub" / "viewer.ini";  // the directory is created on the first write
    auto read_all = [&] {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    {
        // No file: the defaults; nothing written until something changes.
        PrefsFile p(path);
        TimelineSettings s;
        CHECK(p.load(s));
        CHECK(s == TimelineSettings{});
        p.start(s);
        p.update(s, 5000000000ull);
        p.flush();
        CHECK_FALSE(fs::exists(path));
        // A change is written (at most once a second; flush writes the rest).
        s.flow_labels = true;
        p.update(s, 6000000000ull);
        CHECK(fs::exists(path));
        CHECK(p.take_error().empty());
        s.lod_px = 4.0f;
        p.update(s, 6100000000ull);
        TimelineSettings f;
        parse_prefs(read_all(), f);
        CHECK(f.flow_labels);
        CHECK(f.lod_px == TimelineSettings{}.lod_px);  // not yet
        p.flush();
        parse_prefs(read_all(), f);
        CHECK(f.lod_px == 4.0f);
    }
    {
        std::ofstream(path, std::ios::binary | std::ios::app) << "future_key=42\n";
        // Next run: loaded; a command-line override (max depth 3) is not saved, a change in the UI is.
        PrefsFile p(path);
        TimelineSettings s;
        CHECK(p.load(s));
        CHECK(s.flow_labels);
        CHECK(s.lod_px == 4.0f);
        s.max_depth_shown = 3;  // --max-depth 3
        p.start(s);
        s.animate_highlights = false;
        p.update(s, 1000000000ull);
        p.flush();
        TimelineSettings f;
        std::string unknown;
        parse_prefs(read_all(), f, &unknown);
        CHECK(f.flow_labels);
        CHECK_FALSE(f.animate_highlights);
        CHECK(f.max_depth_shown == 0);
        CHECK(unknown == "future_key=42\n");
        // Changed in the UI after all: saved.
        s.max_depth_shown = 5;
        p.update(s, 3000000000ull);
        parse_prefs(read_all(), f);
        CHECK(f.max_depth_shown == 5);
    }
    for (const auto& e : fs::directory_iterator(path.parent_path())) CHECK(e.path().extension() != ".tmp");
    fs::remove_all(dir, ec);
}

namespace {

struct PrefsDir {
    std::filesystem::path dir, path;
    explicit PrefsDir(const char* name) {
        dir = std::filesystem::temp_directory_path() /
              ("svkt_viewer_prefs_" + std::string(name) + "_" + std::to_string(current_pid()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir);
        path = dir / "viewer.ini";
    }
    ~PrefsDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    PrefsDir(const PrefsDir&) = delete;
    PrefsDir& operator=(const PrefsDir&) = delete;
    std::string text() const {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    void put(const std::string& s) const { std::ofstream(path, std::ios::binary | std::ios::trunc) << s; }
    bool no_tmp() const {
        for (const auto& e : std::filesystem::directory_iterator(dir))
            if (e.path().extension() == ".tmp") return false;
        return true;
    }
};

}  // namespace

TEST_CASE("settings file: command-line values set before load() are not saved (no file, a file without the key)") {
    // The App sets the budgets of --memory-budget-mb / --ingest-budget-ms before main reads the file.
    for (const bool file : {false, true}) {
        CAPTURE(file);
        PrefsDir d("cli");
        if (file) d.put("flow_names=1\n");  // (an older file: no budget keys)
        PrefsFile p(d.path);
        TimelineSettings s;
        s.memory_budget_mib = 256;
        s.ingest_budget_ms = 20;
        CHECK(p.load(s));
        CHECK(s.memory_budget_mib == 256);  // (the run keeps them)
        CHECK(s.flow_labels == file);
        p.start(s);
        s.hide_idle_tracks = !s.hide_idle_tracks;  // any change
        p.update(s, 5000000000ull);
        p.flush();
        TimelineSettings f;
        parse_prefs(d.text(), f);
        CHECK(f.memory_budget_mib == TimelineSettings{}.memory_budget_mib);
        CHECK(f.ingest_budget_ms == TimelineSettings{}.ingest_budget_ms);
        CHECK(f.hide_idle_tracks == s.hide_idle_tracks);
        CHECK(f.flow_labels == file);
        // Changed in the UI: saved.
        s.memory_budget_mib = 512;
        p.update(s, 7000000000ull);
        p.flush();
        parse_prefs(d.text(), f);
        CHECK(f.memory_budget_mib == 512);
        CHECK(f.ingest_budget_ms == TimelineSettings{}.ingest_budget_ms);
    }
}

TEST_CASE("settings file: one that cannot be read whole is never rewritten") {
    PrefsDir d("unreadable");
    // Longer than kMaxBytes: a key before the cut, then a key and an unknown key after it.
    std::string big = "max_depth_shown=7\n";
    while (big.size() <= PrefsFile::kMaxBytes) big += "# padding padding padding padding padding padding padding\n";
    big += "flow_names=1\nfuture_key=42\n";
    d.put(big);
    {
        PrefsFile p(d.path);
        TimelineSettings s;
        CHECK_FALSE(p.load(s));
        CHECK(s == TimelineSettings{});  // the defaults
        p.start(s);
        s.animate_highlights = !s.animate_highlights;
        p.update(s, 5000000000ull);
        CHECK(p.take_error().find("not saved") != std::string::npos);  // said once
        s.lod_px = 4.0f;
        p.update(s, 7000000000ull);
        p.flush();
        CHECK(p.take_error().empty());
        CHECK(d.text() == big);
        CHECK(d.no_tmp());
    }
    // A directory in its place: not read, and no temporary file is written next to it.
    std::filesystem::remove(d.path);
    std::filesystem::create_directories(d.path);
    {
        PrefsFile p(d.path);
        TimelineSettings s;
        CHECK_FALSE(p.load(s));
        p.start(s);
        s.flow_labels = true;
        p.update(s, 5000000000ull);
        p.flush();
        CHECK(std::filesystem::is_directory(d.path));
        CHECK(d.no_tmp());
    }
}

TEST_CASE("settings file: two viewers keep each other's changes") {
    PrefsDir d("two");
    d.put("time_axis=seconds\n");
    PrefsFile a(d.path), b(d.path);
    TimelineSettings sa, sb;
    CHECK(a.load(sa));
    CHECK(b.load(sb));
    a.start(sa);
    b.start(sb);
    // A changes the time axis and adds a remote host.
    sa.time_axis = TimeAxis::LocalTime;
    sa.remote_hosts = {"ssh://cell-7"};
    a.update(sa, 5000000000ull);
    a.flush();
    // A newer version adds a key meanwhile.
    std::ofstream(d.path, std::ios::binary | std::ios::app) << "future_key=42\n";
    // B, started before, changes something else.
    sb.hide_idle_tracks = !sb.hide_idle_tracks;
    b.update(sb, 5000000000ull);
    b.flush();
    TimelineSettings f;
    std::string unknown;
    parse_prefs(d.text(), f, &unknown);
    CHECK(f.time_axis == TimeAxis::LocalTime);
    CHECK(f.remote_hosts == std::vector<std::string>{"ssh://cell-7"});
    CHECK(f.hide_idle_tracks == sb.hide_idle_tracks);
    CHECK(unknown == "future_key=42\n");
    // A changes its own key again: B's change stays.
    sa.time_axis = TimeAxis::Utc;
    a.update(sa, 7000000000ull);
    a.flush();
    parse_prefs(d.text(), f);
    CHECK(f.time_axis == TimeAxis::Utc);
    CHECK(f.hide_idle_tracks == sb.hide_idle_tracks);
    CHECK(d.no_tmp());
}

// ---------------------------------------------------------------------------------------------------------------
// Warnings and errors (severity)
// ---------------------------------------------------------------------------------------------------------------
namespace {

// Two threads with 4 warnings and 4 errors of every kind, some sharing a time:
//   main:   zone A [1000, 5000] warning (depth 0), zone B [1000, 2000] error (depth 1, same begin), zone C info,
//           instant at 3000 warning, message at 3000 error
//   worker: zone D [1000, 1500] warning (same time as A), zone E [8000, 9000] error, counter sample at 8500 warning,
//           frame mark at 9500 error
struct ProblemTrace {
    TraceModel m;
    uint32_t main = 0, worker = 0;
    ProblemTrace() {
        namespace P = svkt::proto;
        using svkt::test::Builder;
        const uint16_t warn = P::severity_to_flags(P::Severity::Warning);
        const uint16_t err = P::severity_to_flags(P::Severity::Error);
        const SourceId src = m.add_manual_source("problems");
        Builder b;
        b.hello(11, 1.0, "severity-domain");
        b.clock(0, 0, 1700000000000000000ull);
        b.clock(1000000, 1000000, 1700000000001000000ull);
        b.str(1, "work");
        b.str(2, "miss");
        b.str(3, "queue");
        b.str(4, "frames");
        b.loc(1, 1);
        b.track(1, P::TrackKind::Thread, "main", 1);
        b.track(2, P::TrackKind::Thread, "worker", 2);
        b.begin_events(1);
        b.zone(1, 1, 1, 0, 1000, 2000, {}, {}, err);
        b.zone(1, 0, 1, 0, 1000, 5000, {}, {}, warn);
        b.instant(1, 1, 2, 3000, {}, {}, warn);
        b.message(3000, "disk full", 0, 1, err);
        b.message(6500, "all good", 0, 1);
        b.zone(1, 0, 1, 0, 6000, 7000);
        b.end_events();
        b.begin_events(2);
        b.zone(1, 0, 1, 0, 1000, 1500, {}, {}, warn);
        b.zone(1, 0, 1, 0, 8000, 9000, {}, {}, err);
        b.counter(3, 8500, 42.0, 0, warn);
        b.frame(4, 9500, err);
        b.end_events();
        m.feed(src, 0, b.out.data(), b.out.size());
        m.end_manual_source(src);
        m.ingest_all();
        main = m.find_track(0, 1)->index;
        worker = m.find_track(0, 2)->index;
    }
};

std::vector<SeverityItem> walk(const TraceModel& m, bool forward, svkt::proto::Severity min, uint32_t track = kNone) {
    std::vector<SeverityItem> out;
    SeverityItem cur = severity_time_cursor(forward ? kTimeMin + 1 : kTimeMax - 1);
    for (int guard = 0; guard < 1000; ++guard) {
        cur = step_severity(m, cur, forward, min, track);
        if (!cur.valid()) break;
        out.push_back(cur);
    }
    return out;
}

}  // namespace

TEST_CASE("severity: next / previous problem visits every item once, in order, also at shared times") {
    namespace P = svkt::proto;
    ProblemTrace pt;
    const TraceModel& m = pt.m;
    REQUIRE(m.total_warnings() == 4);
    REQUIRE(m.total_errors() == 4);
    const auto fwd = walk(m, true, P::Severity::Warning);
    REQUIRE(fwd.size() == 8);
    for (size_t i = 1; i < fwd.size(); ++i) {
        CHECK(fwd[i - 1].t_timeline <= fwd[i].t_timeline);
        if (fwd[i - 1].t_timeline == fwd[i].t_timeline) CHECK(fwd[i - 1].track <= fwd[i].track);
    }
    // The three items at 1000 (A and B on main, D on worker), then the instant and the message at 3000.
    CHECK(fwd[0].t_local == 1000);
    CHECK(fwd[1].t_local == 1000);
    CHECK(fwd[2].t_local == 1000);
    CHECK(fwd[2].track == pt.worker);
    CHECK(fwd[3].kind == ItemKind::Instant);
    CHECK(fwd[4].kind == ItemKind::Message);
    CHECK(fwd[5].kind == ItemKind::Zone);
    CHECK(fwd[6].kind == ItemKind::Counter);
    CHECK(fwd[7].kind == ItemKind::Frame);
    // Backward: the same items in reverse.
    auto bwd = walk(m, false, P::Severity::Warning);
    std::reverse(bwd.begin(), bwd.end());
    REQUIRE(bwd.size() == fwd.size());
    for (size_t i = 0; i < fwd.size(); ++i) {
        CAPTURE(i);
        CHECK(bwd[i].kind == fwd[i].kind);
        CHECK(bwd[i].track == fwd[i].track);
        CHECK(bwd[i].t_timeline == fwd[i].t_timeline);
        CHECK(bwd[i].zone == fwd[i].zone);
    }
    // Errors only; one track only.
    const auto errors = walk(m, true, P::Severity::Error);
    CHECK(errors.size() == 4);
    for (const SeverityItem& it : errors) CHECK(it.severity == P::Severity::Error);
    const auto on_worker = walk(m, true, P::Severity::Warning, pt.worker);
    CHECK(on_worker.size() == 4);
    for (const SeverityItem& it : on_worker) CHECK(it.track == pt.worker);
    // From a zone that is no problem (C at 6000): the next one is E, the previous one the message.
    const SeverityItem c = severity_item_of(m, ZoneRef{pt.main, 0, 6000});
    REQUIRE(c.valid());
    CHECK(c.severity == P::Severity::Info);
    CHECK(step_severity(m, c, true, P::Severity::Warning).t_local == 8000);
    CHECK(step_severity(m, c, false, P::Severity::Warning).kind == ItemKind::Message);
    // A time cursor counts the items at that very time.
    const int64_t t3000 = m.stream(0).to_timeline(3000);
    CHECK(step_severity(m, severity_time_cursor(t3000), true, P::Severity::Warning).kind == ItemKind::Instant);
    CHECK(step_severity(m, severity_time_cursor(t3000), false, P::Severity::Warning).kind == ItemKind::Message);
}

TEST_CASE("severity: Timeline::goto_problem selects zones, keeps other items current, counts problems") {
    namespace P = svkt::proto;
    ProblemTrace pt;
    TraceModel& m = pt.m;
    Timeline tl(m);
    tl.set_view(m.stream(0).to_timeline(0), 10.0);  // (the view's start: where the first search begins)
    CHECK(tl.problem_counts().warnings == 4);
    CHECK(tl.problem_counts().errors == 4);
    CHECK(tl.problem_counts(0).total() == 8);
    CHECK(tl.problem_counts(5).total() == 0);
    // Zones are selected.
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.selected().valid());
    CHECK(tl.selected().track == pt.main);
    CHECK(tl.current_problem().kind == ItemKind::Zone);
    REQUIRE(tl.goto_problem(true));
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.selected() == ZoneRef{pt.worker, 0, 1000});
    // Another kind: no zone selected, the item is current.
    REQUIRE(tl.goto_problem(true));
    CHECK_FALSE(tl.selected().valid());
    CHECK(tl.current_problem().kind == ItemKind::Instant);
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.current_problem().kind == ItemKind::Message);
    // Errors only: from the message to E, then the frame, then nothing more (the current item stays).
    tl.settings.problems_errors_only = true;
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.selected() == ZoneRef{pt.worker, 0, 8000});
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.current_problem().kind == ItemKind::Frame);
    CHECK_FALSE(tl.goto_problem(true));
    CHECK(tl.current_problem().kind == ItemKind::Frame);
    // This track only (the frame's: worker): back to E, then D, skipping main's message and zones.
    tl.settings.problems_errors_only = false;
    tl.settings.problems_this_track = true;
    REQUIRE(tl.goto_problem(false));
    CHECK(tl.current_problem().kind == ItemKind::Counter);
    REQUIRE(tl.goto_problem(false));
    CHECK(tl.selected() == ZoneRef{pt.worker, 0, 8000});
    REQUIRE(tl.goto_problem(false));
    CHECK(tl.selected() == ZoneRef{pt.worker, 0, 1000});
    CHECK_FALSE(tl.goto_problem(false));
    // A zone selected some other way is the starting point; clearing the selection forgets the problem item.
    tl.settings.problems_this_track = false;
    tl.select(ZoneRef{pt.main, 0, 6000}, false);
    CHECK_FALSE(tl.current_problem().valid());
    REQUIRE(tl.goto_problem(true));
    CHECK(tl.selected() == ZoneRef{pt.worker, 0, 8000});
    tl.clear_selection();
    CHECK_FALSE(tl.current_problem().valid());
}

TEST_CASE("severity: find job and message index filter by severity") {
    namespace P = svkt::proto;
    ProblemTrace pt;
    FindJob fj;
    auto run = [&](const std::string& q, P::Severity min) {
        fj.start(pt.m, q, false, false, FindJob::Keep::Earliest, false, {}, min);
        while (fj.running() && !fj.advance(pt.m, 0.0)) {
        }
    };
    run("", P::Severity::Info);  // nothing asked
    CHECK_FALSE(fj.active());
    CHECK(fj.total_matches() == 0);
    run("", P::Severity::Warning);  // the severity filter alone: every such zone
    CHECK(fj.active());
    CHECK(fj.total_matches() == 4);
    for (const FindHit& h : fj.hits()) CHECK(is_problem(h.severity));
    run("", P::Severity::Error);
    CHECK(fj.total_matches() == 2);
    run("work", P::Severity::Info);  // all five zones are named "work"
    CHECK(fj.total_matches() == 5);
    run("work", P::Severity::Error);
    CHECK(fj.total_matches() == 2);
    run("nothing", P::Severity::Warning);
    CHECK(fj.total_matches() == 0);

    MessageIndex mi;
    auto rows = [&](P::Severity min) {
        mi.set_filter("", 0, min);
        for (int i = 0; i < 1000; ++i) {
            mi.update(pt.m, 1.0, 0);
            if (!mi.building()) break;
        }
        return mi.rows().size();
    };
    CHECK(rows(P::Severity::Info) == 2);
    CHECK(rows(P::Severity::Warning) == 1);
    CHECK(rows(P::Severity::Error) == 1);
    CHECK(rows(P::Severity::Info) == 2);
}

TEST_CASE("severity: synthetic data has deterministic warnings and errors of every kind") {
    namespace P = svkt::proto;
    SynthOptions so;
    so.zones = 120000;
    Loaded a, b;
    load_synth(a, so);
    load_synth(b, so);
    CHECK(a.m.total_warnings() > 0);
    CHECK(a.m.total_errors() > 0);
    CHECK(a.m.total_warnings() == b.m.total_warnings());  // deterministic
    CHECK(a.m.total_errors() == b.m.total_errors());
    // Every kind the generator marks.
    std::set<int> kinds;
    for (const SeverityItem& it : a.m.severity_items(kTimeMin, kTimeMax, P::Severity::Warning, kNone, 1000000))
        kinds.insert(int(it.kind) * 4 + int(it.severity));
    for (const auto& [kind, sev] :
         {std::pair(ItemKind::Zone, P::Severity::Warning), std::pair(ItemKind::Zone, P::Severity::Error),
          std::pair(ItemKind::Instant, P::Severity::Warning), std::pair(ItemKind::Message, P::Severity::Warning),
          std::pair(ItemKind::Message, P::Severity::Error), std::pair(ItemKind::Counter, P::Severity::Warning),
          std::pair(ItemKind::Frame, P::Severity::Error)}) {
        CAPTURE(int(kind));
        CAPTURE(int(sev));
        CHECK(kinds.count(int(kind) * 4 + int(sev)) == 1);
    }
    // Fibers have warnings too.
    bool fiber_warning = false;
    for (const auto& t : a.m.tracks())
        if (t->is_fiber() && t->warning_count() > 0) fiber_warning = true;
    CHECK(fiber_warning);
    // The warnings and errors are extra flags only: the data is otherwise the generator's usual (the same zones).
    CHECK(a.zones == b.zones);
    CHECK(a.m.total_zones() == a.zones + a.slices);
}

TEST_CASE("severity: overview columns and cluster scans find every problem") {
    namespace P = svkt::proto;
    ProblemTrace pt;
    const TraceModel& m = pt.m;
    // 10 columns over local [0, 9999]: 1000 ns each (at a timeline time near 1.7e18: the widths must be exact there).
    const int64_t o = m.stream(0).to_timeline(0);
    const auto cols = severity_columns(m, o, o + 9999, 10);
    REQUIRE(cols.size() == 10);
    const P::Severity I = P::Severity::Info, W = P::Severity::Warning, E = P::Severity::Error;
    const std::vector<P::Severity> expect{I, E, I, E, I, I, I, I, E, E};
    CHECK(cols == expect);
    // A single column holds the worst of all.
    CHECK(severity_columns(m, o, o + 9999, 1) == std::vector<P::Severity>{E});
    CHECK(severity_columns(m, o, o + 999, 4) == std::vector<P::Severity>{I, I, I, I});
    // Cluster scans: the instant at 3000 is a warning; the budget bounds the scan.
    uint64_t budget = 100;
    const Track& main = m.track(pt.main);
    CHECK(series_max_severity(main.instants(), 0, 10000, budget) == W);
    CHECK(series_max_severity(main.instants(), 3001, 10000, budget) == I);
    uint64_t none = 0;
    CHECK(series_max_severity(main.instants(), 0, 10000, none) == I);
    CHECK(series_max_severity(m.stream(0).messages(), 0, 10000, budget) == E);
}
