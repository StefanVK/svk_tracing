// Connection against producers that require authentication (PROTOCOL 3.3), played by the mock producer
// (mock_producer.hpp): the consumer sends nothing before the producer's first message, answers an AuthRequest with
// one method, falls back by reconnecting, keeps password and token off non-loopback peers, and reports the outcome
// in status().auth.
#include "builder.hpp"
#include "key_files.hpp"
#include "mock_producer.hpp"
#include "net.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/auth.hpp>
#include <svkt/reader/auth.hpp>
#include <svkt/reader/connection.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace svkt::reader;
using svkt::test::MockProducer;
using svkt::test::TempPath;
namespace P = svkt::proto;

namespace {

using Clock = std::chrono::steady_clock;

template <class Pred>
bool wait_for(Pred p, int ms) {
    auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return p();
}

constexpr uint8_t kPassword = uint8_t(P::AuthMethod::Password);
constexpr uint8_t kToken = uint8_t(P::AuthMethod::Token);
constexpr uint8_t kKey = uint8_t(P::AuthMethod::Ed25519);
constexpr uint32_t bit(uint8_t m) { return 1u << m; }

bool ended(const ConnectionStatus& s) { return s.state == ConnState::Closed || s.state == ConnState::Failed; }

// A key pair whose private key file lives as long as the object.
struct KeyFile {
    svkt::auth::Key32 seed, public_key{};
    TempPath file;
    explicit KeyFile(uint8_t base, const char* name, const svkt::test::KeyFileSpec& spec = {})
        : seed(svkt::test::test_seed(base)), file(name) {
        svkt::auth::ed25519_public_key(seed, public_key);
        std::ofstream f(file.path(), std::ios::binary);
        const std::string text = svkt::test::openssh_key_file(seed, spec);
        f.write(text.data(), std::streamsize(text.size()));
    }
};

// The configuration directory of this process points into an empty temporary directory for the scope (no default
// key unless a test writes one): APPDATA (Windows), XDG_CONFIG_HOME and HOME (elsewhere).
struct ScopedConfigDir {
    TempPath dir{"test_auth_config"};
#ifdef _WIN32
    svkt::test::EnvOverride appdata{"APPDATA", dir.str()};
#else
    svkt::test::EnvOverride xdg{"XDG_CONFIG_HOME", dir.str()};
    svkt::test::EnvOverride home{"HOME", dir.str()};
#endif
    ScopedConfigDir() { std::filesystem::create_directories(dir.path() / "svkt"); }
};

ConnectionOptions options_for(const MockProducer& mock, const std::string& host = "127.0.0.1") {
    ConnectionOptions o;
    o.host = host;
    o.port = mock.port;
    return o;
}

// Every message type in the batches popped so far.
std::vector<uint8_t> popped_types(Connection& c) {
    std::vector<uint8_t> types;
    Batch b;
    while (c.pop(b)) {
        MessageFramer f(false);
        f.feed(b.data.data(), b.data.size());
        FramedMessage m;
        while (f.next(m)) types.push_back(m.type);
    }
    return types;
}

bool contains(const std::vector<uint8_t>& v, P::Msg t) {
    return std::find(v.begin(), v.end(), static_cast<uint8_t>(t)) != v.end();
}

// A non-loopback IPv4 address of this host ("" if it has none): the source address of a route to a documentation
// address (a UDP connect sends nothing).
std::string non_loopback_address() {
    net_init();
    net::socket_t s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == net::kInvalid) return {};
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &sa.sin_addr);
    std::string out;
    if (::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0) {
        sockaddr_in me{};
        socklen_t len = sizeof(me);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0 && me.sin_addr.s_addr != 0 &&
            (ntohl(me.sin_addr.s_addr) >> 24) != 127) {
            char buf[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf));
            out = buf;
        }
    }
    net::close_socket(s);
    return out;
}

}  // namespace

// A producer that does not ask: nothing changes, and the consumer sends nothing after its stream header before the
// producer's first message (the mock delays Hello by 300 ms and counts what arrives meanwhile).
TEST(ConnectionAuth, WithoutAuthRequestNothingChangesAndNothingIsSentBeforeHello) {
    MockProducer mock(MockProducer::Mode::Normal, 0, {}, "127.0.0.1", 300);
    ConnectionOptions o = options_for(mock);
    o.auth.token = "unused";  // set explicitly: one log line says the producer did not ask
    Connection c(o);
    ASSERT_TRUE(c.start());
    ASSERT_TRUE(wait_for([&] { return c.status().history_done; }, 5000));
    EXPECT_TRUE(wait_for([&] { return mock.pings.load() >= 1; }, 3000));
    const ConnectionStatus st = c.status();
    EXPECT_EQ(st.state, ConnState::Streaming);
    EXPECT_EQ(st.auth.outcome, AuthOutcome::None);
    EXPECT_EQ(st.auth.offered, 0u);
    EXPECT_EQ(mock.early_bytes.load(), 0u);
    bool logged = false;
    for (const std::string& l : c.take_log())
        logged = logged || l.find("did not ask for authentication") != std::string::npos;
    EXPECT_TRUE(logged);
    c.stop(true);
}

// Each method: the right response bytes (the mock checks them; for the key it verifies the signature over its own
// nonce), then Hello and Streaming; AuthRequest never reaches a batch.
TEST(ConnectionAuth, EachMethodAuthenticatesAndTheAuthRequestIsNotInABatch) {
    const ScopedConfigDir config;
    const KeyFile key(0x21, "test_auth_each_key");
    for (const uint8_t method : {kPassword, kToken, kKey}) {
        SCOPED_TRACE(::testing::Message() << "method " << int(method));
        MockProducer::Auth a;
        a.require = true;
        a.methods = {method};
        a.user = "op";
        a.password = "pw\xC3\xA9";
        a.token = "t0ken";
        a.keys = {key.public_key};
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        if (method == kPassword) {
            o.auth.username = "op";
            o.auth.password = "pw\xC3\xA9";
        } else if (method == kToken) {
            o.auth.token = "t0ken";
        } else {
            o.auth.key_file = key.file.str();
        }
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.auth.used, method);
        EXPECT_EQ(st.auth.offered, bit(method));
        EXPECT_EQ(st.auth.tried, bit(method));
        EXPECT_FALSE(st.auth.automatic);
        EXPECT_EQ(st.hello.process_name, "mock");
        ASSERT_EQ(mock.received().size(), 1u);
        EXPECT_TRUE(mock.received()[0].accepted);
        EXPECT_EQ(mock.connections.load(), 1);
        EXPECT_TRUE(wait_for([&] { return mock.pings.load() >= 1; }, 3000));  // pings start with Hello
        const std::vector<uint8_t> types = popped_types(c);
        EXPECT_TRUE(contains(types, P::Msg::Hello));
        EXPECT_FALSE(contains(types, P::Msg::AuthRequest));
        bool logged = false;
        for (const std::string& l : c.take_log())
            logged =
                logged || l.find(std::string("authenticated (") + auth_method_name(method) + ")") != std::string::npos;
        EXPECT_TRUE(logged);
        c.stop(true);
    }
}

// Method choice: the key first when everything is offered and set; a set that does not fit gives NoCredentials
// without sending anything, and the error names what the producer wants.
TEST(ConnectionAuth, KeyIsChosenFirstAndNoFittingCredentialSendsNothing) {
    const ScopedConfigDir config;
    const KeyFile key(0x22, "test_auth_choice_key");
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kPassword, kToken, kKey};
        a.user = "op";
        a.password = "pw";
        a.token = "tok";
        a.keys = {key.public_key};
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.username = "op";
        o.auth.password = "pw";
        o.auth.token = "tok";
        o.auth.key_file = key.file.str();
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().state == ConnState::Streaming || ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().auth.used, kKey);
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(mock.connections.load(), 1);
    }
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.username = "op";
        o.auth.password = "pw";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.state, ConnState::Failed);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_EQ(st.auth.offered, bit(kToken));
        EXPECT_EQ(st.auth.used, 0);
        EXPECT_NE(st.error.find("token"), std::string::npos) << st.error;
        EXPECT_EQ(st.error, "the producer requires authentication (token); no credentials for it are set");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_EQ(mock.auth_responses.load(), 0);
        EXPECT_FALSE(st.have_hello);
    }
}

// Fallback: a refused method is followed by a new connection with the next one; both refused = Refused after
// exactly two connections; an explicit method gets one connection and no fallback.
TEST(ConnectionAuth, ARefusedMethodFallsBackByReconnectingOncePerRemainingMethod) {
    const ScopedConfigDir config;
    const KeyFile key(0x23, "test_auth_fallback_key");
    const KeyFile other(0x24, "test_auth_fallback_other");
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kPassword, kKey};
    a.user = "op";
    a.password = "right";
    a.keys = {other.public_key};  // our key is not in the set
    {
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.key_file = key.file.str();
        o.auth.username = "op";
        o.auth.password = "right";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.auth.used, kPassword);
        EXPECT_EQ(st.auth.tried, bit(kPassword) | bit(kKey));
        EXPECT_EQ(mock.connections.load(), 2);
        const std::vector<MockProducer::Received> r = mock.received();
        ASSERT_EQ(r.size(), 2u);
        EXPECT_EQ(r[0].method, kKey);
        EXPECT_EQ(r[1].method, kPassword);
        bool logged = false;
        for (const std::string& l : c.take_log())
            logged = logged || l.find("authentication with key was refused; trying password") != std::string::npos;
        EXPECT_TRUE(logged);
        // The refusal that led to the fallback is not in a batch.
        const std::vector<uint8_t> types = popped_types(c);
        EXPECT_FALSE(contains(types, P::Msg::Error));
        EXPECT_TRUE(contains(types, P::Msg::Hello));
    }
    {
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.key_file = key.file.str();
        o.auth.username = "op";
        o.auth.password = "wrong";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.state, ConnState::Failed);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Refused);
        EXPECT_EQ(st.error, "authentication failed (password)");
        EXPECT_EQ(st.auth.tried, bit(kPassword) | bit(kKey));
        EXPECT_EQ(mock.connections.load(), 2);
        EXPECT_FALSE(st.have_hello);
    }
    {
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.key_file = key.file.str();
        o.auth.username = "op";
        o.auth.password = "wrong";
        o.auth.method = kPassword;  // only this one
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Refused);
        EXPECT_EQ(c.status().auth.tried, bit(kPassword));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_EQ(mock.connections.load(), 1);
    }
}

// The default key file (only with use_default_keys) is used automatically; refused and nothing else to try =
// Refused with `automatic`. Without use_default_keys it is not touched.
TEST(ConnectionAuth, TheDefaultKeyIsUsedOnlyWithUseDefaultKeysAndARefusalSaysAutomatic) {
    const ScopedConfigDir config;
    const svkt::auth::Key32 seed = svkt::test::test_seed(0x25);
    {
        const std::string text = svkt::test::openssh_key_file(seed);
        std::ofstream f(config.dir.path() / "svkt" / "id_ed25519", std::ios::binary);
        f.write(text.data(), std::streamsize(text.size()));
    }
    const KeyFile other(0x26, "test_auth_default_other");
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kKey};
    a.keys = {other.public_key};
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    {
        ConnectionOptions o = options_for(mock);
        o.auth.use_default_keys = true;
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Refused);
        EXPECT_TRUE(st.auth.automatic);
        EXPECT_EQ(st.auth.used, kKey);
        EXPECT_EQ(st.error, "authentication failed (key)");
    }
    ASSERT_EQ(mock.received().size(), 1u);
    svkt::auth::Key32 pk{};
    svkt::auth::ed25519_public_key(seed, pk);
    EXPECT_EQ(mock.received()[0].public_key, pk);
    {
        ConnectionOptions o = options_for(mock);  // (use_default_keys off: the library default)
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_EQ(mock.received().size(), 1u);
    }
}

// Password and token are not sent to a peer that is not a loopback address unless allowed. The mock listens on a
// non-loopback address of this host: on Windows that raises a firewall prompt for the test binary, so there it runs
// only with SVKT_TEST_NONLOOPBACK=1.
TEST(ConnectionAuth, PasswordAndTokenAreNotSentToANonLoopbackPeerUnlessAllowed) {
#ifdef _WIN32
    if (environment_utf8("SVKT_TEST_NONLOOPBACK") != "1")
        GTEST_SKIP() << "a non-loopback listener raises a firewall prompt on Windows (SVKT_TEST_NONLOOPBACK=1 runs it)";
#endif
    const std::string addr = non_loopback_address();
    if (addr.empty()) GTEST_SKIP() << "this machine has no non-loopback IPv4 address";
    const ScopedConfigDir config;
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken};
    a.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, a, addr);
    {
        ConnectionOptions o = options_for(mock, addr);
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_TRUE(st.auth.cleartext_blocked);
        EXPECT_EQ(st.error,
                  "not sending a token unencrypted to " + addr + ": use an ssh:// endpoint, or allow it explicitly");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_EQ(mock.auth_responses.load(), 0);
    }
    {
        ConnectionOptions o = options_for(mock, addr);
        o.auth.token = "tok";
        o.auth.allow_cleartext_network = true;
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
        EXPECT_FALSE(c.status().auth.cleartext_blocked);
    }
}

// The producer's answers: AuthFailed, AuthUnavailable, AuthRequired, Busy after the authentication, and a close
// without any answer.
TEST(ConnectionAuth, ProducerAnswersAreReportedByOutcomeAndText) {
    const ScopedConfigDir config;
    struct Case {
        uint32_t code;
        const char* text;
        AuthOutcome outcome;
        ConnState state;
        const char* error;
    };
    const Case cases[] = {
        {uint32_t(P::ErrorCode::AuthFailed), "authentication failed", AuthOutcome::Refused, ConnState::Failed,
         "authentication failed (token)"},
        {uint32_t(P::ErrorCode::AuthUnavailable), "too many failed authentication attempts; try again in a few seconds",
         AuthOutcome::Unavailable, ConnState::Failed,
         "producer could not check the credentials: too many failed authentication attempts; try again in a few "
         "seconds"},
        {uint32_t(P::ErrorCode::AuthRequired), "authentication timed out", AuthOutcome::Sent, ConnState::Closed,
         "producer requires authentication: authentication timed out"},
    };
    for (const Case& k : cases) {
        SCOPED_TRACE(k.error);
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        a.error_code = k.code;
        a.error_text = k.text;
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.auth.outcome, k.outcome);
        EXPECT_EQ(st.state, k.state);
        EXPECT_EQ(st.error, k.error);
    }
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        MockProducer mock(MockProducer::Mode::Busy, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().error, "producer busy: another consumer is connected");
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);  // (Busy comes only after accepted credentials)
    }
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        a.close_without_reply = true;
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().state, ConnState::Failed);
        EXPECT_EQ(c.status().error, "the connection was closed during authentication");
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Sent);
    }
}

// status() stays callable while the network thread waits for the producer's verdict (hang guard: no call takes
// 100 ms or more).
TEST(ConnectionAuth, StatusStaysCallableWhileTheVerdictIsDelayed) {
    const ScopedConfigDir config;
    const KeyFile key(0x27, "test_auth_status_key");
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kKey};
    a.keys = {key.public_key};
    a.verdict_delay_ms = 600;
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    ConnectionOptions o = options_for(mock);
    o.auth.key_file = key.file.str();
    Connection c(o);
    std::atomic<bool> done{false};
    std::atomic<int64_t> worst_ns{0};
    std::atomic<int> calls{0};
    std::thread poller([&] {
        while (!done) {
            const auto t0 = Clock::now();
            (void)c.status();
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
            if (ns > worst_ns) worst_ns = ns;
            ++calls;
        }
    });
    ASSERT_TRUE(c.start());
    const bool streamed = wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000);
    done = true;
    poller.join();
    ASSERT_TRUE(streamed);
    EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
    EXPECT_GT(calls.load(), 100);
    EXPECT_LT(worst_ns.load(), 100'000'000);
}

// Odd AuthRequests: split from the header across two TCP segments, sent twice, no method, only unknown ids,
// truncated, sent after Hello.
TEST(ConnectionAuth, OddAuthRequestsGiveASensibleStateAndNoCrash) {
    const ScopedConfigDir config;
    const auto run = [&](MockProducer::Auth a, MockProducer::Mode mode = MockProducer::Mode::Normal) {
        a.token = "tok";
        MockProducer mock(mode, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.token = "tok";
        Connection c(o);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(c.start()));
        SVKT_THROW_ON_FAILURE(
            EXPECT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000)));
        const ConnectionStatus st = c.status();
        c.stop(true);
        return st;
    };
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken};
    {
        MockProducer::Auth s = a;
        s.split_ms = 200;
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.state, ConnState::Streaming);
    }
    {
        MockProducer::Auth s = a;
        s.request_twice = true;  // the second is ignored (not the first message)
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.state, ConnState::Streaming);
    }
    {
        MockProducer::Auth s = a;
        s.methods = {};
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_EQ(st.error,
                  "the producer requires authentication (no method this consumer knows); no credentials for "
                  "it are set");
    }
    {
        MockProducer::Auth s = a;
        s.methods = {7, 200};
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_EQ(st.auth.offered, bit(7));
        EXPECT_EQ(st.state, ConnState::Failed);
    }
    {
        MockProducer::Auth s = a;
        s.raw_request = std::vector<uint8_t>(20, 0xAB);  // shorter than the nonce
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.state, ConnState::Failed);
        EXPECT_EQ(st.error, "malformed authentication request from the producer");
        EXPECT_EQ(st.auth.outcome, AuthOutcome::None);
    }
    {
        MockProducer::Auth s;
        s.request_after_hello = true;  // no authentication; an AuthRequest after Hello is ignored
        const ConnectionStatus st = run(s);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::None);
    }
}

// An explicit key file that does not load fails the connection with the loader's message (nothing is sent).
TEST(ConnectionAuth, AnExplicitKeyFileThatDoesNotLoadFailsWithTheLoadersMessage) {
    const ScopedConfigDir config;
    svkt::test::KeyFileSpec spec;
    spec.cipher = "aes256-ctr";
    spec.kdf = "bcrypt";
    const KeyFile key(0x28, "test_auth_encrypted_key", spec);
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken, kKey};
    a.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    ConnectionOptions o = options_for(mock);
    o.auth.key_file = key.file.str();
    o.auth.token = "tok";  // (an explicit key that fails is an error, not a reason to fall back)
    Connection c(o);
    ASSERT_TRUE(c.start());
    ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
    const ConnectionStatus st = c.status();
    EXPECT_EQ(st.state, ConnState::Failed);
    EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
    EXPECT_EQ(st.error.rfind("key file " + key.file.str() + " is protected by a passphrase", 0), 0u) << st.error;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(mock.auth_responses.load(), 0);
}

// Credentials beyond the protocol's limits or not valid UTF-8 are not sent.
TEST(ConnectionAuth, CredentialsBeyondTheLimitsOrNotUtf8AreNotSent) {
    const ScopedConfigDir config;
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kPassword, kToken};
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    struct Case {
        std::string user, password, token, error;
    };
    const Case cases[] = {
        {"", "", std::string(P::kMaxAuthTokenBytes + 1, 't'), "the token is longer than 4096 bytes: not sent"},
        {"", "", "a\xC0\x80", "the token is not valid UTF-8: not sent"},
        {std::string(P::kMaxAuthUserBytes + 1, 'u'), "pw", "", "the user name is longer than 256 bytes: not sent"},
        {"op", std::string(P::kMaxAuthPasswordBytes + 1, 'p'), "", "the password is longer than 1024 bytes: not sent"},
        {"op", std::string("p\0w", 3), "", "the password is not valid UTF-8: not sent"},
    };
    for (const Case& k : cases) {
        SCOPED_TRACE(k.error);
        ConnectionOptions o = options_for(mock);
        o.auth.username = k.user;
        o.auth.password = k.password;
        o.auth.token = k.token;
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().error, k.error);
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::NoCredentials);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(mock.auth_responses.load(), 0);
}

// A key file path that is not valid UTF-8 (a settings file saved in another encoding) fails the connection with a
// message; on Windows the C++ library throws converting such a path, which must not end the process from the network
// thread.
TEST(ConnectionAuth, AKeyFilePathThatIsNotUtf8FailsTheConnectionNotTheProcess) {
    const ScopedConfigDir config;
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken, kKey};
    a.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    ConnectionOptions o = options_for(mock);
    const std::string path = config.dir.str() + "/J\xF6rg\xFF/id_ed25519";
    o.auth.key_file = path;
    o.auth.token = "tok";
    Connection c(o);
    ASSERT_TRUE(c.start());
    ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
    const ConnectionStatus st = c.status();
    EXPECT_EQ(st.state, ConnState::Failed);
    EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
    EXPECT_TRUE(st.auth.credential_unusable);
#ifdef _WIN32
    EXPECT_EQ(st.error.rfind("key file " + path + " cannot be read", 0), 0u) << st.error;
#else
    EXPECT_EQ(st.error, "key file " + path + " does not exist");
#endif
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(mock.auth_responses.load(), 0);
}

// The verdict on an AuthResponse comes before Hello: an Error{AuthFailed} in the middle of a stream is only an error
// (no fallback connection that would mix a second stream into this one), and an Error that comes with the
// AuthRequest (the producer's authentication timeout, read late after a pause of the consumer) is not answered.
TEST(ConnectionAuth, AuthErrorsCountOnlyBeforeHelloAndAnAuthRequestWithAnErrorIsNotAnswered) {
    const ScopedConfigDir config;
    const KeyFile key(0x2B, "test_auth_after_hello_key");
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kKey, kToken};
        a.keys = {key.public_key};
        a.token = "tok";
        a.error_after_hello = uint32_t(P::ErrorCode::AuthFailed);
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.key_file = key.file.str();
        o.auth.token = "tok";  // (a method left to fall back to)
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
        ASSERT_TRUE(wait_for([&] { return !c.status().error.empty(); }, 3000));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const ConnectionStatus st = c.status();
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.auth.used, kKey);
        EXPECT_EQ(st.error, "authentication failed: authentication failed");
        EXPECT_EQ(mock.connections.load(), 1);
        EXPECT_EQ(mock.received().size(), 1u);
    }
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        a.error_with_request = uint32_t(P::ErrorCode::AuthRequired);
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));  // (the mock waits 300 ms for a response)
        const ConnectionStatus st = c.status();
        EXPECT_EQ(mock.auth_responses.load(), 0);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::None);
        EXPECT_EQ(st.auth.tried, 0u);
        EXPECT_EQ(st.error.rfind("producer requires authentication: authentication timed out", 0), 0u) << st.error;
    }
}

// The outcome is per connection: a fallback connection that gets Hello without being asked (another producer took
// the port, or it stopped asking) is not "authenticated" by the response sent on the connection before.
TEST(ConnectionAuth, AFallbackConnectionThatIsNotAskedIsNotReportedAsAuthenticated) {
    const ScopedConfigDir config;
    const KeyFile key(0x2C, "test_auth_not_asked_key");
    const KeyFile other(0x2D, "test_auth_not_asked_other");
    MockProducer::Auth a;
    a.require = true;
    a.require_connections = 1;
    a.methods = {kKey, kToken};
    a.keys = {other.public_key};  // our key is refused: the fallback connection is not asked
    a.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    ConnectionOptions o = options_for(mock);
    o.auth.key_file = key.file.str();
    o.auth.token = "tok";
    Connection c(o);
    ASSERT_TRUE(c.start());
    ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
    const ConnectionStatus st = c.status();
    SCOPED_TRACE(st.error);
    EXPECT_EQ(st.state, ConnState::Streaming);
    EXPECT_EQ(mock.connections.load(), 2);
    EXPECT_EQ(st.auth.outcome, AuthOutcome::None);
    EXPECT_EQ(st.auth.tried, bit(kKey));
    for (const std::string& l : c.take_log()) EXPECT_EQ(l.find("authenticated ("), std::string::npos) << l;
}

// Password and token are wiped from the Connection when its session ends (a viewer keeps ended sessions' Connections),
// also when it never connected.
TEST(ConnectionAuth, PasswordAndTokenAreWipedWhenTheSessionEnds) {
    const ScopedConfigDir config;
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken};
    a.token = "tok";
    {
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o = options_for(mock);
        o.auth.username = "op";
        o.auth.password = "pw";
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 5000));
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
        c.stop(true);  // (joins the network thread)
        EXPECT_TRUE(c.options().auth.password.empty());
        EXPECT_TRUE(c.options().auth.token.empty());
        EXPECT_EQ(c.options().auth.username, "op");
    }
    {
        uint16_t closed_port = 0;
        {
            MockProducer gone(MockProducer::Mode::Normal, 0, a);  // (a port that was free a moment ago)
            closed_port = gone.port;
        }
        ConnectionOptions o;
        o.port = closed_port;
        o.connect_timeout_ms = 500;
        o.auth.password = "pw";
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return ended(c.status()); }, 5000));
        c.stop(false);
        EXPECT_TRUE(c.options().auth.password.empty());
        EXPECT_TRUE(c.options().auth.token.empty());
    }
}

// The owner of a tunnel's local end: a TCP connection's other end on this machine is found to be this user's (the
// check that keeps passwords and tokens from a port another user took during the ssh login).
TEST(ConnectionAuth, TheOwnerOfALocalPeerIsFoundOut) {
    net_init();
    const net::socket_t l = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    ASSERT_EQ(::bind(l, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    ASSERT_EQ(::listen(l, 1), 0);
    socklen_t len = sizeof(sa);
    ASSERT_EQ(getsockname(l, reinterpret_cast<sockaddr*>(&sa), &len), 0);
    const net::socket_t c = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_EQ(::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    // Accepted first, as ssh has done before the producer's AuthRequest comes through it (a connection still in the
    // accept queue has no owner yet on Linux).
    const net::socket_t a = ::accept(l, nullptr, nullptr);
    ASSERT_NE(a, net::kInvalid);
    const net::PeerOwner owner = net::local_peer_owner(c);
#if defined(_WIN32) || defined(__linux__)
    EXPECT_EQ(owner, net::PeerOwner::Own);
#else
    EXPECT_EQ(owner, net::PeerOwner::Unknown);
#endif
    net::close_socket(a);
    net::close_socket(c);
    net::close_socket(l);
#ifdef _WIN32
    EXPECT_TRUE(net::process_of_this_user(current_pid()));
    EXPECT_FALSE(net::process_of_this_user(4));  // (the System process)
#endif
}

// The rows of /proc/net/tcp and tcp6 (Linux): matched by local and remote port, the uid column read.
TEST(ConnectionAuth, ProcNetTcpRowsGiveTheUidOfAConnectionsEnd) {
    const std::string table =
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   0: 0100007F:1F90 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1001        0 11111 1 0\n"
        "   1: 0100007F:1F90 0100007F:C350 01 00000000:00000000 00:00000000 00000000  1001        0 22222 1 0\n"
        "   2: 0100007F:C350 0100007F:1F90 01 00000000:00000000 00:00000000 00000000  1000        0 33333 1 0\n"
        "   3: 0000000000000000FFFF00000100007F:ABCD 0000000000000000FFFF00000100007F:1234 01 00000000:00000000 "
        "00:00000000 00000000     0        0 44444 1 0\n";
    uint32_t uid = 99;
    ASSERT_EQ(net::proc_net_tcp_row(table, 0x1F90, 0xC350, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 1001u);
    ASSERT_EQ(net::proc_net_tcp_row(table, 0xC350, 0x1F90, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 1000u);
    ASSERT_EQ(net::proc_net_tcp_row(table, 0xABCD, 0x1234, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 0u);
    EXPECT_EQ(net::proc_net_tcp_row(table, 0x1F90, 0x1234, uid), net::TcpRow::None);
    EXPECT_EQ(net::proc_net_tcp_row("", 1, 2, uid), net::TcpRow::None);
    EXPECT_EQ(net::proc_net_tcp_row("garbage\n0: x:y z:w\n", 1, 2, uid), net::TcpRow::None);
    // A row cut off before its inode column, or with a uid that is not a number, is not used.
    EXPECT_EQ(net::proc_net_tcp_row("   1: 0100007F:1F90 0100007F:C350 01 00000000:00000000 00:00000000 00000000  "
                                    "1001        0\n",
                                    0x1F90, 0xC350, uid),
              net::TcpRow::None);
    EXPECT_EQ(net::proc_net_tcp_row("   1: 0100007F:1F90 0100007F:C350 01 00000000:00000000 00:00000000 00000000  "
                                    "x1001        0 22222 1 0\n",
                                    0x1F90, 0xC350, uid),
              net::TcpRow::None);
}

// A connection still in its listener's accept queue has inode 0 (and, before Linux 6.17, uid 0 instead of its
// user's): NotAccepted, whatever its uid column says. Once accepted the row has an inode and its user's uid; a row
// with an inode wins over one without (e.g. one of an earlier connection that is closing).
TEST(ConnectionAuth, ProcNetTcpRowNotAcceptedYetHasNoOwner) {
    // Captured on Linux 6.18 (WSL2), uid 1000: a listener on port E64D, a connection from 8B4A not accepted yet (row
    // 7), then accepted.
    const std::string header =
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode"
        "                                                     \n";
    const std::string queued =
        header +
        "   1: 0100007F:E64D 00000000:0000 0A 00000000:00000001 00:00000000 00000000  1000        0 12817710 2 "
        "0000000000000000 100 0 0 10 0                  \n"
        "   6: 0100007F:8B4A 0100007F:E64D 01 00000000:00000000 00:00000000 00000000  1000        0 12817711 2 "
        "0000000000000000 20 0 0 10 -1                  \n"
        "   7: 0100007F:E64D 0100007F:8B4A 01 00000000:00000000 00:00000000 00000000  1000        0 0 1 "
        "0000000000000000 20 0 0 10 -1                         \n";
    const std::string accepted =
        header +
        "   1: 0100007F:E64D 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 12817710 1 "
        "0000000000000000 100 0 0 10 0                  \n"
        "   6: 0100007F:8B4A 0100007F:E64D 01 00000000:00000000 00:00000000 00000000  1000        0 12817711 2 "
        "0000000000000000 20 0 0 10 -1                  \n"
        "   7: 0100007F:E64D 0100007F:8B4A 01 00000000:00000000 00:00000000 00000000  1000        0 12817713 1 "
        "0000000000000000 20 0 0 10 -1                         \n";
    uint32_t uid = 99;
    EXPECT_EQ(net::proc_net_tcp_row(queued, 0xE64D, 0x8B4A, uid), net::TcpRow::NotAccepted);
    EXPECT_EQ(uid, 99u);  // (untouched)
    ASSERT_EQ(net::proc_net_tcp_row(queued, 0x8B4A, 0xE64D, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 1000u);
    uid = 99;
    ASSERT_EQ(net::proc_net_tcp_row(accepted, 0xE64D, 0x8B4A, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 1000u);
    // The same row as kernels before 6.17 print it (uid 0): still NotAccepted, never "root's".
    std::string old_kernel = queued;
    const size_t row7 = old_kernel.find("   7: ");
    old_kernel.replace(old_kernel.find("  1000        0 0 1", row7), 19, "     0        0 0 1");
    EXPECT_EQ(net::proc_net_tcp_row(old_kernel, 0xE64D, 0x8B4A, uid), net::TcpRow::NotAccepted);
    // A closing row without an inode before the live one: the live one decides.
    const std::string closing =
        header +
        "   0: 0100007F:E64D 0100007F:8B4A 06 00000000:00000000 03:00001770 00000000     0        0 0 3 "
        "0000000000000000\n" +
        accepted.substr(header.size());
    uid = 99;
    ASSERT_EQ(net::proc_net_tcp_row(closing, 0xE64D, 0x8B4A, uid), net::TcpRow::Found);
    EXPECT_EQ(uid, 1000u);
}

#ifdef SVKT_FAKE_SSH_PATH
// Through an ssh tunnel (the stand-in ssh): a token, and a fallback whose second connection goes through the same
// tunnel.
TEST(ConnectionAuth, ThroughAnSshTunnelATokenAndAFallbackReconnect) {
    const ScopedConfigDir config;
    const KeyFile key(0x29, "test_auth_ssh_key");
    const KeyFile other(0x2A, "test_auth_ssh_other");
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o;
        ASSERT_TRUE(parse_endpoint("ssh://op@line3:" + std::to_string(mock.port), o));
        o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
        o.auth.token = "tok";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 15000));
        SCOPED_TRACE(c.status().error);
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(c.status().state, ConnState::Streaming);
    }
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kPassword, kKey};
        a.user = "op";
        a.password = "pw";
        a.keys = {other.public_key};
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        ConnectionOptions o;
        ASSERT_TRUE(parse_endpoint("ssh://op@line3:" + std::to_string(mock.port), o));
        o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
        o.auth.key_file = key.file.str();
        o.auth.username = "op";
        o.auth.password = "pw";
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 15000));
        SCOPED_TRACE(c.status().error);
        EXPECT_EQ(c.status().auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(c.status().auth.used, kPassword);
        EXPECT_EQ(mock.connections.load(), 2);
        size_t tunnels = 0;
        for (const std::string& l : c.take_log()) tunnels += l.find("ssh tunnel starting") != std::string::npos;
        EXPECT_EQ(tunnels, 1u);  // one ssh for both connections
    }
}

namespace {
// Who serves the tunnel's local port, as net::local_peer_owner tells, for the scope (net::peer_owner_hook), and how
// often it was asked.
std::atomic<net::PeerOwner> g_tunnel_owner{net::PeerOwner::Own};
std::atomic<int> g_owner_lookups{0};
struct ScopedTunnelOwner {
    explicit ScopedTunnelOwner(net::PeerOwner o) {
        g_tunnel_owner = o;
        g_owner_lookups = 0;
        net::peer_owner_hook.store([](net::socket_t) {
            ++g_owner_lookups;
            return g_tunnel_owner.load();
        });
    }
    ~ScopedTunnelOwner() { net::peer_owner_hook.store(nullptr); }
    ScopedTunnelOwner(const ScopedTunnelOwner&) = delete;
    ScopedTunnelOwner& operator=(const ScopedTunnelOwner&) = delete;
};

// Through the stand-in ssh to the mock, with a token and the options `change` sets; waits for the end of the history
// or of the session.
template <class Change>
ConnectionStatus through_tunnel(MockProducer& mock, Change change) {
    ConnectionOptions o;
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(parse_endpoint("ssh://op@line3:" + std::to_string(mock.port), o)));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    o.auth.token = "tok";
    change(o);
    Connection c(o);
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(c.start()));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(wait_for([&] { return c.status().history_done || ended(c.status()); }, 15000)));
    return c.status();
}
}  // namespace

// A tunnel whose local port's owner cannot be found out counts as a network peer: no password or token goes through
// it unless allowed explicitly (then it does).
TEST(ConnectionAuth, ThroughAnSshTunnelThatCannotBeCheckedATokenGoesOnlyWhenAllowed) {
    const ScopedConfigDir config;
    const ScopedTunnelOwner owner(net::PeerOwner::Unknown);
    MockProducer::Auth a;
    a.require = true;
    a.methods = {kToken};
    a.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, a);
    {
        const ConnectionStatus st = through_tunnel(mock, [](ConnectionOptions&) {});
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Failed);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_TRUE(st.auth.cleartext_blocked);
        EXPECT_NE(st.error.find("cannot be checked"), std::string::npos);
        EXPECT_EQ(mock.auth_responses.load(), 0);
        EXPECT_EQ(g_owner_lookups.load(), 1);
    }
    {
        const ConnectionStatus st =
            through_tunnel(mock, [](ConnectionOptions& o) { o.auth.allow_cleartext_network = true; });
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.auth.used, kToken);
        EXPECT_EQ(mock.auth_responses.load(), 1);
    }
}

// A tunnel whose local port another user's process serves: a token fails the connection before it is sent; a key
// (not a secret the peer learns) is used without the check, and so is a producer that asks for nothing.
TEST(ConnectionAuth, ThroughAnSshTunnelServedByAnotherUserNoTokenGoesAKeyAndNoAuthenticationNeedNoCheck) {
    const ScopedConfigDir config;
    const ScopedTunnelOwner owner(net::PeerOwner::Other);
    {
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken};
        a.token = "tok";
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        const ConnectionStatus st = through_tunnel(mock, [](ConnectionOptions&) {});
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Failed);
        EXPECT_NE(st.error.find("is answered by a process of another user, not by ssh"), std::string::npos);
        EXPECT_EQ(mock.auth_responses.load(), 0);
        EXPECT_EQ(g_owner_lookups.load(), 1);
    }
    {
        const KeyFile key(0x2B, "test_auth_ssh_other_user_key");
        MockProducer::Auth a;
        a.require = true;
        a.methods = {kToken, kKey};
        a.token = "tok";
        a.keys = {key.public_key};
        MockProducer mock(MockProducer::Mode::Normal, 0, a);
        g_owner_lookups = 0;
        const ConnectionStatus st =
            through_tunnel(mock, [&](ConnectionOptions& o) { o.auth.key_file = key.file.str(); });
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_EQ(st.auth.outcome, AuthOutcome::Accepted);
        EXPECT_EQ(st.auth.used, kKey);
        EXPECT_EQ(g_owner_lookups.load(), 0);
    }
    {
        MockProducer mock(MockProducer::Mode::Normal);
        g_owner_lookups = 0;
        const ConnectionStatus st = through_tunnel(mock, [](ConnectionOptions&) {});
        SCOPED_TRACE(st.error);
        EXPECT_EQ(st.state, ConnState::Streaming);
        EXPECT_TRUE(st.have_hello);
        EXPECT_EQ(mock.auth_responses.load(), 0);
        EXPECT_EQ(g_owner_lookups.load(), 0);
    }
}
#endif
