// Authentication of consumers, C++ producer (PROTOCOL 3.3, design 7.2): one in-process producer with all three
// methods (a fixed user / password, a token callback, two allowed keys in the config plus a keys file) and test
// consumers that speak the handshake byte by byte (svkt_test_consumer.hpp). The process shares one server, so every
// test starts from "unthrottled" hooks (AuthTest::SetUp) and checks counters as deltas.
#include "svkt_gtest.hpp"

#include "discovery.hpp"
#include "net.hpp"
#include "server.hpp"
#include "svkt_test_consumer.hpp"
#include "test_common.hpp"

#include <svkt/auth.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

using namespace svkt_test;
namespace fs = std::filesystem;
namespace sd = svkt::detail;
namespace auth = svkt::auth;

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kUser = "alice";
constexpr const char* kPassword = "correct horse battery";
constexpr const char* kToken = "tok-7f3a9c";
constexpr uint8_t kAuthRequest = static_cast<uint8_t>(proto::Msg::AuthRequest);
constexpr uint8_t kError = static_cast<uint8_t>(proto::Msg::Error);
constexpr uint8_t kHello = static_cast<uint8_t>(proto::Msg::Hello);

auth::Key32 make_seed(uint8_t v) {
    auth::Key32 s{};
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<uint8_t>(v + 7 * i);
    return s;
}
const auth::Key32 kSeedA = make_seed(0x11);      // allowed_keys[0]
const auth::Key32 kSeedB = make_seed(0x22);      // allowed_keys[1]
const auth::Key32 kSeedFile = make_seed(0x33);   // in the keys file
const auth::Key32 kSeedOther = make_seed(0x44);  // allowed nowhere

std::string key_line(const auth::Key32& seed, const char* comment) {
    auth::Key32 pk{};
    auth::ed25519_public_key(seed, pk);
    return auth::format_public_key_line(pk, comment);
}

std::atomic<uint64_t> g_token_calls{0};

struct Env {
    std::string dir, reg_dir, keys_file;
    uint16_t port = 0;
    bool ok = false;
};

sd::ServerTestHooks base_hooks() {
    sd::ServerTestHooks h;
    h.heartbeat_timeout_ms = 1500;
    h.replace_silence_ms = 700;
    h.send_deadline_ms = 4000;
    h.auth_budget = 1000000;  // unthrottled: refills every bucket (design 7, "shared process state")
    h.auth_refill_ms = 1;
    return h;
}

void write_file(const std::string& path, const std::string& text) {
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o << text;
}

Env& env() {
    static Env e = [] {
        Env r;
        r.dir = temp_path("auth");
        r.reg_dir = (fs::path(r.dir) / "registry").string();
        r.keys_file = (fs::path(r.dir) / "authorized_keys").string();
        fs::create_directories(r.dir);
        write_file(r.keys_file, "# keys file of the auth tests\n" + key_line(kSeedFile, "file key") + "\n");
        sd::set_discovery_overrides(r.reg_dir, true);
        sd::server_set_test_hooks(base_hooks());
        svkt::Config c = test_config();
        c.process_name = "svkt_auth_test";
        c.enable_server = true;
        c.enable_discovery = true;
        c.discovery_multicast = false;
        c.bind_address = "127.0.0.1";
        c.port = 0;
        c.max_consumers = 2;
        c.tiers = {{4ull << 20, svkt::Level::Detail}};
        c.max_threads = 64;
        c.max_fibers = 64;
        c.auth.required = true;
        c.auth.username = kUser;
        c.auth.password = kPassword;
        c.auth.token_check = [](std::string_view t) {
            g_token_calls.fetch_add(1);
            return t == kToken;
        };
        c.auth.allowed_keys = {key_line(kSeedA, "key a"), key_line(kSeedB, "key b")};
        c.auth.allowed_keys_file = r.keys_file;
        r.ok = svkt::init(c);
        r.port = svkt::stats().port;
        return r;
    }();
    return e;
}

sd::ServerDetails details() { return sd::server_details(); }

// Waits until the server has neither consumers nor pending connections (the previous test's connections are gone).
void wait_quiet() {
    for (int i = 0; i < 500; ++i) {
        const sd::ServerDetails d = details();
        if (d.consumers == 0 && d.pending == 0) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void login_ok(Consumer& c, const std::vector<uint8_t>& payload);

class AuthTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(env().ok);
        ASSERT_NE(env().port, 0);
        sd::server_set_test_hooks(base_hooks());
        wait_quiet();
        // A login goes through the worker only after every job an earlier test left there (a delayed check): the
        // worker is idle afterwards, so this test's timing does not depend on the previous one.
        {
            Consumer barrier;
            login_ok(barrier, Consumer::token_payload(kToken));
            barrier.bye();
        }
        wait_quiet();
        d0 = details();
        failures0 = svkt::stats().auth_failures;
    }
    void TearDown() override { sd::server_set_test_hooks(base_hooks()); }

    static void set_hooks(void (*f)(sd::ServerTestHooks&)) {
        sd::ServerTestHooks h = base_hooks();
        f(h);
        sd::server_set_test_hooks(h);
    }

    sd::ServerDetails d0;
    uint64_t failures0 = 0;
};

// Connects, sends the stream header and waits for the AuthRequest.
void start(Consumer& c) {
    c.ping_before_hello = false;
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.connect(env().port)));
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.expect_auth_request()));
}

bool streamed(Consumer& c, int ms = 15000) {
    return c.pump_until([](const File& f) { return f.history_end; }, ms);
}

// The producer answered with exactly one Error (after its header and AuthRequest), sent nothing else and closed.
void expect_only_error(Consumer& c, proto::ErrorCode code, const std::string& text, int ms = 3000) {
    c.pump_for(ms);
    EXPECT_TRUE(c.closed());
    EXPECT_FALSE(c.f.has_hello);
    EXPECT_FALSE(c.protocol_error);  // (also: no second stream header)
    for (const auto& e : c.f.errors) ADD_FAILURE() << e;
    SVKT_THROW_ON_FAILURE(ASSERT_EQ(c.f.error_msgs.size(), 1u));
    EXPECT_EQ(c.f.error_msgs[0].code, static_cast<uint32_t>(code));
    if (!text.empty()) {
        EXPECT_EQ(c.f.error_msgs[0].message, text);
    }
    EXPECT_EQ(c.f.msg_types, (std::vector<uint8_t>{kAuthRequest, kError}));
}

void expect_refused(Consumer& c) { expect_only_error(c, proto::ErrorCode::AuthFailed, "authentication failed"); }

// One complete login that must succeed; returns with the history received.
void login_ok(Consumer& c, const std::vector<uint8_t>& payload) {
    start(c);
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.send_auth_raw(payload)));
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(streamed(c)) << "no stream after a correct AuthResponse");
    EXPECT_TRUE(c.f.has_hello);
    EXPECT_EQ(c.f.hello.minor, proto::kMinorRevision);
    EXPECT_TRUE(c.f.error_msgs.empty());
}

// One complete login that must be refused with AuthFailed.
void login_refused(const std::vector<uint8_t>& payload) {
    Consumer c;
    start(c);
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.send_auth_raw(payload)));
    expect_refused(c);
}

std::vector<uint8_t> header_bytes() {
    std::vector<uint8_t> h;
    proto::write_stream_header(h, proto::Role::Consumer);
    return h;
}

size_t count_instants(const File& f, const std::string& name) {
    size_t n = 0;
    for (const auto& i : f.instants)
        if (f.name_of(i) == name) ++n;
    return n;
}

// Raw bytes of a connection for `ms` (or until it closes).
std::vector<uint8_t> receive_raw(net::Socket& s, int ms, bool* closed = nullptr) {
    std::vector<uint8_t> out;
    uint8_t buf[4096];
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    if (closed) *closed = false;
    while (Clock::now() < deadline) {
        const long r = net::recv_timeout(s.get(), buf, sizeof buf, 20);
        if (r < 0) {
            if (closed) *closed = true;
            break;
        }
        out.insert(out.end(), buf, buf + r);
    }
    return out;
}

uint8_t registry_busy() {
    const std::vector<uint8_t> b = read_file(sd::registry_file_path(svkt::instance_id()));
    if (b.size() < 8 || std::memcmp(b.data(), proto::kAnnounceMagic, 8) != 0) return 0xFF;
    proto::Reader r(b.data() + 8, b.size() - 8);
    r.u16();
    r.u16();
    r.u32();
    r.u64();
    const uint8_t busy = r.u8();
    return r.ok() ? busy : 0xFF;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// handshake
// ---------------------------------------------------------------------------------------------------------------

// After the consumer header exactly the producer header and one AuthRequest (methods 1 2 3), nothing more for 300 ms;
// two connections get different nonces.
TEST_F(AuthTest, GoldenHandshakeHeaderAndAuthRequestOnly) {
    std::array<std::vector<uint8_t>, 2> got;
    for (auto& g : got) {
        net::Socket s;
        ASSERT_TRUE(net::connect_tcp("127.0.0.1", env().port, s, 3000));
        const std::vector<uint8_t> h = header_bytes();
        ASSERT_TRUE(net::send_all(s.get(), h.data(), h.size()));
        bool closed = false;
        g = receive_raw(s, 600, &closed);
        EXPECT_FALSE(closed);
        ASSERT_EQ(g.size(), 8u + 4 + 1 + 32 + 1 + 3);
        std::vector<uint8_t> hdr;
        proto::write_stream_header(hdr, proto::Role::Producer);
        EXPECT_TRUE(std::equal(hdr.begin(), hdr.end(), g.begin()));
        const uint8_t frame[5] = {0x25, 0, 0, 0, 0x11};
        EXPECT_TRUE(std::equal(frame, frame + 5, g.begin() + 8));
        const uint8_t methods[4] = {3, 1, 2, 3};
        EXPECT_TRUE(std::equal(methods, methods + 4, g.end() - 4));
    }
    const std::vector<uint8_t> n0(got[0].begin() + 13, got[0].begin() + 45);
    const std::vector<uint8_t> n1(got[1].begin() + 13, got[1].begin() + 45);
    EXPECT_NE(n0, n1);
    EXPECT_NE(n0, std::vector<uint8_t>(32, 0));
    // no snapshot was taken for either of them
    EXPECT_EQ(details().snapshots, d0.snapshots);
}

// ---------------------------------------------------------------------------------------------------------------
// success
// ---------------------------------------------------------------------------------------------------------------

// Each method: Hello (minor revision 4), history, live events, Ping / Pong after it.
TEST_F(AuthTest, EachMethodStreamsAfterSuccess) {
    const auto check = [](const char* what, auto&& payload_of) {
        SCOPED_TRACE(what);
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_raw(payload_of(c)));
        ASSERT_TRUE(streamed(c));
        EXPECT_EQ(c.f.hello.minor, proto::kMinorRevision);
        EXPECT_EQ(c.f.msg_types[0], kAuthRequest);
        EXPECT_EQ(c.f.msg_types[1], kHello);
        const size_t history = count_instants(c.f, "auth_live");  // (earlier cases' instants are history here)
        SVKT_INSTANT("auth_live");
        EXPECT_TRUE(c.pump_until(
            [&](const File& f) { return count_instants(f, "auth_live") > history && !f.pongs.empty(); }, 10000));
        for (const auto& e : c.f.errors) ADD_FAILURE() << e;
        c.bye();
    };
    check("password", [](Consumer&) { return Consumer::password_payload(kUser, kPassword); });
    check("token", [](Consumer&) { return Consumer::token_payload(kToken); });
    check("key_a", [](Consumer& c) { return Consumer::key_payload(kSeedA, c.producer_nonce()); });
    check("key_b", [](Consumer& c) { return Consumer::key_payload(kSeedB, c.producer_nonce()); });
    check("key_file", [](Consumer& c) { return Consumer::key_payload(kSeedFile, c.producer_nonce()); });
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_ok, d0.auth_ok + 5);
    EXPECT_EQ(d.auth_failed, d0.auth_failed);
    EXPECT_EQ(svkt::stats().auth_failures, failures0);
}

// Bytes after the method's fields are ignored (PROTOCOL 3.2 extension rule).
TEST_F(AuthTest, TrailingBytesAfterTheFieldsAreAccepted) {
    const std::vector<uint8_t> tail = {0xDE, 0xAD, 0xBE, 0xEF, 0, 0, 0};
    for (int m = 1; m <= 3; ++m) {
        SCOPED_TRACE(m);
        Consumer c;
        start(c);
        std::vector<uint8_t> p = m == 1   ? Consumer::password_payload(kUser, kPassword)
                                 : m == 2 ? Consumer::token_payload(kToken)
                                          : Consumer::key_payload(kSeedA, c.producer_nonce());
        p.insert(p.end(), tail.begin(), tail.end());
        ASSERT_TRUE(c.send_auth_raw(p));
        EXPECT_TRUE(streamed(c));
        c.bye();
    }
}

// A message the consumer sends right behind its AuthResponse is kept and handled once the stream started.
TEST_F(AuthTest, MessagesSentRightAfterTheResponseAreHandledAfterHello) {
    Consumer c;
    start(c);
    std::vector<uint8_t> b =
        Consumer::frame(static_cast<uint8_t>(proto::Msg::AuthResponse), Consumer::token_payload(kToken));
    std::vector<uint8_t> ping;
    proto::Writer w(ping);
    const size_t t = w.begin_message(proto::Msg::Ping);
    w.u64(4242);
    w.u64(1);
    w.end_message(t);
    b.insert(b.end(), ping.begin(), ping.end());
    c.auto_ping = false;
    ASSERT_TRUE(c.send(b));
    EXPECT_TRUE(c.pump_until(
        [](const File& f) {
            return std::any_of(f.pongs.begin(), f.pongs.end(), [](const PongMsg& p) { return p.token == 4242; });
        },
        10000));
    EXPECT_TRUE(c.f.has_hello);
}

// ---------------------------------------------------------------------------------------------------------------
// refusals: every one is exactly Error{AuthFailed, "authentication failed"}, nothing else, then close
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, WrongCredentialsAreRefusedWithOneAnswer) {
    login_refused(Consumer::password_payload(kUser, "wrong"));
    login_refused(Consumer::password_payload("bob", kPassword));      // wrong user
    login_refused(Consumer::password_payload("mallory", kPassword));  // unknown user, right password
    login_refused(Consumer::password_payload("", kPassword));         // empty user reaches the comparison
    login_refused(Consumer::password_payload("alice ", kPassword));   // byte for byte
    login_refused(Consumer::password_payload("Alice", kPassword));    // no case folding
    login_refused(Consumer::token_payload("tok-wrong"));
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_failed, d0.auth_failed + 7);
    EXPECT_EQ(d.auth_ok, d0.auth_ok);
    EXPECT_EQ(svkt::stats().auth_failures, failures0 + 7);
}

TEST_F(AuthTest, KeyRefusals) {
    // a key that is not in the set, with a valid signature: never verified, counted as not a member
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedOther));
        expect_refused(c);
        EXPECT_EQ(details().auth_not_member, d0.auth_not_member + 1);
    }
    // an allowed key's response recorded on one connection, replayed on another (signature over the old nonce)
    {
        Consumer c1;
        start(c1);
        const std::vector<uint8_t> recorded = Consumer::key_payload(kSeedA, c1.producer_nonce());
        Consumer c2;
        start(c2);
        ASSERT_TRUE(c2.send_auth_raw(recorded));
        expect_refused(c2);
        c1.disconnect();
    }
    // the allowed key A presented, signed by another key
    {
        Consumer c;
        start(c);
        auth::Key32 pk_a{};
        auth::ed25519_public_key(kSeedA, pk_a);
        ASSERT_TRUE(c.send_auth_raw(Consumer::key_payload(kSeedOther, c.producer_nonce(), &pk_a)));
        expect_refused(c);
    }
    // the consumer nonce in the message is not the one that was signed
    {
        Consumer c;
        start(c);
        std::vector<uint8_t> p = Consumer::key_payload(kSeedA, c.producer_nonce());
        p[1 + 32] ^= 1;
        ASSERT_TRUE(c.send_auth_raw(p));
        expect_refused(c);
    }
    // a flipped signature bit
    {
        Consumer c;
        start(c);
        std::vector<uint8_t> p = Consumer::key_payload(kSeedB, c.producer_nonce());
        p[1 + 64 + 10] ^= 0x40;
        ASSERT_TRUE(c.send_auth_raw(p));
        expect_refused(c);
    }
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_failed, d0.auth_failed + 5);
    EXPECT_EQ(d.auth_not_member, d0.auth_not_member + 1);
    EXPECT_EQ(d.snapshots, d0.snapshots);
}

TEST_F(AuthTest, MalformedResponsesAreRefused) {
    auto with_method = [](uint8_t m, std::vector<uint8_t> rest) {
        rest.insert(rest.begin(), m);
        return rest;
    };
    std::vector<std::vector<uint8_t>> cases;
    cases.push_back({});                      // no method byte
    cases.push_back(with_method(0, {}));      // method 0
    cases.push_back(with_method(9, {}));      // method 9
    cases.push_back(with_method(4, {1, 2}));  // an id this producer does not know
    {
        // password method, but the payload holds a token-shaped single string
        std::vector<uint8_t> p = Consumer::token_payload(kToken);
        p[0] = 1;
        cases.push_back(p);
    }
    {
        // token method, but 128 key bytes
        std::vector<uint8_t> p(129, 0x41);
        p[0] = 2;
        cases.push_back(p);
    }
    // truncated payload of each method
    for (std::vector<uint8_t> p : {Consumer::password_payload(kUser, kPassword), Consumer::token_payload(kToken)}) {
        p.pop_back();
        cases.push_back(p);
    }
    {
        std::vector<uint8_t> p(1 + 127, 0);
        p[0] = 3;
        cases.push_back(p);
    }
    // str length beyond the payload
    cases.push_back(with_method(2, {0x10, 0x00, 'a', 'b'}));
    cases.push_back(with_method(1, {0x05, 0x00, 'a', 'l', 'i', 'c', 'e', 0xFF, 0xFF, 'x'}));
    // length limits
    cases.push_back(Consumer::password_payload(std::string(257, 'u'), kPassword));
    cases.push_back(Consumer::password_payload(kUser, std::string(1025, 'p')));
    cases.push_back(Consumer::token_payload(std::string(4097, 't')));
    // embedded U+0000
    cases.push_back(Consumer::password_payload(std::string("ali\0ce", 6), kPassword));
    cases.push_back(Consumer::token_payload(std::string("tok\0", 4)));
    // invalid UTF-8: overlong '/', lone surrogate, beyond U+10FFFF, truncated sequence
    cases.push_back(Consumer::password_payload(kUser, "\xC0\xAF"));
    cases.push_back(Consumer::password_payload("\xED\xA0\x80", kPassword));
    cases.push_back(Consumer::token_payload("\xF4\x90\x80\x80"));
    cases.push_back(Consumer::token_payload("abc\xE2\x82"));
    // empty secrets
    cases.push_back(Consumer::password_payload(kUser, ""));
    cases.push_back(Consumer::token_payload(""));
    const uint64_t token_calls0 = g_token_calls.load();
    for (size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(i);
        login_refused(cases[i]);
    }
    // format errors never reach the check (the token callback was not called) and use no budget
    EXPECT_EQ(g_token_calls.load(), token_calls0);
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_failed, d0.auth_failed + cases.size());
    EXPECT_EQ(d.auth_throttled, d0.auth_throttled);
    EXPECT_EQ(d.snapshots, d0.snapshots);
}

// ---------------------------------------------------------------------------------------------------------------
// not attempted: anything but an AuthResponse first
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, ConsumersThatDoNotAuthenticateGetAuthRequired) {
    const std::string too_old =
        "authentication required (password, token, key): this consumer is too old to authenticate (needs protocol "
        "revision 4); update svkt / svkt_viewer";
    // an old-style consumer: header, then Ping at once
    {
        Consumer c;  // ping_before_hello stays true: it pings right away
        ASSERT_TRUE(c.connect(env().port));
        const auto t0 = Clock::now();
        ASSERT_TRUE(c.ping(1));
        c.pump_until([](const File& f) { return !f.error_msgs.empty(); }, 3000);
        EXPECT_LT(Clock::now() - t0, std::chrono::seconds(1));
        expect_only_error(c, proto::ErrorCode::AuthRequired, too_old);
    }
    auto raw_first = [&](const std::vector<uint8_t>& bytes) {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send(bytes));
        expect_only_error(c, proto::ErrorCode::AuthRequired, too_old);
    };
    raw_first(Consumer::frame(0xEE, {1, 2, 3}));                                          // unknown type
    raw_first({0, 0, 0, 0});                                                              // size 0
    raw_first({0x7F, 0xFF, 0xFF, 0xFF, static_cast<uint8_t>(proto::Msg::AuthResponse)});  // size 0xFFFFFF7F
    raw_first(Consumer::frame(static_cast<uint8_t>(proto::Msg::Bye), {}));                // Bye
    {
        // an AuthResponse frame of 8193 bytes: answered from its size field, its body is never awaited
        std::vector<uint8_t> b = {0x01, 0x20, 0, 0, static_cast<uint8_t>(proto::Msg::AuthResponse), 2};
        raw_first(b);
    }
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_not_attempted, d0.auth_not_attempted + 6);
    EXPECT_EQ(d.auth_failed, d0.auth_failed);
    EXPECT_EQ(svkt::stats().auth_failures, failures0);
}

TEST_F(AuthTest, DeadlineWithoutResponseOrHeader) {
    set_hooks([](sd::ServerTestHooks& h) { h.auth_timeout_ms = 600; });
    {
        // header only, then silence
        Consumer c;
        start(c);
        const auto t0 = Clock::now();
        expect_only_error(c, proto::ErrorCode::AuthRequired, "authentication timed out", 5000);
        const auto dt = Clock::now() - t0;
        EXPECT_GE(dt, std::chrono::milliseconds(400));
        EXPECT_LT(dt, std::chrono::seconds(4));
    }
    {
        // no header at all: closed without a message
        net::Socket s;
        ASSERT_TRUE(net::connect_tcp("127.0.0.1", env().port, s, 3000));
        bool closed = false;
        const std::vector<uint8_t> got = receive_raw(s, 5000, &closed);
        EXPECT_TRUE(closed);
        EXPECT_TRUE(got.empty());
    }
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_timeouts, d0.auth_timeouts + 2);
}

// ---------------------------------------------------------------------------------------------------------------
// one attempt per connection
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, OneAttemptPerConnection) {
    {
        // a second AuthResponse after a refused one is never answered
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_token("nope"));
        c.pump_until([](const File& f) { return !f.error_msgs.empty(); }, 3000);
        (void)c.send_auth_token(kToken);
        expect_refused(c);
    }
    {
        // a second one after success is an unknown message to the streaming connection: ignored, the stream goes on
        Consumer c;
        login_ok(c, Consumer::token_payload(kToken));
        ASSERT_TRUE(c.send_auth_token(kToken));
        const size_t pongs = c.f.pongs.size();
        EXPECT_TRUE(c.pump_until([&](const File& f) { return f.pongs.size() >= pongs + 2; }, 5000));
        EXPECT_FALSE(c.closed());
        EXPECT_TRUE(c.f.error_msgs.empty());
        c.bye();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// throttle (design 2.6)
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, ThrottlePerMethod) {
    set_hooks([](sd::ServerTestHooks& h) {
        h.auth_budget = 3;
        h.auth_refill_ms = 400;
    });
    // three wrong passwords are checked, the fourth is not
    for (int i = 0; i < 3; ++i) login_refused(Consumer::password_payload(kUser, "guess"));
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_password(kUser, kPassword));  // even the right one: the bucket is empty
        expect_only_error(c, proto::ErrorCode::AuthUnavailable,
                          "too many failed authentication attempts; try again in a few seconds");
    }
    EXPECT_EQ(details().auth_throttled, d0.auth_throttled + 1);
    // the other methods have buckets of their own
    {
        Consumer c;
        login_ok(c, Consumer::token_payload(kToken));
    }
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedB));
        EXPECT_TRUE(streamed(c));
    }
    // keys that are not allowed cost no budget: more of them than the budget, then an allowed key still gets in
    for (int i = 0; i < 5; ++i) {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedOther));
        expect_refused(c);
    }
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedA));
        EXPECT_TRUE(streamed(c));
    }
    EXPECT_EQ(details().auth_throttled, d0.auth_throttled + 1);
    // after the refill the right password gets in, and correct attempts never use the budget
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (int i = 0; i < 10; ++i) {
        SCOPED_TRACE(i);
        Consumer c;
        login_ok(c, Consumer::password_payload(kUser, kPassword));
        c.bye();
    }
    EXPECT_EQ(details().auth_throttled, d0.auth_throttled + 1);
}

// ---------------------------------------------------------------------------------------------------------------
// pending table, slots, Busy, replace (design 2.5); max_consumers = 2, replace threshold 700 ms
// ---------------------------------------------------------------------------------------------------------------

// 8 pending connections that never authenticate do not stop 2 authenticated consumers; newcomers evict the oldest
// entry in state Header, else the oldest in state Response; the discovery busy flag stays 0 meanwhile.
TEST_F(AuthTest, PendingTableEvictsLeastProgressNotConsumers) {
    // 4 entries that got their AuthRequest (state Response), then 4 without a header (state Header)
    std::vector<std::unique_ptr<Consumer>> response, header;
    for (int i = 0; i < 4; ++i) {
        response.push_back(std::make_unique<Consumer>());
        start(*response.back());
    }
    for (int i = 0; i < 4; ++i) {
        header.push_back(std::make_unique<Consumer>());
        ASSERT_TRUE(header.back()->connect_raw(env().port));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));  // distinct accept times
    }
    for (int i = 0; i < 200 && details().pending < 8; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_EQ(details().pending, 8u);
    EXPECT_EQ(details().consumers, 0u);
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(registry_busy(), 0);  // pending connections never make the producer look busy
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // an authenticated consumer gets in: its connection evicted the oldest Header entry
    Consumer a;
    login_ok(a, Consumer::password_payload(kUser, kPassword));
    EXPECT_EQ(details().consumers, 1u);
    EXPECT_EQ(details().auth_evicted, d0.auth_evicted + 1);
    header[0]->pump_for(1000);
    EXPECT_TRUE(header[0]->closed());
    // newcomers that stay pending: the first takes the entry a left, the next ones evict the remaining Header
    // entries (oldest first), then the oldest Response entries
    std::vector<std::unique_ptr<Consumer>> more;
    for (int i = 0; i < 6; ++i) {
        more.push_back(std::make_unique<Consumer>());
        start(*more.back());
    }
    EXPECT_EQ(details().pending, 8u);
    EXPECT_EQ(details().auth_evicted, d0.auth_evicted + 6);
    for (int i = 1; i < 4; ++i) {
        header[i]->pump_for(1000);
        EXPECT_TRUE(header[i]->closed()) << i;
    }
    for (int i = 0; i < 2; ++i) {
        response[i]->pump_for(1000);
        EXPECT_TRUE(response[i]->closed()) << i;
        EXPECT_TRUE(response[i]->f.error_msgs.empty());  // evicted without a message
    }
    response[2]->pump_for(20);
    EXPECT_FALSE(response[2]->closed());
    // a second authenticated consumer evicts the oldest Response entry left and gets in too
    Consumer b;
    login_ok(b, Consumer::token_payload(kToken));
    response[2]->pump_for(1000);
    EXPECT_TRUE(response[2]->closed());
    response[3]->pump_for(20);
    EXPECT_FALSE(response[3]->closed());
    for (auto& m : more) {
        m->receive_some(1);
        EXPECT_FALSE(m->closed());
    }
    EXPECT_EQ(details().auth_evicted, d0.auth_evicted + 7);
    EXPECT_EQ(details().consumers, 2u);
    // (now both slots stream: a new consumer would get Busy, and the registry file says so)
    bool busy = false;
    for (int i = 0; i < 300 && !busy; ++i) {
        busy = registry_busy() == 1;
        a.pump_for(5);
        b.pump_for(5);
    }
    EXPECT_TRUE(busy);
    // the consumers kept streaming
    EXPECT_TRUE(a.pump_until([](const File& f) { return f.pongs.size() >= 2; }, 5000));
    EXPECT_FALSE(a.closed());
    EXPECT_FALSE(b.closed());
    a.bye();
    b.bye();
}

// Entries waiting for their verdict (state Queued) are never evicted; with all 8 Queued the newcomer is closed.
TEST_F(AuthTest, QueuedEntriesAreNeverEvicted) {
    // the worker sleeps on the first job long enough for the whole test; the others wait in the queue
    set_hooks([](sd::ServerTestHooks& h) { h.auth_check_delay_ms = 3000; });
    std::vector<std::unique_ptr<Consumer>> q;
    for (int i = 0; i < 7; ++i) {
        q.push_back(std::make_unique<Consumer>());
        start(*q.back());
        ASSERT_TRUE(q.back()->send_auth_token("wrong"));
    }
    Consumer resp;  // the one entry in state Response
    start(resp);
    for (int i = 0; i < 200 && details().pending < 8; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the 7 responses are framed and queued
    // a newcomer evicts the Response entry, not a Queued one
    Consumer n1;
    start(n1);
    ASSERT_TRUE(n1.send_auth_token("wrong too"));
    resp.pump_for(1000);
    EXPECT_TRUE(resp.closed());
    // now all 8 are Queued: the next newcomer is closed itself
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        net::Socket s;
        ASSERT_TRUE(net::connect_tcp("127.0.0.1", env().port, s, 3000));
        const std::vector<uint8_t> h = header_bytes();
        (void)net::send_all(s.get(), h.data(), h.size());
        bool closed = false;
        const std::vector<uint8_t> got = receive_raw(s, 2000, &closed);
        EXPECT_TRUE(closed);
        EXPECT_TRUE(got.empty());
    }
    for (auto& c : q) EXPECT_FALSE(c->closed());
    EXPECT_EQ(details().auth_evicted, d0.auth_evicted + 2);
    EXPECT_LE(details().auth_queue_max, 8u);
    // closing them cancels the queued jobs
    for (auto& c : q) c->disconnect();
    n1.disconnect();
    sd::server_set_test_hooks(base_hooks());
    for (int i = 0; i < 300 && details().pending > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(details().pending, 0u);
    // 8 jobs: the one the worker sleeps on is not in the queue any more, the other 7 are removed
    EXPECT_EQ(details().auth_jobs_cancelled, d0.auth_jobs_cancelled + 7);
}

// Busy only after authentication (without a second stream header); an unauthenticated newcomer replaces nobody, an
// authenticated one replaces a consumer silent beyond the threshold.
TEST_F(AuthTest, BusyAndReplaceOnlyAfterAuthentication) {
    Consumer a, b;
    login_ok(a, Consumer::password_payload(kUser, kPassword));
    login_ok(b, Consumer::token_payload(kToken));
    // both pinging: a third that authenticates gets Busy
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedA));
        bool done = false;
        for (int i = 0; i < 300 && !done; ++i) {
            a.pump_for(5);
            b.pump_for(5);
            c.receive_some(5);
            done = c.closed();
        }
        expect_only_error(c, proto::ErrorCode::Busy, "the producer already serves its maximum number of consumers");
    }
    EXPECT_EQ(details().connections_rejected_busy, d0.connections_rejected_busy + 1);
    // b falls silent (no pings) beyond the replace threshold, a keeps pinging
    b.auto_ping = false;
    const auto silent_from = Clock::now();
    Consumer un;  // unauthenticated: never replaces b, never gets Busy
    start(un);
    while (Clock::now() - silent_from < std::chrono::milliseconds(900)) {
        a.pump_for(20);
        un.receive_some(5);
    }
    EXPECT_FALSE(un.closed());
    EXPECT_TRUE(un.f.error_msgs.empty());
    EXPECT_EQ(details().consumers, 2u);
    EXPECT_EQ(details().connections_replaced, d0.connections_replaced);
    // once it authenticates it replaces b
    ASSERT_TRUE(un.send_auth_key(kSeedB));
    bool streaming = false;
    for (int i = 0; i < 400 && !streaming; ++i) {
        a.pump_for(5);
        streaming = un.pump_until([](const File& f) { return f.history_end; }, 5);
    }
    EXPECT_TRUE(streaming);
    b.pump_for(1000);
    EXPECT_TRUE(b.closed());
    EXPECT_EQ(details().connections_replaced, d0.connections_replaced + 1);
    a.bye();
    un.bye();
}

// An admitted consumer whose verdict took longer than the replace threshold counts as heard from at its admission:
// the next authenticated newcomer gets Busy instead of replacing it.
TEST_F(AuthTest, SlowVerdictDoesNotMakeTheNewConsumerAReplaceVictim) {
    Consumer a;
    login_ok(a, Consumer::password_payload(kUser, kPassword));
    set_hooks([](sd::ServerTestHooks& h) { h.auth_check_delay_ms = 1000; });
    Consumer c, d;
    start(c);
    c.auto_ping = false;  // c sends nothing after its AuthResponse
    start(d);
    ASSERT_TRUE(c.send_auth_token(kToken));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // c's job is the one the worker sleeps on
    ASSERT_TRUE(d.send_auth_key(kSeedA));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sd::server_set_test_hooks(base_hooks());  // d's check runs right after c's (no delay)
    bool d_done = false;
    for (int i = 0; i < 600 && !d_done; ++i) {
        a.pump_for(5);
        c.receive_some(2);
        d.receive_some(2);
        d_done = d.closed() || d.f.has_hello;
    }
    EXPECT_TRUE(c.f.has_hello);
    expect_only_error(d, proto::ErrorCode::Busy, "the producer already serves its maximum number of consumers");
    EXPECT_FALSE(c.closed());
    EXPECT_EQ(details().connections_replaced, d0.connections_replaced);
    a.bye();
    c.bye();
}

// On a non-loopback bind at most 2 pending connections per source address (here forced by the test hook).
TEST_F(AuthTest, PendingPerSourceLimit) {
    set_hooks([](sd::ServerTestHooks& h) { h.auth_pending_per_source = 2; });
    Consumer p1, p2;
    start(p1);
    start(p2);
    net::Socket s;
    ASSERT_TRUE(net::connect_tcp("127.0.0.1", env().port, s, 3000));
    const std::vector<uint8_t> h = header_bytes();
    (void)net::send_all(s.get(), h.data(), h.size());
    bool closed = false;
    const std::vector<uint8_t> got = receive_raw(s, 2000, &closed);
    EXPECT_TRUE(closed);
    EXPECT_TRUE(got.empty());
    EXPECT_EQ(details().auth_per_source_refused, d0.auth_per_source_refused + 1);
    EXPECT_FALSE(p1.closed());
    EXPECT_FALSE(p2.closed());
}

// ---------------------------------------------------------------------------------------------------------------
// costs before authentication
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, NoSnapshotBeforeAuthentication) {
    for (int i = 0; i < 20; ++i) login_refused(Consumer::password_payload(kUser, std::to_string(i)));
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.snapshots, d0.snapshots);
    EXPECT_EQ(d.records_sent, d0.records_sent);
    EXPECT_EQ(d.auth_failed, d0.auth_failed + 20);
}

// More than 16 KiB of input while the verdict is outstanding closes the connection.
TEST_F(AuthTest, PendingInputIsCapped) {
    set_hooks([](sd::ServerTestHooks& h) { h.auth_check_delay_ms = 1000; });
    Consumer c;
    start(c);
    std::vector<uint8_t> b =
        Consumer::frame(static_cast<uint8_t>(proto::Msg::AuthResponse), Consumer::token_payload(kToken));
    b.resize(b.size() + 64 * 1024, 0x5A);
    (void)c.send(b);
    c.pump_for(3000);
    EXPECT_TRUE(c.closed());
    EXPECT_FALSE(c.f.has_hello);
}

// An exception while an authenticated connection is admitted (the handshake snapshot) drops that connection only.
TEST_F(AuthTest, AdmissionExceptionDropsOnlyThatConnection) {
    Consumer a;
    login_ok(a, Consumer::password_payload(kUser, kPassword));
    set_hooks([](sd::ServerTestHooks& h) { h.throw_in_handshake = true; });
    {
        Consumer b;
        start(b);
        ASSERT_TRUE(b.send_auth_token(kToken));
        for (int i = 0; i < 300 && !b.closed(); ++i) {
            a.pump_for(5);
            b.receive_some(5);
        }
        EXPECT_TRUE(b.closed());
    }
    sd::server_set_test_hooks(base_hooks());
    const size_t pongs = a.f.pongs.size();
    EXPECT_TRUE(a.pump_until([&](const File& f) { return f.pongs.size() >= pongs + 2; }, 5000));
    EXPECT_FALSE(a.closed());
    EXPECT_EQ(details().exceptions, d0.exceptions + 1);
    a.bye();
}

// An exception while a new connection enters the pending table (its input buffer) closes that connection only: the
// streaming consumer and the other pending connection stay.
TEST_F(AuthTest, AcceptExceptionClosesOnlyTheNewcomer) {
    Consumer a;
    login_ok(a, Consumer::password_payload(kUser, kPassword));
    Consumer p;
    start(p);  // pending, state Response
    set_hooks([](sd::ServerTestHooks& h) { h.throw_in_auth_accept = true; });
    {
        net::Socket s;
        ASSERT_TRUE(net::connect_tcp("127.0.0.1", env().port, s, 3000));
        const std::vector<uint8_t> h = header_bytes();
        (void)net::send_all(s.get(), h.data(), h.size());
        bool closed = false;
        const std::vector<uint8_t> got = receive_raw(s, 3000, &closed);
        EXPECT_TRUE(closed);
        EXPECT_TRUE(got.empty());
    }
    sd::server_set_test_hooks(base_hooks());
    EXPECT_EQ(details().exceptions, d0.exceptions + 1);
    const size_t pongs = a.f.pongs.size();
    EXPECT_TRUE(a.pump_until([&](const File& f) { return f.pongs.size() >= pongs + 2; }, 5000));
    EXPECT_FALSE(a.closed());
    // the pending connection was kept too: it still authenticates
    p.receive_some(1);
    ASSERT_FALSE(p.closed());
    ASSERT_TRUE(p.send_auth_token(kToken));
    EXPECT_TRUE(streamed(p));
    a.bye();
    p.bye();
}

// ---------------------------------------------------------------------------------------------------------------
// keys file, read at each attempt
// ---------------------------------------------------------------------------------------------------------------

TEST_F(AuthTest, KeysFileIsReadAtEachAttempt) {
    const std::string path = env().keys_file;
    const std::string original = "# keys file of the auth tests\n" + key_line(kSeedFile, "file key") + "\n";
    auto try_key = [](const auth::Key32& seed) {
        Consumer c;
        start(c);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(c.send_auth_key(seed)));
        const bool ok = streamed(c, 5000);
        if (ok) c.bye();
        return ok;
    };
    // appended while the producer runs: accepted on the next attempt
    EXPECT_FALSE(try_key(kSeedOther));
    write_file(path, original + "ssh-rsa AAAAB3NzaC1yc2E other\nrestrict " + key_line(kSeedOther, "restricted") + "\n" +
                         key_line(kSeedOther, "appended") + "\r\n");
    EXPECT_TRUE(try_key(kSeedOther));
    // only with options: not accepted
    write_file(path, original + "from=\"127.0.0.1\" " + key_line(kSeedOther, "with options") + "\n");
    EXPECT_FALSE(try_key(kSeedOther));
    // removed: refused
    write_file(path, original);
    EXPECT_FALSE(try_key(kSeedOther));
    EXPECT_TRUE(try_key(kSeedFile));
    const uint64_t errors0 = details().auth_keys_file_errors;
    // deleted: refused, no crash
    fs::remove(path);
    EXPECT_FALSE(try_key(kSeedFile));
    EXPECT_EQ(details().auth_keys_file_errors, errors0 + 1);
    // replaced by a directory: refused at once, counted; a following token login is not held up
    fs::create_directories(path);
    const auto t0 = Clock::now();
    EXPECT_FALSE(try_key(kSeedFile));
    EXPECT_LT(Clock::now() - t0, std::chrono::seconds(3));
    EXPECT_EQ(details().auth_keys_file_errors, errors0 + 2);
    {
        Consumer c;
        login_ok(c, Consumer::token_payload(kToken));
        c.bye();
    }
    fs::remove(path);
#if !defined(_WIN32)
    // a FIFO: never opened for a blocking read
    ASSERT_EQ(::mkfifo(path.c_str(), 0600), 0);
    const auto t1 = Clock::now();
    EXPECT_FALSE(try_key(kSeedFile));
    EXPECT_LT(Clock::now() - t1, std::chrono::seconds(3));
    EXPECT_EQ(details().auth_keys_file_errors, errors0 + 3);
    {
        Consumer c;
        login_ok(c, Consumer::token_payload(kToken));
        c.bye();
    }
    fs::remove(path);
#endif
    // the config keys never depended on the file
    EXPECT_TRUE(try_key(kSeedA));
    write_file(path, original);
    EXPECT_TRUE(try_key(kSeedFile));
}

// A keys file near its size limit: the usual one plus kBulkKeys valid keys (about 60 KiB, under the 64 KiB limit).
// Restores the usual keys file when it goes out of scope.
namespace {
constexpr size_t kBulkKeys = 700;
auth::Key32 bulk_seed(size_t i) {
    auth::Key32 s = make_seed(0x55);
    s[0] = static_cast<uint8_t>(i);
    s[1] = static_cast<uint8_t>(i >> 8);
    return s;
}
struct LargeKeysFile {
    std::string path = env().keys_file;
    std::string original = "# keys file of the auth tests\n" + key_line(kSeedFile, "file key") + "\n";
    std::string text;
    LargeKeysFile() {
        text = original;
        for (size_t i = 0; i < kBulkKeys; ++i) text += key_line(bulk_seed(i), "bulk") + "\n";
        write_file(path, text);
    }
    ~LargeKeysFile() { write_file(path, original); }
    LargeKeysFile(const LargeKeysFile&) = delete;
    LargeKeysFile& operator=(const LargeKeysFile&) = delete;
};
}  // namespace

// A keys file near its size limit full of valid keys: a key that is in none of them is refused as not a member
// (AuthFailed, never AuthUnavailable) and gets its budget token back, more often than the budget allows; a key on
// the file's last line still gets in afterwards. (The lookup compares each line's base64 field, design 2.6.)
TEST_F(AuthTest, LargeKeysFileNonMemberIsRefundedAndRefused) {
    const LargeKeysFile file;
    ASSERT_LT(file.text.size(), 64u * 1024);
    set_hooks([](sd::ServerTestHooks& h) {
        h.auth_budget = 2;
        h.auth_refill_ms = 600000;  // no refill during the test
    });
    constexpr int kAttempts = 6;
    for (int i = 0; i < kAttempts; ++i) {
        SCOPED_TRACE(i);
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(kSeedOther));
        expect_refused(c);
    }
    sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_not_member, d0.auth_not_member + kAttempts);
    EXPECT_EQ(d.auth_failed, d0.auth_failed + kAttempts);
    EXPECT_EQ(d.auth_throttled, d0.auth_throttled);
    // the last key of the file and the first one: still members, still within the budget
    for (const auth::Key32& seed : {bulk_seed(kBulkKeys - 1), kSeedFile}) {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_key(seed));
        EXPECT_TRUE(streamed(c));
        c.bye();
    }
    d = details();
    EXPECT_EQ(d.auth_ok, d0.auth_ok + 2);
    EXPECT_EQ(d.auth_throttled, d0.auth_throttled);
}

// The same tests' process (the producer with authentication), gates in a suite of its own (--gtest_filter=*Perf.*).
class AuthPerf : public AuthTest {};

// Non-member keys against the large keys file, unthrottled (refunded, so no budget limits them): each attempt costs
// a file read and a string compare per line, never a curve operation per line (design 2.6). Parsing every key of
// the file (two scalar multiplications per line) took about 35-39 ms per attempt on a desktop PC; the comparison
// takes well under 1 ms, so the gate on what the large file adds to an attempt has a wide margin.
TEST_F(AuthPerf, NonMemberKeyAttemptsAgainstALargeKeysFileAreCheap) {
    using Ms = std::chrono::duration<double, std::milli>;
    const LargeKeysFile file;
    // reference: what parsing the whole file costs (the check must not do it) and what the comparison costs
    {
        std::vector<auth::Key32> keys;
        const auto t0 = Clock::now();
        auth::parse_public_keys(file.text, keys);
        const auto t1 = Clock::now();
        auth::Key32 other{};
        auth::ed25519_public_key(kSeedOther, other);
        const bool found = auth::file_has_key(file.text, other);
        const auto t2 = Clock::now();
        EXPECT_EQ(keys.size(), kBulkKeys + 1);
        EXPECT_FALSE(found);
        SVKT_NOTE("keys file of " << file.text.size() << " bytes: parsing every key " << Ms(t1 - t0).count()
                                  << " ms, looking for a non-member key " << Ms(t2 - t1).count() << " ms");
    }
    // Time from the AuthResponse to the refusal, alternately against the usual two-line keys file and the large one.
    // The verdict is polled for at the stream interval, which Windows rounds up to its timer tick (about 15.6 ms), so
    // the check's own cost is the difference of the two medians.
    auto refusal_ms = [] {
        Consumer c;
        start(c);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(c.send_auth_key(kSeedOther)));
        const auto t0 = Clock::now();
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(c.pump_until([](const File& f) { return !f.error_msgs.empty(); }, 5000)));
        const double ms = Ms(Clock::now() - t0).count();
        expect_refused(c);
        return ms;
    };
    constexpr int kRounds = 15;
    std::vector<double> small_ms, large_ms;
    for (int i = 0; i < kRounds; ++i) {
        SCOPED_TRACE(i);
        write_file(file.path, file.original);
        small_ms.push_back(refusal_ms());
        write_file(file.path, file.text);
        large_ms.push_back(refusal_ms());
    }
    const sd::ServerDetails d = details();
    EXPECT_EQ(d.auth_not_member, d0.auth_not_member + 2 * kRounds);
    EXPECT_EQ(d.auth_throttled, d0.auth_throttled);
    std::sort(small_ms.begin(), small_ms.end());
    std::sort(large_ms.begin(), large_ms.end());
    const double small_median = small_ms[kRounds / 2], large_median = large_ms[kRounds / 2];
    const double per_attempt = large_median - small_median;
    SVKT_NOTE(kRounds << " non-member key attempts each, AuthResponse to refusal: usual keys file median "
                      << small_median << " ms (max " << small_ms.back() << "), large keys file median " << large_median
                      << " ms (max " << large_ms.back() << "): " << per_attempt
                      << " ms per attempt for the large file");
    SVKT_PERF_EXPECT_LT(per_attempt, 5.0);
}

// ---------------------------------------------------------------------------------------------------------------
// shutdown
// ---------------------------------------------------------------------------------------------------------------

// shutdown() with a pending connection and a job at the worker returns within its bound; after init() again the
// server authenticates as before (only the digests of the fixed credentials were kept).
TEST_F(AuthTest, ShutdownWithPendingAndAJobAtTheWorker) {
    set_hooks([](sd::ServerTestHooks& h) { h.auth_check_delay_ms = 1500; });
    Consumer pending, queued;
    start(pending);
    start(queued);
    ASSERT_TRUE(queued.send_auth_password(kUser, kPassword));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the worker sleeps on the job
    const auto t0 = Clock::now();
    svkt::shutdown();
    const auto dt = Clock::now() - t0;
    EXPECT_LT(dt, std::chrono::seconds(5));
    SVKT_NOTE("shutdown with a check in progress took "
              << std::chrono::duration_cast<std::chrono::milliseconds>(dt).count() << " ms");
    pending.pump_for(2000);
    queued.pump_for(2000);
    EXPECT_TRUE(pending.closed());
    EXPECT_TRUE(queued.closed());
    EXPECT_FALSE(queued.f.has_hello);
    sd::server_set_test_hooks(base_hooks());
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    env().port = svkt::stats().port;
    ASSERT_NE(env().port, 0);
    Consumer c;
    login_ok(c, Consumer::password_payload(kUser, kPassword));
    c.bye();
    login_refused(Consumer::password_payload(kUser, ""));
    login_refused(Consumer::password_payload("", ""));
}
