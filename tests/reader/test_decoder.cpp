// Decoder: round trips for every message / record kind, skipping unknowns, truncation and fuzzing.
#include "builder.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/model.hpp>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <random>
#include <string>

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

// Records every callback as a compact text line.
struct Recorder : DecodeHandler {
    std::vector<std::string> log;
    int malformed = 0, unknown_msgs = 0, unknown_recs = 0;
    void add(const char* fmt, ...) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        log.emplace_back(buf);
    }
    static std::string sv(std::string_view s) { return std::string(s); }
    std::string args_str(const ArgsView& a) {
        std::string out;
        a.for_each([&](const ArgValue& v) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "[%u:%u:%lld:%llu:%g:%s]", v.key_str, v.type, (long long)v.i,
                          (unsigned long long)v.u, v.f, std::string(v.s).c_str());
            out += buf;
        });
        return out;
    }
    std::string flows_str(const FlowsView& f) {
        std::string out;
        for (size_t i = 0; i < f.count(); ++i)
            out += std::to_string(f[i].phase) + "/" + std::to_string(f[i].flow_id) + ";";
        return out;
    }
    void on_hello(const HelloMsg& m) override {
        add("hello %u %u %llu %u %llu %g %s %s %s %s", m.protocol_version, m.minor_revision,
            (unsigned long long)m.capabilities, m.pid, (unsigned long long)m.instance_id, m.ns_per_tick,
            sv(m.process_name).c_str(), sv(m.host_name).c_str(), sv(m.clock_domain_id).c_str(),
            sv(m.client_library).c_str());
    }
    void on_system_info(const SystemInfoMsg& m) override {
        std::string s = "sysinfo";
        for (const auto& [k, v] : m.entries) s += " " + sv(k) + "=" + sv(v);
        add("%s", s.c_str());
    }
    void on_clock_sync(const ClockSyncMsg& m) override {
        add("clock %llu %llu %llu", (unsigned long long)m.ticks, (unsigned long long)m.monotonic_ns,
            (unsigned long long)m.realtime_ns);
    }
    void on_string_def(uint32_t id, std::string_view t) override { add("str %u %s", id, sv(t).c_str()); }
    void on_source_loc_def(const SourceLocDefMsg& m) override {
        add("loc %u %u %u %u %u %u %u", m.id, m.name_str, m.function_str, m.file_str, m.line, m.color, m.level);
    }
    void on_track_def(const TrackDefMsg& m) override {
        add("track %llu %u %llu %llu %llu %s", (unsigned long long)m.track_id, m.track_kind,
            (unsigned long long)m.os_thread_id, (unsigned long long)m.parent_track, (unsigned long long)m.t_create,
            sv(m.name).c_str());
    }
    void on_events_begin(uint64_t t) override { add("events %llu", (unsigned long long)t); }
    void on_events_end(uint64_t t) override { add("events_end %llu", (unsigned long long)t); }
    void on_zone(uint64_t, const ZoneRec& z) override {
        add("zone %u %u %u %u %u %llu %llu f=%s a=%s", z.level, z.depth, z.flags, z.loc_id, z.name_id,
            (unsigned long long)z.t_begin, (unsigned long long)z.t_end, flows_str(z.flows).c_str(),
            args_str(z.args).c_str());
    }
    void on_instant(uint64_t, const InstantRec& e) override {
        add("instant %u %u %u %u %llu f=%s a=%s", e.level, e.flags, e.loc_id, e.name_id, (unsigned long long)e.t,
            flows_str(e.flows).c_str(), args_str(e.args).c_str());
    }
    void on_counter(uint64_t, const CounterRec& c) override {
        add("counter %u %u %llu %g", c.loc_id, c.name_id, (unsigned long long)c.t, c.value);
    }
    void on_message(uint64_t, const MessageRec& m) override {
        add("message %u %u %llu %s", m.level, m.color, (unsigned long long)m.t, sv(m.text).c_str());
    }
    void on_frame(uint64_t, const FrameRec& f) override { add("frame %u %llu", f.name_id, (unsigned long long)f.t); }
    void on_flow(uint64_t, const FlowRec& f) override {
        add("flow %u %u %llu %u %llu", f.phase, f.depth, (unsigned long long)f.flow_id, f.name_id,
            (unsigned long long)f.t);
    }
    void on_fiber_slice(uint64_t, const FiberSliceRec& f) override {
        add("fiber %llu %u %llu %llu", (unsigned long long)f.fiber_track, f.depth, (unsigned long long)f.t_begin,
            (unsigned long long)f.t_end);
    }
    void on_open_zone(uint64_t, const OpenZoneRec& o) override {
        add("open %u %u %u %u %llu", o.level, o.depth, o.loc_id, o.name_id, (unsigned long long)o.t_begin);
    }
    void on_unknown_record(uint64_t, uint8_t k) override {
        ++unknown_recs;
        add("unknown_rec %u", k);
    }
    void on_dropped(const DroppedMsg& d) override {
        add("dropped %llu %llu %llu %llu", (unsigned long long)d.source_track, (unsigned long long)d.count,
            (unsigned long long)d.t_from, (unsigned long long)d.t_to);
    }
    void on_history_begin(uint8_t r) override { add("hbegin %u", r); }
    void on_history_end() override { add("hend"); }
    void on_track_end(const TrackEndMsg& e) override {
        add("tend %llu %llu", (unsigned long long)e.track_id, (unsigned long long)e.t);
    }
    void on_pong(const PongMsg& p) override {
        add("pong %llu %llu %llu %llu %llu", (unsigned long long)p.token, (unsigned long long)p.consumer_ns,
            (unsigned long long)p.ticks, (unsigned long long)p.monotonic_ns, (unsigned long long)p.realtime_ns);
    }
    void on_response(const ResponseMsg& r) override {
        add("response %u %u %s", r.request_id, r.status, sv(r.message).c_str());
    }
    void on_goodbye() override { add("goodbye"); }
    void on_error(const ErrorMsg& e) override { add("error %u %s", e.code, sv(e.message).c_str()); }
    void on_tier_coverage(const TierCoverageMsg& t) override {
        add("tier %llu %u %u %llu %llu %llu", (unsigned long long)t.source_track, t.tier, t.min_level,
            (unsigned long long)t.t_first, (unsigned long long)t.t_last, (unsigned long long)t.discarded);
    }
    void on_time_offset(int64_t o) override { add("toff %lld", (long long)o); }
    void on_stream_alignment(const StreamAlignmentMsg& a) override {
        add("align %u %lld %llu", a.method, (long long)a.offset_ns, (unsigned long long)a.rtt_ns);
    }
    void on_ping(const PingMsg& p) override {
        add("ping %llu %llu", (unsigned long long)p.token, (unsigned long long)p.consumer_ns);
    }
    void on_save_request(const SaveRequestMsg& s) override {
        add("save %u %u %s", s.request_id, s.format, sv(s.tag).c_str());
    }
    void on_set_stream_level(uint8_t l) override { add("level %u", l); }
    void on_bye() override { add("bye"); }
    static std::string hex(const uint8_t* p, size_t n) {
        std::string s;
        char b[3];
        for (size_t i = 0; i < n; ++i) {
            std::snprintf(b, sizeof(b), "%02x", p[i]);
            s += b;
        }
        return s;
    }
    void on_auth_request(const AuthRequestMsg& m) override {
        add("authreq %s %s %x", hex(m.nonce, 32).c_str(), hex(m.methods.data(), m.methods.size()).c_str(), m.offered);
    }
    void on_auth_response(const AuthResponseMsg& m) override {
        add("authresp %u [%s] [%s] [%s] %s %s %s rest=%zu", m.method, sv(m.username).c_str(), sv(m.password).c_str(),
            sv(m.token).c_str(), m.public_key ? hex(m.public_key, 32).c_str() : "-",
            m.consumer_nonce ? hex(m.consumer_nonce, 32).c_str() : "-",
            m.signature ? hex(m.signature, 64).c_str() : "-", m.rest.size());
    }
    void on_unknown_message(uint8_t t, std::span<const uint8_t> p) override {
        ++unknown_msgs;
        add("unknown_msg %u %zu", t, p.size());
    }
    void on_malformed(uint8_t, const char*) override { ++malformed; }
};

Builder full_sample() {
    Builder b;
    b.hello(0xABCDEF, 0.5, "dom", 77, "procname");
    b.system_info({{"os", "TestOS 1"}, {"ram_bytes", "1024"}, {"", ""}});
    b.clock(100, 200, 300);
    b.str(1, "name");
    b.loc(2, 1, 3, 4, 55, 0x112233, 2);
    b.track(9, P::TrackKind::Fiber, "fib", 11, 5, 99);
    b.history_begin(1);
    b.begin_events(9);
    b.zone(2, 3, 2, 1, 1000, 2000, {{1, 42}, {3, 43}},
           {TestArg::I(1, -5), TestArg::U(1, 7), TestArg::F(1, 2.5), TestArg::B(1, true), TestArg::S(1, "txt"),
            TestArg::Id(1, 1)},
           P::flags::Truncated);
    b.instant(1, 2, 0, 1500, {{2, 44}}, {TestArg::I(1, 1)});
    b.counter(1, 1600, 3.25);
    b.message(1700, "hello world", 0xff0000, 3);
    b.frame(1, 1800);
    b.flow(2, 45, 1900, 1, 1);
    b.fiber_slice(10, 1, 2000, 3000);
    b.open_zone(1, 0, 2, 0, 5000);
    b.end_events();
    b.dropped(9, 12, 10, 20);
    b.tier(9, 1, 1, 5, 6, 7);
    b.track_end(9, 6000);
    b.history_end();
    b.pong(1, 2, 3, 4, 5);
    b.response(3, 1, "refused");
    b.error(1, "busy");
    b.time_offset(-77);
    b.stream_alignment(1, 123, 456);
    b.ping(8, 9);
    b.save_request(4, 1, "tag");
    b.set_stream_level(2);
    b.bye();
    b.goodbye();
    return b;
}

const std::vector<std::string> kExpected = {
    "hello 1 4 15 77 11259375 0.5 procname host dom svkt-test 1.0",  // version 1, minor revision 4
    "sysinfo os=TestOS 1 ram_bytes=1024 =",
    "clock 100 200 300",
    "str 1 name",
    "loc 2 1 3 4 55 1122867 2",
    "track 9 1 11 5 99 fib",
    "hbegin 1",
    "events 9",
    // NOLINTNEXTLINE(bugprone-suspicious-missing-comma): one line, split for the line length
    "zone 2 3 7 2 1 1000 2000 f=1/42;3/43; "
    "a=[1:1:-5:0:0:][1:2:0:7:0:][1:3:0:0:2.5:][1:4:0:1:0:][1:5:0:0:0:txt][1:6:0:1:0:]",
    "instant 1 5 2 0 1500 f=2/44; a=[1:1:1:0:0:]",
    "counter 0 1 1600 3.25",
    "message 3 16711680 1700 hello world",
    "frame 1 1800",
    "flow 2 1 45 1 1900",
    "fiber 10 1 2000 3000",
    "open 1 0 2 0 5000",
    "events_end 9",
    "dropped 9 12 10 20",
    "tier 9 1 1 5 6 7",
    "tend 9 6000",
    "hend",
    "pong 1 2 3 4 5",
    "response 3 1 refused",
    "error 1 busy",
    "toff -77",
    "align 1 123 456",
    "ping 8 9",
    "save 4 1 tag",
    "level 2",
    "bye",
    "goodbye",
};

}  // namespace

// decoder: every message and record kind round-trips
TEST(Decoder, EveryMessageAndRecordKindRoundTrips) {
    Builder b = full_sample();
    Recorder r;
    StreamDecoder d(false);
    EXPECT_TRUE(d.feed(b.out.data(), b.out.size(), r));
    EXPECT_TRUE(d.finish());
    EXPECT_EQ(r.malformed, 0);
    ASSERT_EQ(r.log.size(), kExpected.size());
    for (size_t i = 0; i < kExpected.size(); ++i) EXPECT_EQ(r.log[i], kExpected[i]);
}

// decoder: a SystemInfo whose entries run past the message is malformed, not delivered
TEST(Decoder, ASystemInfoWhoseEntriesRunPastTheMessageIsMalformedNotDelivered) {
    for (size_t cut = 0; cut < 12; ++cut) {
        SCOPED_TRACE(::testing::Message() << "cut = " << cut);
        std::vector<uint8_t> m;
        P::Writer w(m);
        size_t tok = w.begin_message(P::Msg::SystemInfo);
        w.u16(2);  // two entries announced
        w.str("os");
        w.str("TestOS");
        w.str("arch");
        w.str("x");
        w.end_message(tok);
        // Drop `cut` bytes from the end of the payload and patch the size (cut 0: intact).
        m.resize(m.size() - cut);
        const uint32_t size = static_cast<uint32_t>(m.size() - 4);
        std::memcpy(m.data(), &size, 4);
        Recorder r;
        StreamDecoder d(false);
        d.feed(m.data(), m.size(), r);
        if (cut == 0) {
            EXPECT_EQ(r.malformed, 0);
            ASSERT_EQ(r.log.size(), 1);
            EXPECT_EQ(r.log[0], "sysinfo os=TestOS arch=x");
        } else {
            EXPECT_EQ(r.malformed, 1);
            EXPECT_TRUE(r.log.empty());
        }
    }
}

// decoder: byte-at-a-time feeding gives identical results
TEST(Decoder, ByteAtATimeFeedingGivesIdenticalResults) {
    Builder b = full_sample();
    std::vector<uint8_t> stream;
    P::write_stream_header(stream, P::Role::Producer);
    stream.insert(stream.end(), b.out.begin(), b.out.end());
    Recorder r;
    StreamDecoder d(true);
    for (uint8_t byte : stream) EXPECT_TRUE(d.feed(&byte, 1, r));
    EXPECT_TRUE(d.finish());
    EXPECT_EQ(d.framer().peer_role(), 0);
    EXPECT_EQ(r.log, kExpected);
}

// decoder: unknown message types, record kinds, arg types and trailing bytes are skipped
TEST(Decoder, UnknownMessageTypesRecordKindsArgTypesAndTrailingBytesAreSkipped) {
    Builder b;
    b.unknown_message(0x55, {1, 2, 3});
    b.begin_events(1);
    b.unknown_record(200, {9, 9, 9, 9});
    b.zone(1, 0, 0, 0, 10, 20);
    b.unknown_record(99, {});
    b.end_events();
    // Hello with trailing unknown fields appended by a future minor revision.
    b.hello(5);
    std::vector<uint8_t> extra = b.out;
    {
        // Append 3 trailing bytes to the last message (Hello) and patch its size.
        Builder h;
        h.hello(6);
        uint32_t size = 0;
        std::memcpy(&size, h.out.data(), 4);
        size += 3;
        std::memcpy(h.out.data(), &size, 4);
        h.out.insert(h.out.end(), {0xEE, 0xEE, 0xEE});
        extra.insert(extra.end(), h.out.begin(), h.out.end());
    }
    // Zone with an args block containing an unknown arg type (77) between two known ones.
    {
        std::vector<uint8_t> m;
        P::Writer w(m);
        size_t tok = w.begin_message(P::Msg::Events);
        w.u64(2);
        size_t rt = w.begin_record(P::Rec::Zone);
        w.u8(1);
        w.u16(0);
        w.u16(P::flags::HasArgs);
        w.u32(0);
        w.u32(0);
        w.u64(1);
        w.u64(2);
        std::vector<uint8_t> a;
        P::Writer aw(a);
        aw.u8(3);
        aw.u32(1);
        aw.u8(1);
        aw.u16(8);
        aw.i64(11);
        aw.u32(2);
        aw.u8(77);
        aw.u16(5);
        aw.bytes("abcde", 5);
        aw.u32(3);
        aw.u8(4);
        aw.u16(1);
        aw.u8(1);
        w.u16(static_cast<uint16_t>(a.size()));
        w.bytes(a.data(), a.size());
        w.u8(0xAB);  // trailing field of a future revision inside the zone body
        w.end_record(rt);
        w.end_message(tok);
        extra.insert(extra.end(), m.begin(), m.end());
    }
    Recorder r;
    StreamDecoder d;
    EXPECT_TRUE(d.feed(extra.data(), extra.size(), r));
    EXPECT_EQ(r.unknown_msgs, 1);
    EXPECT_EQ(r.unknown_recs, 2);
    EXPECT_EQ(r.malformed, 0);
    bool saw_zone = false, saw_args = false;
    int hellos = 0;
    for (auto& l : r.log) {
        if (l.rfind("zone 1 0 0 0 0 10 20", 0) == 0) saw_zone = true;
        if (l.find("a=[1:1:11:0:0:][3:4:0:1:0:]") != std::string::npos) saw_args = true;
        if (l.rfind("hello", 0) == 0) ++hellos;
    }
    EXPECT_TRUE(saw_zone);
    EXPECT_TRUE(saw_args);
    EXPECT_EQ(hellos, 2);
}

// decoder: truncated messages and records are reported, not crashed on
TEST(Decoder, TruncatedMessagesAndRecordsAreReportedNotCrashedOn) {
    Builder b = full_sample();
    // Every prefix of the stream: decoding must stop cleanly with pending bytes.
    for (size_t cut = 0; cut < b.out.size(); cut += 7) {
        Recorder r;
        StreamDecoder d;
        d.feed(b.out.data(), cut, r);
        EXPECT_TRUE(d.ok());
    }
    // A message whose record body_size exceeds the message: malformed, decoding continues with the next message.
    std::vector<uint8_t> m;
    P::Writer w(m);
    size_t tok = w.begin_message(P::Msg::Events);
    w.u64(1);
    w.u8(1);
    w.u16(500);  // claims 500 bytes
    w.u8(0);
    w.end_message(tok);
    Builder after;
    after.str(1, "still decoded");
    m.insert(m.end(), after.out.begin(), after.out.end());
    Recorder r;
    StreamDecoder d;
    EXPECT_TRUE(d.feed(m.data(), m.size(), r));
    EXPECT_GE(r.malformed, 1);
    EXPECT_EQ(r.log.back(), "str 1 still decoded");
}

// decoder: framing errors are sticky and bad headers detected
TEST(Decoder, FramingErrorsAreStickyAndBadHeadersDetected) {
    std::vector<uint8_t> bad = {0, 0, 0, 0, 1};  // size 0
    Recorder r;
    StreamDecoder d;
    EXPECT_FALSE(d.feed(bad.data(), bad.size(), r));
    EXPECT_EQ(d.framer().state(), MessageFramer::State::BadFrame);
    std::vector<uint8_t> big = {0xFF, 0xFF, 0xFF, 0x7F, 1};
    StreamDecoder d2;
    EXPECT_FALSE(d2.feed(big.data(), big.size(), r));
    std::vector<uint8_t> hdr = {'N', 'O', 'P', 'E', 1, 0, 0, 0};
    StreamDecoder d3(true);
    EXPECT_FALSE(d3.feed(hdr.data(), hdr.size(), r));
    EXPECT_EQ(d3.framer().state(), MessageFramer::State::BadHeader);
    std::vector<uint8_t> v2 = {'S', 'V', 'K', 'T', 2, 0, 0, 0};
    StreamDecoder d4(true);
    EXPECT_FALSE(d4.feed(v2.data(), v2.size(), r));
    EXPECT_EQ(d4.framer().state(), MessageFramer::State::VersionMismatch);
}

// decoder: AuthRequest and AuthResponse (PROTOCOL 3.3) decode; trailing bytes are ignored
TEST(Decoder, AuthRequestAndAuthResponseDecode) {
    uint8_t nonce[32], pk[32], cn[32], sig[64];
    for (int i = 0; i < 32; ++i) {
        nonce[i] = uint8_t(i);
        pk[i] = uint8_t(0x40 + i);
        cn[i] = uint8_t(0x80 + i);
    }
    for (int i = 0; i < 64; ++i) sig[i] = uint8_t(0xC0 + i / 2);
    Builder b;
    b.auth_request(nonce, {1, 2, 3});
    b.auth_password("op", "pw\xC3\xA9");
    b.auth_token("t0k");
    b.auth_key(pk, cn, sig);
    b.unknown_message(uint8_t(P::Msg::AuthResponse), {9, 1, 2});  // an unknown method: no fields, the rest kept
    b.unknown_message(uint8_t(P::Msg::AuthResponse), {2, 1, 0, 'x', 0xEE, 0xEE});  // a token with trailing bytes
    Recorder r;
    StreamDecoder d(false);
    EXPECT_TRUE(d.feed(b.out.data(), b.out.size(), r));
    EXPECT_EQ(r.malformed, 0);
    EXPECT_EQ(r.unknown_msgs, 0);
    const std::string n = Recorder::hex(nonce, 32), k = Recorder::hex(pk, 32), c = Recorder::hex(cn, 32),
                      s = Recorder::hex(sig, 64);
    const std::vector<std::string> expected = {
        "authreq " + n + " 010203 e",          "authresp 1 [op] [pw\xC3\xA9] [] - - - rest=0",
        "authresp 2 [] [] [t0k] - - - rest=0", "authresp 3 [] [] [] " + k + " " + c + " " + s + " rest=0",
        "authresp 9 [] [] [] - - - rest=2",    "authresp 2 [] [] [x] - - - rest=2",
    };
    EXPECT_EQ(r.log, expected);
}

// decoder: offered method bits only for ids 1..31 (no shift by 32 or more)
TEST(Decoder, AuthRequestOfferedBitsOnlyForIds1To31) {
    uint8_t nonce[32] = {};
    Builder b;
    b.auth_request(nonce, {0, 31, 32, 255});
    b.auth_request(nonce, {});  // no method at all: still well-formed
    Recorder r;
    StreamDecoder d(false);
    EXPECT_TRUE(d.feed(b.out.data(), b.out.size(), r));
    EXPECT_EQ(r.malformed, 0);
    ASSERT_EQ(r.log.size(), 2);
    EXPECT_EQ(r.log[0], "authreq " + std::string(64, '0') + " 001f20ff 80000000");
    EXPECT_EQ(r.log[1], "authreq " + std::string(64, '0') + "  0");
}

// decoder: truncated AuthRequest / AuthResponse messages are malformed, not delivered
TEST(Decoder, TruncatedAuthMessagesAreMalformedNotDelivered) {
    uint8_t nonce[32] = {}, pk[32] = {}, cn[32] = {}, sig[64] = {};
    std::vector<std::vector<uint8_t>> msgs;
    {
        Builder b;
        b.auth_request(nonce, {1, 2, 3});
        msgs.push_back(b.out);
    }
    {
        Builder b;
        b.auth_password("user", "password");
        msgs.push_back(b.out);
    }
    {
        Builder b;
        b.auth_token("token");
        msgs.push_back(b.out);
    }
    {
        Builder b;
        b.auth_key(pk, cn, sig);
        msgs.push_back(b.out);
    }
    for (const std::vector<uint8_t>& whole : msgs) {
        // Every shorter payload (the size field patched): malformed, nothing delivered.
        for (size_t len = 0; len + 5 < whole.size(); ++len) {
            SCOPED_TRACE(::testing::Message() << "type " << int(whole[4]) << " payload " << len);
            Recorder r;
            EXPECT_FALSE(decode_message(whole[4], whole.data() + 5, len, r));
            EXPECT_EQ(r.malformed, 1);
            EXPECT_TRUE(r.log.empty());
        }
    }
    // method_count beyond the payload: truncated.
    std::vector<uint8_t> p(nonce, nonce + 32);
    p.push_back(5);
    p.push_back(1);
    Recorder r;
    EXPECT_FALSE(decode_message(uint8_t(P::Msg::AuthRequest), p.data(), p.size(), r));
    EXPECT_EQ(r.malformed, 1);
    EXPECT_TRUE(r.log.empty());
}

// decoder + model: random mutation fuzzing never crashes or hangs
TEST(Decoder, DecoderModelRandomMutationFuzzingNeverCrashesOrHangs) {
    Builder base = full_sample();
    // Add more varied content so mutations hit interesting structures.
    base.begin_events(9);
    for (int i = 0; i < 50; ++i)
        base.zone(1, uint16_t(i % 5), 2, 1, 10000 + i * 100, 10000 + i * 100 + 50, {{1, uint64_t(i)}});
    base.end_events();
    std::mt19937_64 rng(12345);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int iterations = 0;
    for (; iterations < 3000 && std::chrono::steady_clock::now() < deadline; ++iterations) {
        std::vector<uint8_t> v = base.out;
        int nmut = 1 + int(rng() % 8);
        for (int k = 0; k < nmut; ++k) {
            size_t pos = rng() % v.size();
            switch (rng() % 5) {
                case 0: v[pos] = uint8_t(rng()); break;
                case 1: v[pos] ^= uint8_t(1u << (rng() % 8)); break;
                case 2: v.erase(v.begin() + std::ptrdiff_t(pos)); break;
                case 3: v.insert(v.begin() + std::ptrdiff_t(pos), uint8_t(rng())); break;
                default: v.resize(pos + 1); break;
            }
            if (v.empty()) v.push_back(0);
        }
        // Raw decoder.
        Recorder r;
        StreamDecoder d;
        d.feed(v.data(), v.size(), r);
        // Full model ingestion (as a file image and as a manual source).
        TraceModel m;
        {
            std::vector<uint8_t> f;
            P::write_file_header(f);
            // wrap mutated bytes as stream 0 messages where possible, else raw
            f.insert(f.end(), {0, 0, 0, 0});
            f.insert(f.end(), v.begin(), v.end());
            m.add_file_image(f, "fuzz");
        }
        SourceId src = m.add_manual_source("fuzz-manual");
        m.feed(src, 0, v.data(), v.size());
        m.end_manual_source(src);
        m.ingest_all();
        // Exercise queries on whatever got in.
        for (const auto& t : m.tracks()) {
            for (const auto& l : t->lanes()) l.for_each_lod(kTimeMin, kTimeMax, 1000, [](const LodItem&) {});
        }
        m.range_statistics(kTimeMin, kTimeMax);
        m.for_each_flow_point([&](uint32_t, const FlowPointData& fp) { m.flow_chain(fp.flow_id); });
    }
    SVKT_NOTE("fuzz iterations: " << iterations);
    EXPECT_GT(iterations, 100);
}

// file reader: multi-stream, truncated tail and corrupt frames
TEST(Decoder, FileReaderMultiStreamTruncatedTailAndCorruptFrames) {
    Builder a, b;
    a.hello(1);
    a.str(1, "a");
    b.hello(2);
    b.str(1, "b");
    std::vector<uint8_t> f;
    P::write_file_header(f);
    a.append_to_file(f, 0);
    b.append_to_file(f, 7);
    FileReader r;
    ASSERT_TRUE(r.open_memory(f));
    FileMessage m;
    std::vector<std::pair<uint32_t, uint8_t>> seen;
    while (r.next(m)) seen.emplace_back(m.stream_id, m.type);
    EXPECT_FALSE(r.truncated());
    EXPECT_TRUE(r.error().empty());
    ASSERT_EQ(seen.size(), 4);
    EXPECT_EQ(seen[2].first, 7);
    // Truncated last record.
    std::vector<uint8_t> t(f.begin(), f.end() - 3);
    ASSERT_TRUE(r.open_memory(t));
    int n = 0;
    while (r.next(m)) ++n;
    EXPECT_EQ(n, 3);
    EXPECT_TRUE(r.truncated());
    // Bad magic / version.
    std::vector<uint8_t> bad = f;
    bad[0] = 'X';
    EXPECT_FALSE(r.open_memory(bad));
    bad = f;
    bad[8] = 9;
    EXPECT_FALSE(r.open_memory(bad));
}

// file writer/reader: on-disk round trip of framed sequences
TEST(Decoder, FileWriterReaderOnDiskRoundTripOfFramedSequences) {
    Builder a;
    a.hello(1);
    for (int i = 0; i < 1000; ++i) a.str(uint32_t(i + 1), "string number " + std::to_string(i));
    const svkt::test::TempPath tmp_path("test_reader_roundtrip.svkt");
    const std::string& path = tmp_path.str();
    {
        FileWriter w;
        ASSERT_TRUE(w.open(path));
        EXPECT_TRUE(w.write_framed_sequence(3, a.out));
        EXPECT_TRUE(w.close());
    }
    FileReader r;
    ASSERT_TRUE(r.open(path));
    FileMessage m;
    int n = 0;
    while (r.next(m)) {
        EXPECT_EQ(m.stream_id, 3);
        ++n;
    }
    EXPECT_EQ(n, 1001);
    EXPECT_EQ(r.bytes_read(), r.file_size());
}
