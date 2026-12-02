// Authentication callbacks of the C++ producer (PROTOCOL 3.3, design 5.1 / 5.8 / 7.2): password_check and
// token_check run on the library thread "svkt-auth", one at a time, may block without stalling the stream, an
// exception is a refusal, a verdict that comes after the deadline is dropped, and the jobs of connections that went
// away are cancelled before the call.
#include "svkt_gtest.hpp"

#include "platform.hpp"
#include "server.hpp"
#include "svkt_test_consumer.hpp"
#include "test_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace svkt_test;
namespace sd = svkt::detail;

namespace {

using Clock = std::chrono::steady_clock;

// What the callbacks saw, and how they behave (set by the tests).
struct Calls {
    std::mutex mu;
    std::vector<std::string> users, passwords, tokens;
    std::vector<std::string> thread_names;
    std::vector<uint64_t> thread_ids;
};
Calls& calls() {
    static Calls c;
    return c;
}
std::atomic<uint64_t> g_calls{0};
std::atomic<uint32_t> g_sleep_ms{0};
std::atomic<bool> g_throw{false};

void record_call(const std::string* user, const std::string* password, const std::string* token) {
    char name[64] = {};
    sd::os::current_thread_name(name, sizeof name);
    std::lock_guard<std::mutex> lk(calls().mu);
    if (user) calls().users.push_back(*user);
    if (password) calls().passwords.push_back(*password);
    if (token) calls().tokens.push_back(*token);
    calls().thread_names.emplace_back(name);
    calls().thread_ids.push_back(sd::os::thread_id());
}

void behave() {
    g_calls.fetch_add(1);
    if (const uint32_t ms = g_sleep_ms.load()) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    if (g_throw.load()) throw std::runtime_error("callback failed");
}

constexpr const char* kUser = "us\xC3\xA9r";           // "usér"
constexpr const char* kPassword = "p\xC3\xA4ss w0rd";  // "päss w0rd"
constexpr const char* kToken = "tk-\xE2\x82\xAC-1";    // "tk-€-1"

sd::ServerTestHooks base_hooks() {
    sd::ServerTestHooks h;
    h.heartbeat_timeout_ms = 1500;
    h.replace_silence_ms = 700;
    h.send_deadline_ms = 4000;
    h.auth_budget = 1000000;
    h.auth_refill_ms = 1;
    return h;
}

struct Env {
    uint16_t port = 0;
    bool ok = false;
    uint64_t test_thread = 0;
};

Env& env() {
    static Env e = [] {
        Env r;
        r.test_thread = sd::os::thread_id();
        sd::server_set_test_hooks(base_hooks());
        svkt::Config c = test_config();
        c.process_name = "svkt_auth_callback_test";
        c.enable_server = true;
        c.bind_address = "127.0.0.1";
        c.port = 0;
        c.max_consumers = 4;
        c.tiers = {{4ull << 20, svkt::Level::Detail}};
        c.max_threads = 64;
        c.auth.password_check = [](std::string_view user, std::string_view password) {
            const std::string u(user), p(password);
            record_call(&u, &p, nullptr);
            behave();
            return u == kUser && p == kPassword;
        };
        c.auth.token_check = [](std::string_view token) {
            const std::string t(token);
            record_call(nullptr, nullptr, &t);
            behave();
            return t == kToken;
        };
        r.ok = svkt::init(c);
        r.port = svkt::stats().port;
        return r;
    }();
    return e;
}

sd::ServerDetails details() { return sd::server_details(); }

void start(Consumer& c) {
    c.ping_before_hello = false;
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.connect(env().port)));
    SVKT_THROW_ON_FAILURE(ASSERT_TRUE(c.expect_auth_request()));
}

bool streamed(Consumer& c, int ms = 15000) {
    return c.pump_until([](const File& f) { return f.history_end; }, ms);
}

void expect_only_error(Consumer& c, proto::ErrorCode code, const std::string& text, int ms = 5000) {
    c.pump_for(ms);
    EXPECT_TRUE(c.closed());
    EXPECT_FALSE(c.f.has_hello);
    SVKT_THROW_ON_FAILURE(ASSERT_EQ(c.f.error_msgs.size(), 1u));
    EXPECT_EQ(c.f.error_msgs[0].code, static_cast<uint32_t>(code));
    EXPECT_EQ(c.f.error_msgs[0].message, text);
}

class AuthCallback : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(env().ok);
        ASSERT_NE(env().port, 0);
        g_sleep_ms = 0;
        g_throw = false;
        sd::server_set_test_hooks(base_hooks());
        // the worker is idle once a login went through it (an earlier test may have left a slow call behind)
        Consumer barrier;
        start(barrier);
        ASSERT_TRUE(barrier.send_auth_token(kToken));
        ASSERT_TRUE(streamed(barrier));
        barrier.bye();
        for (int i = 0; i < 300 && (details().consumers || details().pending); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        {
            std::lock_guard<std::mutex> lk(calls().mu);
            calls().users.clear();
            calls().passwords.clear();
            calls().tokens.clear();
            calls().thread_names.clear();
            calls().thread_ids.clear();
        }
        calls0 = g_calls.load();
        d0 = details();
    }
    void TearDown() override {
        g_sleep_ms = 0;
        g_throw = false;
        sd::server_set_test_hooks(base_hooks());
    }
    uint64_t calls0 = 0;
    sd::ServerDetails d0;
};

}  // namespace

// The callback gets exactly what was sent, on the thread "svkt-auth" (not the test's, not the server's).
TEST_F(AuthCallback, ArgumentsAndThread) {
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_password(kUser, kPassword));
        EXPECT_TRUE(streamed(c));
        c.bye();
    }
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_password("", "x"));  // an empty user name reaches the callback
        expect_only_error(c, proto::ErrorCode::AuthFailed, "authentication failed");
    }
    {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_token(kToken));
        EXPECT_TRUE(streamed(c));
        c.bye();
    }
    std::lock_guard<std::mutex> lk(calls().mu);
    EXPECT_EQ(calls().users, (std::vector<std::string>{kUser, ""}));
    EXPECT_EQ(calls().passwords, (std::vector<std::string>{kPassword, "x"}));
    EXPECT_EQ(calls().tokens, (std::vector<std::string>{kToken}));
    ASSERT_EQ(calls().thread_names.size(), 3u);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(calls().thread_names[i], "svkt-auth");
        EXPECT_NE(calls().thread_ids[i], env().test_thread);
    }
    EXPECT_EQ(calls().thread_ids[0], calls().thread_ids[2]);  // one worker thread
}

// Empty passwords and tokens are refused without a call.
TEST_F(AuthCallback, EmptySecretsNeverReachTheCallback) {
    for (int i = 0; i < 2; ++i) {
        Consumer c;
        start(c);
        ASSERT_TRUE(i == 0 ? c.send_auth_password(kUser, "") : c.send_auth_token(""));
        expect_only_error(c, proto::ErrorCode::AuthFailed, "authentication failed");
    }
    EXPECT_EQ(g_calls.load(), calls0);
    EXPECT_EQ(details().auth_failed, d0.auth_failed + 2);
}

// The texts of the Error answers are the Python producer's (python/svkt/_auth.py), word for word; the methods in the
// "too old" text are the offered ones only (here no key), ascending.
TEST_F(AuthCallback, ErrorTextsWithTwoMethods) {
    {
        Consumer c;  // a consumer before revision 4: pings right after its header
        ASSERT_TRUE(c.connect(env().port));
        ASSERT_TRUE(c.ping(1));
        expect_only_error(c, proto::ErrorCode::AuthRequired,
                          "authentication required (password, token): this consumer is too old to authenticate "
                          "(needs protocol revision 4); update svkt / svkt_viewer");
    }
    {
        Consumer c;  // a method that is not offered
        start(c);
        ASSERT_TRUE(c.send_auth_key(svkt::auth::Key32{}));
        expect_only_error(c, proto::ErrorCode::AuthFailed, "authentication failed");
    }
    {
        sd::ServerTestHooks h = base_hooks();
        h.auth_timeout_ms = 500;
        sd::server_set_test_hooks(h);
        Consumer c;  // header only, then silence
        start(c);
        expect_only_error(c, proto::ErrorCode::AuthRequired, "authentication timed out");
    }
    {
        sd::ServerTestHooks h = base_hooks();
        h.auth_budget = 1;
        h.auth_refill_ms = 60000;
        sd::server_set_test_hooks(h);
        Consumer first;
        start(first);
        ASSERT_TRUE(first.send_auth_token("wrong"));
        expect_only_error(first, proto::ErrorCode::AuthFailed, "authentication failed");
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_token(kToken));
        expect_only_error(c, proto::ErrorCode::AuthUnavailable,
                          "too many failed authentication attempts; try again in a few seconds");
    }
    // ("the credentials could not be checked in time": CallbackOutlastingTheDeadline)
}

// A throwing callback is a refusal; the server keeps running.
TEST_F(AuthCallback, ThrowingCallbackRefuses) {
    g_throw = true;
    for (int i = 0; i < 2; ++i) {
        Consumer c;
        start(c);
        ASSERT_TRUE(i == 0 ? c.send_auth_password(kUser, kPassword) : c.send_auth_token(kToken));
        expect_only_error(c, proto::ErrorCode::AuthFailed, "authentication failed");
    }
    EXPECT_EQ(details().auth_callback_exceptions, d0.auth_callback_exceptions + 2);
    EXPECT_EQ(details().auth_failed, d0.auth_failed + 2);
    EXPECT_EQ(svkt::stats().auth_failures, d0.auth_failed + 2);  // (this process's only server)
    g_throw = false;
    Consumer c;
    start(c);
    ASSERT_TRUE(c.send_auth_token(kToken));
    EXPECT_TRUE(streamed(c));
    c.bye();
}

// A slow callback (1.5 s) does not stall a consumer that is already streaming, and a login queued behind it
// succeeds afterwards.
TEST_F(AuthCallback, SlowCallbackDoesNotStallStreaming) {
    Consumer a;
    start(a);
    ASSERT_TRUE(a.send_auth_token(kToken));
    ASSERT_TRUE(streamed(a));
    std::atomic<bool> stop{false};
    std::thread app([&] {
        while (!stop.load()) {
            SVKT_INSTANT("callback_live");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    a.pump_for(300);
    g_sleep_ms = 1500;
    Consumer slow, behind;
    start(slow);
    start(behind);
    ASSERT_TRUE(slow.send_auth_password(kUser, kPassword));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the worker took the slow one
    g_sleep_ms = 0;
    ASSERT_TRUE(behind.send_auth_token(kToken));
    // while the callback sleeps, a keeps receiving (ClockSync every 100 ms, live events, Pongs)
    const size_t pongs0 = a.f.pongs.size();
    const size_t events0 = a.f.instants.size();
    auto last = Clock::now();
    auto max_gap = Clock::duration::zero();
    const auto until = Clock::now() + std::chrono::milliseconds(1400);
    while (Clock::now() < until) {
        const uint64_t before = a.bytes_received;
        a.pump_for(10);
        const auto now = Clock::now();
        if (a.bytes_received != before) {
            max_gap = std::max(max_gap, now - last);
            last = now;
        }
    }
    stop = true;
    app.join();
    EXPECT_LT(max_gap, std::chrono::milliseconds(200)) << "a consumer's stream stalled during a slow callback";
    EXPECT_GE(a.f.pongs.size(), pongs0 + 3);
    EXPECT_GT(a.f.instants.size(), events0);
    EXPECT_FALSE(slow.f.has_hello);  // still being checked
    // both logins succeed after it
    EXPECT_TRUE(streamed(slow));
    EXPECT_TRUE(streamed(behind));
    a.bye();
    slow.bye();
    behind.bye();
}

// A callback that outlasts the deadline: AuthUnavailable at the deadline; the late verdict changes nothing.
TEST_F(AuthCallback, CallbackOutlastingTheDeadline) {
    sd::ServerTestHooks h = base_hooks();
    h.auth_timeout_ms = 600;
    sd::server_set_test_hooks(h);
    g_sleep_ms = 2000;
    Consumer c;
    start(c);
    ASSERT_TRUE(c.send_auth_password(kUser, kPassword));  // correct, but too late
    const auto t0 = Clock::now();
    expect_only_error(c, proto::ErrorCode::AuthUnavailable, "the credentials could not be checked in time");
    EXPECT_LT(Clock::now() - t0, std::chrono::milliseconds(1800));
    EXPECT_EQ(details().auth_timeouts, d0.auth_timeouts + 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));  // the call returns "yes" meanwhile
    EXPECT_EQ(details().auth_ok, d0.auth_ok);
    EXPECT_EQ(details().consumers, 0u);
}

// Jobs of connections that went away are cancelled before the call: 10 attempts that close at once while the
// callback sleeps 2 s run it at most twice; a correct login afterwards succeeds.
TEST_F(AuthCallback, JobsOfClosedConnectionsAreCancelled) {
    g_sleep_ms = 2000;
    for (int i = 0; i < 10; ++i) {
        Consumer c;
        start(c);
        ASSERT_TRUE(c.send_auth_password(kUser, "wrong " + std::to_string(i)));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));  // queued before the connection closes
        c.disconnect();
    }
    for (int i = 0; i < 300 && details().pending > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(details().pending, 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
    g_sleep_ms = 0;
    EXPECT_LE(g_calls.load() - calls0, 2u);
    const sd::ServerDetails d = details();
    EXPECT_GE(d.auth_jobs_cancelled, d0.auth_jobs_cancelled + 8);
    EXPECT_LE(d.auth_queue_max, 8u);
    Consumer c;
    start(c);
    ASSERT_TRUE(c.send_auth_password(kUser, kPassword));
    EXPECT_TRUE(streamed(c));
    c.bye();
}
