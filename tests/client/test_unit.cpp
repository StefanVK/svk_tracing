// Unit tests that do not initialize the library: payload/record encoding, UTF-8 truncation,
// JSON escaping, clocks and the ticks->ns mapper.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "clock.hpp"
#include "core.hpp"
#include "json_check.hpp"
#include "platform.hpp"
#include "record.hpp"
#include "save.hpp"
#include "snapshot.hpp"
#include "test_common.hpp"

#include <svkt/svkt.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>

#include <cerrno>
#endif

#include <new>

using namespace svkt::detail;
namespace rec = svkt::detail::rec;
namespace proto = svkt::proto;

namespace {

bool valid_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80                   ? 1
                     : (c >= 0xC2 && c <= 0xDF) ? 2
                     : (c >= 0xE0 && c <= 0xEF) ? 3
                     : (c >= 0xF0 && c <= 0xF4) ? 4
                                                : 0;
        if (!len || i + len > s.size()) return false;
        for (size_t k = 1; k < len; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += len;
    }
    return true;
}

std::vector<rec::Item> items(const Payload& p) {
    std::vector<rec::Item> v;
    rec::PayloadReader r(p.buf, p.len);
    rec::Item it;
    while (r.next(it)) v.push_back(it);
    REQUIRE_FALSE(r.malformed());
    return v;
}

enum class Color : uint16_t { Red = 7 };

// One arg through the checked encoder of the macros (enc::arg: named zones, runtime strings), into a Payload.
template <class K, class V>
void pl_arg(Payload& p, const K& key, const V& v) {
    enc::Sink s{p.buf, p.len, p.flags};
    enc::arg(s, kZonePayloadBytes, std::string_view(key), v);
    p.len = static_cast<uint16_t>(s.len);
    p.flags = s.flags;
}

}  // namespace

TEST_CASE("payload round trip: name, flows, all arg types") {
    Payload p;
    pl_name(p, "runtime name");
    pl_flow(p, 1, 0x1122334455667788ull);
    pl_arg(p, "i", -42);
    pl_arg(p, "u", uint64_t{1} << 60);
    pl_arg(p, "f", 3.25);
    pl_arg(p, "b", true);
    pl_arg(p, "s", "hello");
    pl_arg(p, "ss", std::string("world"));
    pl_arg(p, "sv", std::string_view("view"));
    pl_arg(p, "e", Color::Red);
    pl_arg(p, "null", static_cast<const char*>(nullptr));
    CHECK(p.flags == 0);
    auto v = items(p);
    REQUIRE(v.size() == 11);
    CHECK(v[0].tag == rec::TagName);
    CHECK(v[0].str == "runtime name");
    CHECK(v[1].tag == rec::TagFlow);
    CHECK(v[1].phase == 1);
    CHECK(v[1].flow_id == 0x1122334455667788ull);
    CHECK(v[2].arg_type == uint8_t(proto::ArgType::I64));
    CHECK(static_cast<int64_t>(v[2].u) == -42);
    CHECK(v[3].arg_type == uint8_t(proto::ArgType::U64));
    CHECK(v[3].u == (uint64_t{1} << 60));
    CHECK(v[4].arg_type == uint8_t(proto::ArgType::F64));
    CHECK(v[4].f == 3.25);
    CHECK(v[5].arg_type == uint8_t(proto::ArgType::Bool));
    CHECK(v[5].u == 1);
    CHECK(v[6].sval == "hello");
    CHECK(v[7].sval == "world");
    CHECK(v[8].sval == "view");
    CHECK(v[9].arg_type == uint8_t(proto::ArgType::U64));
    CHECK(v[9].u == 7);
    CHECK(v[10].sval.empty());
    CHECK(v[10].str == "null");
}

TEST_CASE("payload truncation keeps valid UTF-8 and flags TRUNCATED") {
    std::string euro;
    for (int i = 0; i < 200; ++i) euro += "\xE2\x82\xAC";  // U+20AC, 3 bytes each
    SUBCASE("long string arg") {
        Payload p;
        pl_arg(p, "k", euro);
        CHECK((p.flags & proto::flags::Truncated) != 0);
        auto v = items(p);
        REQUIRE(v.size() == 1);
        CHECK(v[0].sval.size() % 3 == 0);
        CHECK(v[0].sval.size() > 200);
        CHECK(valid_utf8(v[0].sval));
        CHECK(p.len <= kZonePayloadBytes);
    }
    SUBCASE("long name") {
        Payload p;
        pl_name(p, euro);
        CHECK((p.flags & proto::flags::Truncated) != 0);
        auto v = items(p);
        REQUIRE(v.size() == 1);
        CHECK(valid_utf8(v[0].str));
        CHECK(v[0].str.size() == 252);  // 253 bytes available, cut to a code-point boundary
    }
    SUBCASE("too many args") {
        Payload p;
        int added = 0;
        for (int i = 0; i < 100; ++i) {
            uint16_t before = p.len;
            pl_arg(p, "key", i);
            if (p.len != before) ++added;
        }
        CHECK((p.flags & proto::flags::Truncated) != 0);
        CHECK(added == static_cast<int>(kZonePayloadBytes / (3 + 3 + 8)));
        auto v = items(p);
        CHECK(v.size() == static_cast<size_t>(added));
        for (int i = 0; i < added; ++i) CHECK(static_cast<int64_t>(v[static_cast<size_t>(i)].u) == i);
    }
    SUBCASE("long key truncated to what fits") {
        Payload p;
        std::string key(300, 'k');
        pl_arg(p, key, 1);
        CHECK((p.flags & proto::flags::Truncated) != 0);
        auto v = items(p);
        REQUIRE(v.size() == 1);
        CHECK(v[0].str.size() == kZonePayloadBytes - 3 - 8);
        CHECK(static_cast<int64_t>(v[0].u) == 1);
        Payload q;
        pl_arg(q, std::string(200, 'q'), "v");
        auto w = items(q);
        REQUIRE(w.size() == 1);
        CHECK(w[0].str.size() == 200);
        CHECK(w[0].sval == "v");
        CHECK(q.flags == 0);
    }
    SUBCASE("flows when full") {
        Payload p;
        for (int i = 0; i < 30; ++i) pl_flow(p, 2, static_cast<uint64_t>(i + 1));
        CHECK((p.flags & proto::flags::Truncated) != 0);
        CHECK(items(p).size() == kZonePayloadBytes / 10);
    }
}

TEST_CASE("utf8_truncate_len") {
    CHECK(proto::Writer::utf8_truncate_len("abc", 10) == 3);
    CHECK(proto::Writer::utf8_truncate_len("abc", 2) == 2);
    const std::string s = "a\xC3\xA9z";  // a é z
    CHECK(proto::Writer::utf8_truncate_len(s, 2) == 1);
    CHECK(proto::Writer::utf8_truncate_len(s, 3) == 3);
    const std::string four = "\xF0\x9F\x98\x80!";  // U+1F600
    CHECK(proto::Writer::utf8_truncate_len(four, 3) == 0);
    CHECK(proto::Writer::utf8_truncate_len(four, 4) == 4);
}

TEST_CASE("record decode: valid records and hostile input") {
    // Build a zone record with track + payload by hand.
    std::vector<uint8_t> buf(64, 0);
    rec::Header h{};
    h.size = 48;
    h.kind = static_cast<uint8_t>(proto::Rec::Zone);
    h.seq_hi = 0x12;
    h.flags = static_cast<uint16_t>(proto::flags::CrossContext | (2 << rec::kLevelShift) | rec::kHasTrack);
    h.depth = 3;
    h.seq_lo = 0xDEADBEEF;
    h.loc = 9;
    std::memcpy(buf.data(), &h, 16);
    uint64_t track = 0xABCDEF, t0 = 100, t1 = 250;
    std::memcpy(buf.data() + 16, &track, 8);
    std::memcpy(buf.data() + 24, &t0, 8);
    std::memcpy(buf.data() + 32, &t1, 8);
    buf[40] = rec::TagName;
    uint16_t n = 3;
    std::memcpy(buf.data() + 41, &n, 2);
    std::memcpy(buf.data() + 43, "xyz", 3);
    rec::View v;
    REQUIRE(rec::decode(buf.data(), 48, 777, v));
    CHECK(v.kind == static_cast<uint8_t>(proto::Rec::Zone));
    CHECK(v.level == 2);
    CHECK(v.flags == proto::flags::CrossContext);
    CHECK(v.depth == 3);
    CHECK(v.seq == ((uint64_t{0x12} << 32) | 0xDEADBEEF));
    CHECK(v.loc == 9);
    CHECK(v.src == 777);
    CHECK(v.track == 0xABCDEF);
    CHECK(v.t0 == 100);
    CHECK(v.t1 == 250);
    rec::PayloadReader pr(v.payload, v.payload_len);
    rec::Item it;
    REQUIRE(pr.next(it));
    CHECK(it.str == "xyz");
    CHECK_FALSE(pr.next(it));
    CHECK_FALSE(pr.malformed());

    SUBCASE("size not multiple of 8") {
        h.size = 44;
        std::memcpy(buf.data(), &h, 16);
        CHECK_FALSE(rec::decode(buf.data(), 64, 1, v));
    }
    SUBCASE("size beyond available bytes") { CHECK_FALSE(rec::decode(buf.data(), 40, 1, v)); }
    SUBCASE("unknown kind") {
        h.kind = 99;
        std::memcpy(buf.data(), &h, 16);
        CHECK_FALSE(rec::decode(buf.data(), 64, 1, v));
    }
    SUBCASE("too small for body") {
        h.size = 24;
        std::memcpy(buf.data(), &h, 16);
        CHECK_FALSE(rec::decode(buf.data(), 64, 1, v));
    }
    SUBCASE("malformed payload is detected") {
        uint16_t big = 200;
        std::memcpy(buf.data() + 41, &big, 2);
        REQUIRE(rec::decode(buf.data(), 48, 1, v));
        rec::PayloadReader bad(v.payload, v.payload_len);
        CHECK_FALSE(bad.next(it));
        CHECK(bad.malformed());
    }
    SUBCASE("random garbage never crashes") {
        uint64_t x = 12345;
        for (int round = 0; round < 20000; ++round) {
            for (auto& b : buf) {
                x = x * 6364136223846793005ull + 1442695040888963407ull;
                b = static_cast<uint8_t>(x >> 56);
            }
            if (rec::decode(buf.data(), buf.size(), 1, v)) {
                CHECK(v.size <= buf.size());
                rec::PayloadReader r2(v.payload, v.payload_len);
                while (r2.next(it)) {
                }
            }
        }
    }
}

TEST_CASE("json_escape produces valid JSON for any input") {
    std::string in =
        "quote\" backslash\\ nl\n tab\t ctrl\x01\x1f del\x7f euro\xE2\x82\xAC bad\xFF\xC3 surrogate\xED\xA0\x80 end";
    std::string out;
    json_escape(out, in);
    svkt_test::json::Value v;
    std::string err;
    REQUIRE_MESSAGE(svkt_test::json::parse(out, v, err), err);
    REQUIRE(v.type == svkt_test::json::Value::String);
    CHECK(v.str.find("quote\" backslash\\ nl\n tab\t ctrl\x01\x1f") == 0);
    CHECK(v.str.find("euro\xE2\x82\xAC") != std::string::npos);
    CHECK(v.str.find("\xEF\xBF\xBD") != std::string::npos);  // replacement char
    // all byte values
    std::string all;
    for (int i = 0; i < 256; ++i) all.push_back(static_cast<char>(i));
    out.clear();
    json_escape(out, all);
    CHECK(svkt_test::json::parse(out, v, err));
}

TEST_CASE("monotonic clock is consistent and realtime is plausible") {
    uint64_t prev = clk::monotonic_ns();
    for (int i = 0; i < 100000; ++i) {
        uint64_t m = clk::monotonic_ns();
        REQUIRE(m >= prev);
        prev = m;
    }
    const uint64_t r = clk::realtime_ns();
    CHECK(r > 1600000000ull * 1000000000ull);  // after 2020
    // monotonic advances like a real clock across a sleep
    uint64_t a = clk::monotonic_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    uint64_t b = clk::monotonic_ns();
    CHECK(b - a >= 45000000ull);
    CHECK(b - a < 2000000000ull);
    clk::Sample s = clk::take_sample();
    CHECK(s.mono_ns > 0);
    CHECK(s.real_ns > 0);
}

TEST_CASE("TSC calibration sanity") {
    if (!clk::invariant_tsc()) {
        MESSAGE("no invariant TSC on this machine; skipping");
        return;
    }
    double a = clk::calibrate_tsc(30);
    double b = clk::calibrate_tsc(30);
    CHECK(a > 0.05);
    CHECK(a < 10.0);
    CHECK(std::fabs(a - b) / a < 0.02);  // two calibrations agree within 2 %
    // ticks*npt tracks the monotonic clock
    uint64_t t0 = clk::raw_tsc(), m0 = clk::monotonic_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint64_t t1 = clk::raw_tsc(), m1 = clk::monotonic_ns();
    double est = static_cast<double>(t1 - t0) * a;
    double real = static_cast<double>(m1 - m0);
    CHECK(std::fabs(est - real) / real < 0.02);
}

TEST_CASE("clock mapper: piecewise linear interpolation and extrapolation") {
    std::vector<clk::Sample> s = {{1000, 5000, 0}, {2000, 7000, 0}, {4000, 8000, 0}};
    clk::Mapper m(s, 3.0);
    CHECK(m.to_ns(1000) == 5000);
    CHECK(m.to_ns(1500) == 6000);
    CHECK(m.to_ns(3000) == 7500);
    CHECK(m.to_ns(4000) == 8000);
    CHECK(m.to_ns(0) == 3000);     // extrapolate from the first segment (slope 2)
    CHECK(m.to_ns(6000) == 9000);  // extrapolate from the last segment (slope 0.5)
    clk::Mapper one({{100, 1000, 0}}, 2.0);
    CHECK(one.to_ns(150) == 1100);
    CHECK(one.to_ns(50) == 900);
}

TEST_CASE("clock mapper: raw TSC values beyond 2^53 keep 1 ns resolution") {
    // 9e15 ticks is about 35 days at 3 GHz: a double holds it only to a multiple of 2 ticks, and the monotonic
    // base of 2^55 + 1 ns (417 days) only to 8 ns. Both must stay integers; only the delta goes through double.
    const uint64_t tb = 9'000'000'000'000'000ull;
    const uint64_t mono = (1ull << 55) + 1;
    clk::Mapper two({{tb, mono, 0}, {tb + 3'000'000'000ull, mono + 1'000'000'000ull, 0}}, 1.0 / 3.0);
    clk::Mapper one({{tb, mono, 0}}, 1.0 / 3.0);
    for (uint64_t k = 0; k < 40; ++k) {
        CHECK(two.to_ns(tb + 3000 + 3 * k) == int64_t(mono + 1000 + k));
        CHECK(one.to_ns(tb + 3000 + 3 * k) == int64_t(mono + 1000 + k));
    }
    CHECK(two.to_ns(tb + 1) == int64_t(mono));  // 1/3 ns floors to the base
    CHECK(two.to_ns(tb - 3) == int64_t(mono - 1));
    // Monotonic across the first sample (extrapolated below it).
    int64_t prev = two.to_ns(tb - 100);
    for (uint64_t t = tb - 99; t < tb + 100; ++t) {
        const int64_t cur = two.to_ns(t);
        CHECK(cur >= prev);
        prev = cur;
    }
}

TEST_CASE("clock log retention") {
    clk::ClockLog log;
    log.set_init({1, 0, 0});
    // 400 s of samples every 100 ms.
    for (uint64_t i = 1; i <= 4000; ++i) log.add_periodic({i * 10, i * 100000000ull, 0});
    auto all = log.all();
    // init + the last 600 (100 ms spacing: i = 3401..4000) + every 10 s (i = 100, 200, .., 4000: 40 entries, the
    // 6 newest duplicate fine samples) + every 60 s (i = 600, .., 3600: all duplicates of 10 s samples).
    CHECK(all.size() == 1 + 600 + 34);
    for (size_t i = 1; i < all.size(); ++i) CHECK(all[i].ticks > all[i - 1].ticks);
    CHECK(all.front().ticks == 1);
    CHECK(all[1].ticks == 1000);    // i = 100: oldest 10 s sample
    CHECK(all[34].ticks == 34000);  // i = 3400: newest 10 s sample before the fine window
    CHECK(all.back().ticks == 40000);
    // Bounded: a very long run keeps at most init + 600 + 360 + 1024 samples.
    for (uint64_t i = 4001; i <= 4000 + 700000; ++i) log.add_periodic({i * 10, i * 100000000ull, 0});
    CHECK(log.all().size() <= 1 + clk::ClockLog::kFine + clk::ClockLog::kMedium + clk::ClockLog::kCoarse);
}

TEST_CASE("API before init is safe") {
    CHECK_FALSE(svkt::is_active());
    {
        SVKT_ZONE("before init");
        SVKT_ZONE_NAMED(z, "named");
        z.arg("x", 1).name(std::string("dyn"));
        SVKT_ZONE("chained").args("x", 1, "s", std::string("abc")).name([] { return "lazy"; }).flow_begin(5);
        SVKT_INSTANT("i");
        SVKT_ERROR("e").args("k", 2).flow_step(5);
        svkt::AsyncZone az;
        SVKT_ASYNC_BEGIN(az, "async").name(std::string("cmd")).arg("id", 3);
        CHECK_FALSE(az.active());
        az.end();
        SVKT_PLOT("p", 1);
        SVKT_MESSAGEF(svkt::Level::Critical, "m %d", 1);
        svkt::Fiber f("f");
        SVKT_FIBER_ZONE(f, "fz");
        CHECK(f.track_id() == 0);
    }
    CHECK(svkt::new_flow_id() != 0);
    CHECK(svkt::new_flow_id() != svkt::new_flow_id());
    CHECK_FALSE(svkt::save("never_written.svkt"));
    svkt::Stats st = svkt::stats();
    CHECK(st.events_written == 0);
}

namespace {
// True if [p, p + one page) is no longer mapped.
bool pages_released(void* p) {
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(p, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_FREE;
#else
    unsigned char v = 0;
    return mincore(p, 4096, &v) != 0 && errno == ENOMEM;
#endif
}
void* g_failed_pool = nullptr;
}  // namespace

TEST_CASE("a failed first init() frees the pool and tables it allocated; a retry does not leak another (LC-6)") {
    // (The library is still uninitialized afterwards: init() fails before publishing anything.)
    REQUIRE(G() == nullptr);
    g_init_test_hook.store(+[](void* pool, size_t) {
        g_failed_pool = pool;
        throw std::bad_alloc();  // like a table allocation that throws after the pool was allocated
    });
    svkt::Config c;
    c.enable_server = false;
    c.enable_discovery = false;
    c.tiers = {{16u << 20, svkt::Level::Detail}};
    for (int i = 0; i < 3; ++i) {
        g_failed_pool = nullptr;
        CHECK_FALSE(svkt::init(c));
        REQUIRE(g_failed_pool != nullptr);
        CHECK(G() == nullptr);
        CHECK_FALSE(svkt::is_active());
        CHECK(pages_released(g_failed_pool));  // before the fix the pool stayed committed for good
    }
    g_init_test_hook.store(nullptr);
}

TEST_CASE("PoolMutex: mutual exclusion between application (lock) and bulk (lock_bulk) users") {
    // lock() spins/yields before blocking, lock_bulk() never blocks on the mutex: both must still
    // exclude each other, including holds longer than the spin phase.
    svkt::detail::PoolMutex m;
    uint64_t counter = 0;  // guarded by m (plain: a data race would show up under TSan / as a wrong sum)
    std::atomic<int> inside{0};
    std::atomic<bool> overlap{false};
    constexpr int kIters = 4000;
    auto body = [&](bool bulk, int n, int hold_every) {
        for (int i = 0; i < n; ++i) {
            if (bulk) m.lock_bulk();
            else m.lock();
            if (inside.fetch_add(1) != 0) overlap = true;
            ++counter;
            if (hold_every && i % hold_every == 0) {
                // longer than the spin phase of lock(): waiters move on to yielding
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(120);
                while (std::chrono::steady_clock::now() < until) {
                }
            }
            inside.fetch_sub(1);
            m.unlock();
        }
    };
    std::vector<std::thread> ts;
    for (int i = 0; i < 3; ++i) ts.emplace_back(body, false, kIters, 0);
    for (int i = 0; i < 2; ++i) ts.emplace_back(body, true, kIters / 4, 50);
    for (auto& t : ts) t.join();
    CHECK_FALSE(overlap.load());
    CHECK(counter == 3u * kIters + 2u * (kIters / 4));
    CHECK_FALSE(m.app_waiting());
}

TEST_CASE(
    "PoolMutex: try_lock_until spins until its deadline only, never parks; the acquire hook runs on every "
    "acquisition" *
    doctest::test_suite("perf")) {
    svkt::detail::PoolMutex m;
    static std::atomic<int> hooks{0};
    hooks = 0;
    m.set_acquire_hook([](void*) noexcept { hooks.fetch_add(1); }, nullptr);
    m.lock();
    m.unlock();
    REQUIRE(m.try_lock());
    m.unlock();
    REQUIRE(m.try_lock_until(svkt::detail::clk::monotonic_ns() + 1000));
    m.unlock();
    m.lock_bulk();
    m.unlock();
    m.lock_urgent();
    m.unlock();
    CHECK(hooks.load() == 5);
    // Held by another thread: a deadline in the past makes exactly one try; a deadline 2 ms ahead
    // gives up after about 2 ms (announcing itself to bulk users meanwhile), without the hook.
    std::atomic<bool> held{false}, release{false};
    std::thread h([&] {
        m.lock();
        held = true;
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        m.unlock();
    });
    while (!held.load()) std::this_thread::yield();
    const int hooks_held = hooks.load();
    auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(m.try_lock_until(0));
    SVKT_PERF_CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1));
    std::atomic<bool> saw_waiting{false}, spinning{true}, probing{false};
    std::thread probe([&] {
        probing = true;
        while (spinning.load())
            if (m.app_waiting()) saw_waiting = true;
    });
    while (!probing.load()) std::this_thread::yield();
    t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(m.try_lock_until(svkt::detail::clk::monotonic_ns() + 2'000'000));
    const auto el = std::chrono::steady_clock::now() - t0;
    // (the probe may be descheduled during one spin on a loaded machine: a few more spins)
    for (int i = 0; i < 50 && !saw_waiting.load(); ++i)
        CHECK_FALSE(m.try_lock_until(svkt::detail::clk::monotonic_ns() + 2'000'000));
    spinning = false;
    probe.join();
    CHECK(el >= std::chrono::microseconds(1900));
    CHECK(el < std::chrono::milliseconds(200));
    CHECK(saw_waiting.load());
    CHECK_FALSE(m.app_waiting());
    CHECK(hooks.load() == hooks_held);
    // Bulk users sleep-poll while it stays held (R1: they never park), then get it.
    const uint64_t sleeps0 = m.bulk_sleeps(), parks0 = m.parks();
    std::thread bulk([&] {
        m.lock_bulk();
        m.unlock();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    release = true;
    h.join();
    bulk.join();
    CHECK(m.bulk_sleeps() > sleeps0);
    CHECK(m.parks() == parks0);
}

TEST_CASE("ServiceTimer: sub-millisecond waits, interrupt before and during a wait, reset" *
          doctest::test_suite("perf")) {
    svkt::detail::os::ServiceTimer t;
    // 20 waits of 1 ms: about 20 ms (std::condition_variable::wait_for would take ~312 ms on Windows).
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) CHECK(t.wait_us(1000));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("20 x wait_us(1000): " << ms << " ms");
    CHECK(ms >= 19.0);
    SVKT_PERF_CHECK(ms < 120.0);
    t.interrupt();  // before the wait: the next wait returns at once
    t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(t.wait_us(2'000'000));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    CHECK(t.wait_us(1000));  // consumed
    std::thread i([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        t.interrupt();
    });
    t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(t.wait_us(5'000'000));  // during the wait
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2000));
    i.join();
    t.interrupt();
    t.reset();
    CHECK(t.wait_us(1000));
    t0 = std::chrono::steady_clock::now();
    t.sleep_us(500);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::microseconds(450));
}

TEST_CASE("SnapAllocator: page-mapped buffers carry no in-band header (a 32 KiB copy needs 8 pages, not 9)") {
    using A = svkt::detail::SnapAllocator<uint8_t>;
    A a;
    uint8_t* p = a.allocate(32768);
    REQUIRE(p != nullptr);
    std::memset(p, 0xA5, 32768);  // the whole range is usable
#if !defined(_WIN32)
    // A mapping starts on a page boundary: nothing in front of the data (the old 64-byte header
    // pushed the data to offset 64, so a full chunk copy touched a ninth page).
    CHECK(reinterpret_cast<uintptr_t>(p) % 4096 == 0);
    CHECK_FALSE(A::is_fallback(p));
#endif
    a.deallocate(p, 32768);
#if !defined(_WIN32)
    // The fallback (mapping failed) is told apart by the address alone.
    uint8_t* f = A::allocate_fallback(40000);
    CHECK(A::is_fallback(f));
    std::memset(f, 0x5A, 40000);
    a.deallocate(f, 40000);
#endif
    // small buffers: plain operator new
    uint8_t* s = a.allocate(100);
    a.deallocate(s, 100);
}

#if defined(_WIN32)
TEST_CASE("lock_pages respects a hard working-set maximum and restores the limits on failure") {
    HANDLE proc = GetCurrentProcess();
    SIZE_T mn0 = 0, mx0 = 0;
    DWORD fl0 = 0;
    REQUIRE(GetProcessWorkingSetSizeEx(proc, &mn0, &mx0, &fl0));
    constexpr size_t kBytes = 64u << 20;
    void* p = svkt::detail::os::alloc_pages(kBytes);
    REQUIRE(p != nullptr);
    // The application caps its working set (hard maximum) below what locking the pool needs.
    SIZE_T cur_mn = 0, cur_mx = 0;
    DWORD cur_fl = 0;
    REQUIRE(GetProcessWorkingSetSizeEx(proc, &cur_mn, &cur_mx, &cur_fl));
    const SIZE_T cap = cur_mn + (32u << 20);
    if (SetProcessWorkingSetSizeEx(proc, cur_mn, cap,
                                   QUOTA_LIMITS_HARDWS_MAX_ENABLE | QUOTA_LIMITS_HARDWS_MIN_DISABLE)) {
        SIZE_T mn1 = 0, mx1 = 0;
        DWORD fl1 = 0;
        REQUIRE(GetProcessWorkingSetSizeEx(proc, &mn1, &mx1, &fl1));
        CHECK_FALSE(svkt::detail::os::lock_pages(p, kBytes));  // does not fit under the cap
        SIZE_T mn2 = 0, mx2 = 0;
        DWORD fl2 = 0;
        REQUIRE(GetProcessWorkingSetSizeEx(proc, &mn2, &mx2, &fl2));
        CHECK(mx2 == mx1);  // the hard maximum was not raised
        CHECK(mn2 == mn1);
        CHECK(fl2 == fl1);
    } else {
        MESSAGE("could not set a hard working-set maximum here; skipped");
    }
    // Soft limits (default): locking works, and failure would restore the previous sizes.
    REQUIRE(
        SetProcessWorkingSetSizeEx(proc, mn0, mx0, QUOTA_LIMITS_HARDWS_MAX_DISABLE | QUOTA_LIMITS_HARDWS_MIN_DISABLE));
    const bool locked = svkt::detail::os::lock_pages(p, 16u << 20);
    MESSAGE("soft limits: lock_pages " << locked);
    if (locked) VirtualUnlock(p, 16u << 20);
    svkt::detail::os::free_pages(p, kBytes);
    SetProcessWorkingSetSizeEx(proc, mn0, mx0,
                               fl0 ? fl0 : (QUOTA_LIMITS_HARDWS_MAX_DISABLE | QUOTA_LIMITS_HARDWS_MIN_DISABLE));
}
#endif
