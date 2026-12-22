// Streaming server tests (DESIGN 1.7, PROTOCOL 3/4/6/7): an in-process producer on
// 127.0.0.1:<ephemeral> and test consumers (svkt_test_consumer.hpp) that decode every message.
// Timeouts are shortened through server_set_test_hooks(); discovery uses a temporary registry
// directory and loopback-only multicast.
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "discovery.hpp"
#include "fsutil.hpp"
#include "json_check.hpp"
#include "platform.hpp"
#include "save.hpp"
#include "server.hpp"
#include "snapshot.hpp"
#include "streamer.hpp"
#include "svkt_test_consumer.hpp"
#include "test_common.hpp"

#include <svkt/coro.hpp>
#include <svkt/svkt_c.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <locale.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <locale.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace svkt_test;
namespace fs = std::filesystem;
namespace sd = svkt::detail;

namespace {

struct Env {
    std::string dir, save_dir, reg_dir;
    uint16_t port = 0;
    bool ok = false;
};

sd::ServerTestHooks test_hooks() {
    sd::ServerTestHooks h;
    h.heartbeat_timeout_ms = 1500;
    h.replace_silence_ms = 700;
    h.send_deadline_ms = 4000;
    h.save_min_interval_ms = 1000;
    return h;
}

Env& env() {
    static Env e = [] {
        Env r;
        r.dir = temp_path("server");
        r.save_dir = (fs::path(r.dir) / "saves").string();
        r.reg_dir = (fs::path(r.dir) / "registry").string();
        fs::create_directories(r.dir);
        sd::set_discovery_overrides(r.reg_dir, true);
        sd::server_set_test_hooks(test_hooks());
        svkt::Config c = test_config();
        c.process_name = "svkt_server_test";
        c.enable_server = true;
        c.enable_discovery = true;
        c.discovery_multicast = true;  // off by default; restricted to loopback by the bind address
        c.bind_address = "127.0.0.1";
        c.port = 0;
        c.tiers = {
            {4ull << 20, svkt::Level::Detail}, {2ull << 20, svkt::Level::Normal}, {1ull << 20, svkt::Level::Important}};
        c.max_threads = 64;
        c.max_fibers = 256;
        c.save_directory = r.save_dir;
        c.save_max_files = 3;
        r.ok = svkt::init(c);
        r.port = svkt::stats().port;
        return r;
    }();
    return e;
}

using Clock = std::chrono::steady_clock;

uint64_t track_by_name(const File& f, const std::string& name) {
    for (const auto& kv : f.tracks)
        if (kv.second.name == name) return kv.first;
    return 0;
}

size_t count_zones(const File& f, const std::string& name) {
    size_t n = 0;
    for (const auto& z : f.zones)
        if (f.name_of(z) == name) ++n;
    return n;
}
size_t count_instants(const File& f, const std::string& name) {
    size_t n = 0;
    for (const auto& z : f.instants)
        if (f.name_of(z) == name) ++n;
    return n;
}

// After a test case's shutdown(): init() again (it keeps the first config; the server listens on a new port),
// so the test cases after it find the library as env() left it.
void reinit_after_shutdown() {
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(svkt::init(svkt::Config{})));
    env().port = svkt::stats().port;
    SVKT_THROW_ON_FAILURE(EXPECT_NE(env().port, 0));
}

bool connect_history(Consumer& c) {
    if (!c.connect(env().port)) return false;
    return c.pump_until([](const File& f) { return f.history_end; }, 20000);
}

// Several consumers at once: each must keep reading and pinging (the test heartbeat timeout is 1.5 s), so they
// are pumped round-robin in short slices.
void pump_round(std::initializer_list<Consumer*> cs, int ms) {
    for (Consumer* c : cs)
        if (!c->closed()) c->pump_for(ms);
}
template <class Pred>
bool pump_all_until(std::initializer_list<Consumer*> cs, Pred&& done, int timeout_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > end) return false;
        pump_round(cs, 10);
    }
    return true;
}
// Connects `fresh` (all at once: their handshakes may share a server pass) while `others` keep streaming.
bool connect_history_all(std::initializer_list<Consumer*> fresh, std::initializer_list<Consumer*> others = {}) {
    for (Consumer* c : fresh)
        if (!c->connect(env().port)) return false;
    return pump_all_until(
        others,
        [&] {
            bool all = true;
            for (Consumer* c : fresh) {
                if (!c->f.history_end && !c->closed()) c->pump_for(10);
                all = all && c->f.history_end;
            }
            return all;
        },
        20000);
}

void wait_disconnected() {
    for (int i = 0; i < 300 && svkt::stats().client_connected; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void check_clean(const File& f) {
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_EQ(f.undefined_refs, 0);
    EXPECT_EQ(f.thread_data_after_end, 0);  // a thread's TrackEnd follows its records (PROTOCOL 4)
}

std::vector<uint8_t> read_all(const std::string& p) { return read_file(p); }

// Switches the calling thread (only) to a comma-decimal LC_NUMERIC locale, as an application calling
// setlocale(LC_ALL, "") on a German system has. ok() is false when no such locale is installed.
class CommaDecimalLocale {
public:
    CommaDecimalLocale() {
#if defined(_WIN32)
        prev_ = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
        for (const char* n : {"de-DE", "German_Germany.1252", "nl-NL", "fr-FR"})
            if (std::setlocale(LC_NUMERIC, n)) {
                ok_ = true;
                break;
            }
#else
        for (const char* n : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "nl_NL.UTF-8", "fr_FR.UTF-8", "ru_RU.UTF-8"}) {
            loc_ = newlocale(LC_NUMERIC_MASK, n, nullptr);
            if (loc_) {
                old_ = uselocale(loc_);
                ok_ = true;
                break;
            }
        }
#endif
        if (ok_) {
            char b[16];
            std::snprintf(b, sizeof b, "%.1f", 1.5);
            ok_ = std::strcmp(b, "1,5") == 0;
        }
    }
    ~CommaDecimalLocale() {
#if defined(_WIN32)
        std::setlocale(LC_NUMERIC, "C");
        _configthreadlocale(prev_);
#else
        if (loc_) {
            uselocale(old_);
            freelocale(loc_);
        }
#endif
    }
    CommaDecimalLocale(const CommaDecimalLocale&) = delete;
    CommaDecimalLocale& operator=(const CommaDecimalLocale&) = delete;
    bool ok() const { return ok_; }

private:
    bool ok_ = false;
#if defined(_WIN32)
    int prev_ = 0;
#else
    locale_t loc_ = nullptr;
    locale_t old_ = nullptr;
#endif
};

}  // namespace

// save request helpers: tag sanitising and file names
TEST(Server, SaveRequestHelpersTagSanitisingAndFileNames) {
    EXPECT_EQ(sd::sanitize_save_tag("ok-tag_1"), "ok-tag_1");
    EXPECT_EQ(sd::sanitize_save_tag("a b/../c\\d:e"), "a_b____c_d_e");
    EXPECT_EQ(sd::sanitize_save_tag(std::string(100, 'x')).size(), 48);
    EXPECT_EQ(sd::sanitize_save_tag(""), "");
    EXPECT_EQ(sd::sanitize_process_name(".."), "__");
    EXPECT_EQ(sd::sanitize_process_name(""), "process");
    EXPECT_EQ(sd::sanitize_process_name("my app.exe"), "my_app.exe");
    // 2024-02-03 04:05:06 UTC
    const uint64_t t = 1706933106ull * 1000000000ull;
    EXPECT_EQ(sd::make_save_file_name("cam", 42, t, "", 0), "cam_42_20240203-040506.svkt");
    EXPECT_EQ(sd::make_save_file_name("cam", 42, t, "x/y", 1), "cam_42_20240203-040506_x_y.json");
}

// handshake, Hello, clock log, history, live events, definitions, open zones, ping
TEST(Server, HandshakeHelloClockLogHistoryLiveEventsDefinitionsOpenZonesPing) {
    Env& e = env();
    ASSERT_TRUE(e.ok);
    ASSERT_NE(e.port, 0);
    EXPECT_EQ(svkt::stats().port, e.port);

    {
        SVKT_ZONE("hist_zone").arg("k", 7);
    }
    SVKT_INSTANT("hist_instant");
    SVKT_MESSAGE(svkt::Level::Important, "hist message");

    Latch release, release2;
    std::atomic<bool> in_zone{false}, in_zone2{false};
    std::thread hung([&] {
        svkt::set_thread_name("hung thread");
        SVKT_ZONE("hung_zone");
        in_zone = true;
        release.wait();
    });
    while (!in_zone) std::this_thread::yield();

    Consumer c;
    ASSERT_TRUE(connect_history(c));
    const File& f = c.f;
    EXPECT_TRUE(c.header_ok);
    EXPECT_EQ(c.header_version, proto::kVersion);
    EXPECT_EQ(c.header_role, static_cast<uint16_t>(proto::Role::Producer));
    ASSERT_FALSE(f.msg_types.empty());
    EXPECT_EQ(f.msg_types[0], static_cast<uint8_t>(proto::Msg::Hello));
    // Hello, SystemInfo, all retained ClockSync, HistoryBegin
    size_t hb = 0;
    while (hb < f.msg_types.size() && f.msg_types[hb] != static_cast<uint8_t>(proto::Msg::HistoryBegin)) ++hb;
    ASSERT_LT(hb, f.msg_types.size());
    EXPECT_GE(hb, 3);
    EXPECT_EQ(f.msg_types[1], static_cast<uint8_t>(proto::Msg::SystemInfo));
    for (size_t i = 2; i < hb; ++i) EXPECT_EQ(f.msg_types[i], static_cast<uint8_t>(proto::Msg::ClockSync));
    EXPECT_EQ(f.hello.minor, proto::kMinorRevision);
    // The machine facts every supported OS provides (PROTOCOL 4); cpu may be missing (e.g. some VMs).
    std::map<std::string, std::string> si(f.system_info.begin(), f.system_info.end());
    EXPECT_EQ(si.size(), f.system_info.size());  // no repeated keys
    EXPECT_FALSE(si["os"].empty());
    EXPECT_FALSE(si["arch"].empty());
    EXPECT_GE(std::stoull(si["logical_cpus"]), 1);
    EXPECT_GE(std::stoull(si["ram_bytes"]), (64ull << 20));
    EXPECT_GE(std::stoull(si["page_size"]), 4096);
    EXPECT_EQ(f.history_reason, 0);
    EXPECT_EQ(f.hello.instance, svkt::instance_id());
    EXPECT_EQ(f.hello.process, "svkt_server_test");
    EXPECT_EQ(f.hello.pid, sd::os::process_id());
    EXPECT_NE((f.hello.caps & proto::caps::PingPong), 0);
    EXPECT_NE((f.hello.caps & proto::caps::SaveRequest), 0);
    EXPECT_NE((f.hello.caps & proto::caps::SetStreamLevel), 0);
    EXPECT_NE((f.hello.caps & proto::caps::OpenZones), 0);
    EXPECT_TRUE(svkt::stats().client_connected);

    // history content
    ASSERT_EQ(count_zones(f, "hist_zone"), 1);
    for (const auto& z : f.zones)
        if (f.name_of(z) == "hist_zone") {
            const Arg* a = f.arg(z.args, "k");
            ASSERT_TRUE(a);
            EXPECT_EQ(a->u, 7);
        }
    EXPECT_EQ(count_instants(f, "hist_instant"), 1);
    bool msg = false;
    for (const auto& m : f.messages) msg = msg || m.text == "hist message";
    EXPECT_TRUE(msg);
    const uint64_t hung_track = track_by_name(f, "hung thread");
    EXPECT_NE(hung_track, 0);
    bool hung_open = false;
    for (const auto& oz : f.open_zones)
        hung_open = hung_open || (oz.track == hung_track && f.loc_name(oz.loc) == "hung_zone");
    EXPECT_TRUE(hung_open);
    check_clean(f);

    // live events with args
    {
        SVKT_ZONE("live_zone").arg("frame", 42).arg("label", "abc");
    }
    ASSERT_TRUE(c.pump_until([](const File& x) { return count_zones(x, "live_zone") > 0; }, 5000));
    for (const auto& z : f.zones)
        if (f.name_of(z) == "live_zone") {
            const Arg* a = f.arg(z.args, "frame");
            const Arg* b = f.arg(z.args, "label");
            ASSERT_TRUE(a);
            ASSERT_TRUE(b);
            EXPECT_EQ(a->u, 42);
            EXPECT_EQ(b->s, "abc");
        }

    // live open zone (~10 Hz OpenZone sets)
    std::thread hung2([&] {
        svkt::set_thread_name("hung thread 2");
        SVKT_ZONE("live_open_zone");
        in_zone2 = true;
        release2.wait();
    });
    while (!in_zone2) std::this_thread::yield();
    EXPECT_TRUE(c.pump_until(
        [](const File& x) {
            for (const auto& oz : x.open_zones)
                if (x.loc_name(oz.loc) == "live_open_zone") return true;
            return false;
        },
        5000));

    // A zone that was reported open and then ended on a still-running thread: the producer replaces the track's
    // open set by an empty one (an Events message without records, PROTOCOL 5.1).
    {
        Latch opened, close_zone, exit_thread;
        std::atomic<bool> closed{false};
        std::thread t([&] {
            svkt::set_thread_name("transient open");
            {
                SVKT_ZONE("transient_open_zone");
                opened.open();
                close_zone.wait();
            }
            closed = true;
            exit_thread.wait();
        });
        opened.wait();
        ASSERT_TRUE(c.pump_until(
            [](const File& x) {
                for (const auto& oz : x.open_zones)
                    if (x.loc_name(oz.loc) == "transient_open_zone") return true;
                return false;
            },
            5000));
        const uint64_t tt = track_by_name(f, "transient open");
        EXPECT_NE(tt, 0);
        close_zone.open();
        while (!closed) std::this_thread::yield();
        EXPECT_TRUE(c.pump_until(
            [tt](const File& x) {
                return std::find(x.empty_open_sets.begin(), x.empty_open_sets.end(), tt) != x.empty_open_sets.end();
            },
            5000));
        exit_thread.open();
        t.join();
    }

    // Ping / Pong
    c.ping(0xABCDEF);
    EXPECT_TRUE(c.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 0xABCDEF) return true;
            return false;
        },
        3000));
    for (const auto& p : f.pongs)
        if (p.token == 0xABCDEF) {
            EXPECT_GT(p.mono, 0);
            EXPECT_GT(p.real, 0);
            EXPECT_GT(p.ticks, 0);
        }

    // ClockSync while streaming: PROTOCOL requires >= 1/s; the producer sends 10/s so consumers' extrapolation
    // beyond the newest sample stays short (slewed CLOCK_MONOTONIC). Generous bound against scheduling noise.
    const size_t clocks0 = f.clocks.size();
    c.pump_for(1300);
    EXPECT_GE(f.clocks.size(), clocks0 + 5);

    // thread rename -> TrackDef re-sent
    Latch renamed, rename_exit;
    std::atomic<bool> first_done{false};
    std::thread renamer([&] {
        svkt::register_thread("before rename");
        SVKT_INSTANT("rename_marker");
        first_done = true;
        renamed.wait();
        svkt::set_thread_name("after rename");
        rename_exit.wait();
    });
    while (!first_done) std::this_thread::yield();
    ASSERT_TRUE(c.pump_until([](const File& x) { return count_instants(x, "rename_marker") > 0; }, 5000));
    const uint64_t rtrack = track_by_name(f, "before rename");
    EXPECT_NE(rtrack, 0);
    renamed.open();
    EXPECT_TRUE(c.pump_until([&](const File& x) { return x.track_name(rtrack) == "after rename"; }, 5000));

    // TrackEnd once a thread exited
    release.open();
    release2.open();
    hung.join();
    hung2.join();
    rename_exit.open();
    renamer.join();
    EXPECT_TRUE(c.pump_until([&](const File& x) { return x.track_end.count(hung_track) > 0; }, 5000));
    // the hung zones ended: their Zone records arrive
    EXPECT_TRUE(c.pump_until([](const File& x) { return count_zones(x, "live_open_zone") > 0; }, 5000));
    check_clean(f);

    // Bye: the producer closes the connection
    c.bye();
    c.pump_until([](const File&) { return false; }, 1000);
    EXPECT_TRUE(c.closed());
    wait_disconnected();
    EXPECT_FALSE(svkt::stats().client_connected);
    EXPECT_GT(svkt::stats().events_streamed, 0);
}

// max_consumers stream at once; one more gets Busy; the one silent the longest is replaced
TEST(Server, MaxConsumersStreamAtOnceOneMoreGetsBusyTheOneSilentTheLongestIsReplaced) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    constexpr size_t kSlots = 4;  // Config::max_consumers default (the test config leaves it)
    ASSERT_EQ(sd::server_details().max_consumers, kSlots);
    const uint64_t busy0 = sd::server_details().connections_rejected_busy;
    const uint64_t replaced0 = sd::server_details().connections_replaced;

    Consumer cs[kSlots];
    const auto all = {&cs[0], &cs[1], &cs[2], &cs[3]};
    ASSERT_TRUE(connect_history_all(all));
    EXPECT_EQ(sd::server_details().consumers, kSlots);
    EXPECT_TRUE(svkt::stats().client_connected);

    // Every consumer receives every live record, exactly once.
    constexpr uint64_t kN = 2000;
    for (uint64_t i = 0; i < kN; ++i) SVKT_INSTANT("multi_live").args("i", i);
    ASSERT_TRUE(pump_all_until(
        all,
        [&] {
            for (auto& c : cs)
                if (count_instants(c.f, "multi_live") < kN) return false;
            return true;
        },
        10000));
    for (auto& c : cs) {
        std::set<uint64_t> idx;
        bool dup = false;
        for (const auto& in : c.f.instants) {
            if (c.f.name_of(in) != "multi_live") continue;
            const Arg* a = c.f.arg(in.args, "i");
            ASSERT_TRUE(a);
            dup = !idx.insert(a->u).second || dup;
        }
        EXPECT_FALSE(dup);
        EXPECT_EQ(idx.size(), kN);
        EXPECT_TRUE(c.f.dropped.empty());
        check_clean(c.f);
    }

    // One more: Busy right after accept, closed.
    Consumer extra;
    extra.auto_ping = false;
    ASSERT_TRUE(extra.connect(env().port));
    pump_all_until(
        all,
        [&] {
            extra.pump_for(10);
            return extra.closed();
        },
        5000);
    EXPECT_TRUE(extra.header_ok);
    ASSERT_EQ(extra.f.error_msgs.size(), 1);
    EXPECT_EQ(extra.f.error_msgs[0].code, static_cast<uint32_t>(proto::ErrorCode::Busy));
    EXPECT_FALSE(extra.f.has_hello);
    EXPECT_TRUE(extra.closed());
    EXPECT_EQ(sd::server_details().connections_rejected_busy, busy0 + 1);

    // cs[1] stays silent longer than the replace threshold (but below the heartbeat timeout) while the others
    // keep pinging: a newcomer replaces cs[1], nobody else.
    cs[1].auto_ping = false;
    const auto others = {&cs[0], &cs[2], &cs[3]};
    const auto t0 = Clock::now();
    pump_all_until(others, [&] { return Clock::now() - t0 > std::chrono::milliseconds(1000); }, 5000);
    Consumer late;
    ASSERT_TRUE(connect_history_all({&late}, others));
    EXPECT_TRUE(late.f.has_hello);
    EXPECT_TRUE(pump_all_until(
        others,
        [&] {
            cs[1].pump_for(10);
            return cs[1].closed();
        },
        2000));
    for (Consumer* c : others) EXPECT_FALSE(c->closed());
    // ServerDetails is published at the end of the server pass that replaced cs[1], which can be after cs[1]
    // saw its connection close (failed three times under load reading 3 consumers here).
    for (int i = 0; i < 200 && (sd::server_details().consumers != kSlots ||
                                sd::server_details().connections_replaced != replaced0 + 1);
         ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(sd::server_details().connections_replaced, replaced0 + 1);
    EXPECT_EQ(sd::server_details().consumers, kSlots);

    for (Consumer* c : others) c->bye();
    late.bye();
    pump_round({&cs[0], &cs[2], &cs[3], &late}, 50);
    wait_disconnected();
    // (ServerDetails is published at the end of a server pass, client_connected at the close itself)
    for (int i = 0; i < 100 && sd::server_details().consumers != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(sd::server_details().consumers, 0);
}

// a long handshake does not make consumers that kept pinging look silent to the replace rule
TEST(Server, ALongHandshakeDoesNotMakeConsumersThatKeptPingingLookSilentToTheReplaceRule) {
    // The replace rule (PROTOCOL 3: silent > 5 s, 700 ms here) must measure silence from the last read of the
    // socket. A handshake snapshot longer than the threshold (large pool, loaded host) leaves every consumer's
    // Pings unread meanwhile: a newcomer pending after it was accepted before those were read and replaced a
    // consumer that never stopped pinging.
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    constexpr size_t kSlots = 4;
    ASSERT_EQ(sd::server_details().max_consumers, kSlots);
    sd::ServerTestHooks h = test_hooks();
    h.heartbeat_timeout_ms = 10000;  // the heartbeat check is not the subject here
    sd::server_set_test_hooks(h);
    Consumer cs[kSlots];
    const auto first = {&cs[0], &cs[1], &cs[2]};
    ASSERT_TRUE(connect_history_all(first));
    const auto before = sd::server_details();

    h.handshake_delay_ms = 1500;
    sd::server_set_test_hooks(h);
    ASSERT_TRUE(cs[3].connect(env().port));
    // While the server thread sleeps in cs[3]'s handshake the others keep pinging (unread until it returns), and
    // one more connection becomes pending.
    const auto t0 = Clock::now();
    pump_all_until(first, [&] { return Clock::now() - t0 > std::chrono::milliseconds(500); }, 5000);
    Consumer extra;
    extra.auto_ping = false;
    ASSERT_TRUE(extra.connect(env().port));
    ASSERT_TRUE(pump_all_until(
        first,
        [&] {
            if (!cs[3].closed()) cs[3].pump_for(10);
            extra.pump_for(10);
            return extra.closed() && (cs[3].f.history_end || cs[3].closed());
        },
        20000));
    ASSERT_EQ(extra.f.error_msgs.size(), 1);
    EXPECT_EQ(extra.f.error_msgs[0].code, static_cast<uint32_t>(proto::ErrorCode::Busy));
    for (auto& c : cs) EXPECT_FALSE(c.closed());
    const auto after = sd::server_details();
    EXPECT_EQ(after.connections_replaced, before.connections_replaced);
    EXPECT_EQ(after.heartbeat_timeouts, before.heartbeat_timeouts);
    EXPECT_EQ(after.connections_rejected_busy, before.connections_rejected_busy + 1);

    sd::server_set_test_hooks(test_hooks());
    for (auto& c : cs) c.bye();
    pump_round({&cs[0], &cs[1], &cs[2], &cs[3]}, 50);
    wait_disconnected();
}

// a consumer joining while another streams gets every record once; the first one is undisturbed
TEST(Server, AConsumerJoiningWhileAnotherStreamsGetsEveryRecordOnceTheFirstOneIsUndisturbed) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    const auto marks = [](const File& f, std::set<uint64_t>& idx) {
        bool dup = false;
        for (const auto& in : f.instants)
            if (f.name_of(in) == "join_mark") dup = !idx.insert(f.arg(in.args, "i")->u).second || dup;
        return !dup;
    };

    // A writer records continuously; b connects (history snapshot) in the middle of it. The writer keeps
    // writing during b's handshake but does not pass 3/4 before b has joined (a loaded machine could otherwise
    // let it finish first, and the test would not cover the live part).
    constexpr uint64_t kN = 60000;  // fits tier 0: nothing ages out, so b's history has every earlier record
    std::atomic<uint64_t> written{0};
    std::atomic<bool> joined{false};
    std::thread w([&] {
        svkt::set_thread_name("join writer");
        for (uint64_t i = 0; i < kN; ++i) {
            if (i == kN * 3 / 4)
                while (!joined.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            SVKT_INSTANT("join_mark").args("i", i);
            written.store(i + 1, std::memory_order_release);
            if (i % 500 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    while (written.load(std::memory_order_acquire) < kN / 3) a.pump_for(5);
    Consumer b;
    const bool b_ok = connect_history_all({&b}, {&a});
    const uint64_t at_join = written.load();
    joined.store(true, std::memory_order_release);
    if (!b_ok) w.join();
    ASSERT_TRUE(b_ok);
    pump_all_until({&a, &b}, [&] { return written.load(std::memory_order_acquire) >= kN; }, 30000);
    w.join();
    ASSERT_TRUE(pump_all_until(
        {&a, &b}, [&] { return count_instants(a.f, "join_mark") >= kN && count_instants(b.f, "join_mark") >= kN; },
        15000));
    pump_round({&a, &b}, 100);
    for (Consumer* c : {&a, &b}) {
        std::set<uint64_t> idx;
        EXPECT_TRUE(marks(c->f, idx));  // no duplicates (history and live overlap nowhere)
        EXPECT_EQ(idx.size(), kN);      // no loss
        EXPECT_TRUE(c->f.dropped.empty());
        check_clean(c->f);
    }
    SCOPED_TRACE(::testing::Message() << "b joined after " << at_join << " of " << kN << " records");
    EXPECT_LT(at_join, kN);  // b's history and live stream both contributed
    a.bye();
    b.bye();
    a.pump_for(100);
    b.pump_for(100);
    wait_disconnected();
}

// a stalled consumer loses records (Dropped, exact accounting); another one is not held back
TEST(Server, AStalledConsumerLosesRecordsDroppedExactAccountingAnotherOneIsNotHeldBack) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    Consumer a, b;
    ASSERT_TRUE(connect_history_all({&a, &b}));
    const size_t b_base = b.f.zones.size();

    // Detail zones only (not retained by tier 1, so a's losses cannot be recovered), many times the pool. The
    // writer never gets more than two bursts ahead of what b has received: b keeps up by construction, so any
    // loss on b would come from being coupled to the stalled a.
    constexpr uint64_t kBurst = 1000, kBursts = 1200, kN = kBurst * kBursts;
    std::atomic<uint64_t> b_got{0};
    std::atomic<bool> done{false};
    std::thread w([&] {
        svkt::set_thread_name("stall writer");
        for (uint64_t k = 0; k < kBursts; ++k) {
            while (b_got.load(std::memory_order_acquire) + 2 * kBurst < k * kBurst) std::this_thread::yield();
            for (uint64_t i = 0; i < kBurst; ++i) {
                SVKT_ZONE("stall_detail", svkt::Level::Detail);
            }
        }
        SVKT_INSTANT("stall_end", svkt::Level::Critical);
        done.store(true, std::memory_order_release);
    });
    // a: pings only (stays connected, reads nothing); b: reads.
    auto last_ping = Clock::now();
    const auto t0 = Clock::now();
    while (!done.load(std::memory_order_acquire) && Clock::now() - t0 < std::chrono::seconds(60)) {
        b.pump_for(5);
        b_got.store(b.f.zones.size() - b_base, std::memory_order_release);
        if (Clock::now() - last_ping > std::chrono::milliseconds(100)) {
            a.ping(1);
            last_ping = Clock::now();
        }
    }
    b_got.store(kN, std::memory_order_release);  // (unblocks the writer if the loop timed out)
    w.join();
    // b gets the end marker while a still reads nothing (a keeps pinging).
    ASSERT_TRUE(pump_all_until(
        {&b},
        [&] {
            if (Clock::now() - last_ping > std::chrono::milliseconds(100)) {
                a.ping(1);
                last_ping = Clock::now();
            }
            return count_instants(b.f, "stall_end") == 1;
        },
        15000));
    EXPECT_FALSE(a.closed());

    const auto account = [](const File& f, uint64_t& received, uint64_t& dropped) {
        const uint64_t tr = track_by_name(f, "stall writer");
        received = dropped = 0;
        for (const auto& z : f.zones) received += z.track == tr;
        for (const auto& in : f.instants) received += in.track == tr;
        for (const auto& d : f.dropped)
            if (d.src == tr) dropped += d.count;
        return tr != 0;
    };
    uint64_t rb = 0, db = 0;
    ASSERT_TRUE(account(b.f, rb, db));
    EXPECT_EQ(db, 0);
    EXPECT_EQ(rb, kN + 1);
    check_clean(b.f);

    // a resumes: everything is either received or reported lost, and it did lose some.
    ASSERT_TRUE(pump_all_until({&a, &b}, [&] { return count_instants(a.f, "stall_end") == 1; }, 30000));
    const auto t_settle = Clock::now();
    pump_all_until({&a, &b}, [&] { return Clock::now() - t_settle > std::chrono::milliseconds(1500); }, 5000);
    uint64_t ra = 0, da = 0;
    ASSERT_TRUE(account(a.f, ra, da));
    SCOPED_TRACE(::testing::Message() << "a received " << ra << " dropped " << da);
    EXPECT_EQ(ra + da, kN + 1);
    EXPECT_GT(da, 0);
    check_clean(a.f);

    a.bye();
    b.bye();
    a.pump_for(100);
    b.pump_for(100);
    wait_disconnected();
}

// heartbeat timeout and protocol errors close the connection
TEST(Server, HeartbeatTimeoutAndProtocolErrorsCloseTheConnection) {
    ASSERT_TRUE(env().ok);
    const uint64_t before = sd::server_details().heartbeat_timeouts;
    {
        Consumer a;
        a.auto_ping = false;
        ASSERT_TRUE(a.connect(env().port));
        const auto t0 = Clock::now();
        a.pump_until([](const File&) { return false; }, 6000);
        EXPECT_TRUE(a.closed());
        EXPECT_TRUE(a.f.history_end);
        const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        EXPECT_GE(dt, 1300);
        EXPECT_LT(dt, 5000);
    }
    {
        // connected but never sends the stream header
        Consumer a;
        a.auto_ping = false;
        ASSERT_TRUE(a.connect(env().port, false));
        a.pump_until([](const File&) { return false; }, 6000);
        EXPECT_TRUE(a.closed());
        EXPECT_FALSE(a.header_seen);
    }
    EXPECT_GE(sd::server_details().heartbeat_timeouts, before + 2);
    wait_disconnected();
    {
        Consumer a;
        a.auto_ping = false;
        ASSERT_TRUE(a.connect(env().port, true, 2));  // unsupported version
        a.pump_until([](const File& x) { return !x.error_msgs.empty(); }, 5000);
        ASSERT_EQ(a.f.error_msgs.size(), 1);
        EXPECT_EQ(a.f.error_msgs[0].code, static_cast<uint32_t>(proto::ErrorCode::VersionMismatch));
        EXPECT_FALSE(a.f.has_hello);
    }
    wait_disconnected();
    {
        // garbage framing after the handshake
        Consumer a;
        ASSERT_TRUE(connect_history(a));
        std::vector<uint8_t> junk = {0xFF, 0xFF, 0xFF, 0x7F, 0x81};
        a.send(junk);
        a.auto_ping = false;
        a.pump_until([](const File&) { return false; }, 3000);
        EXPECT_TRUE(a.closed());
        ASSERT_EQ(a.f.error_msgs.size(), 1);
        EXPECT_EQ(a.f.error_msgs[0].code, static_cast<uint32_t>(proto::ErrorCode::Protocol));
    }
    wait_disconnected();
    {
        // random, validly framed messages (truncated / oversized payloads of known and unknown
        // types; no SaveRequest or Bye) must neither crash nor stall the producer
        Consumer a;
        ASSERT_TRUE(connect_history(a));
        uint64_t x = 0x9E3779B97F4A7C15ull;
        auto rnd = [&] {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            return x;
        };
        const uint8_t types[] = {0x01, 0x06, 0x0E, 0x81, 0x83, 0x85, 0xFF, 0x00};
        std::vector<uint8_t> junk;
        for (int i = 0; i < 300; ++i) {
            proto::Writer w(junk);
            size_t t = w.begin_message(static_cast<proto::Msg>(types[rnd() % sizeof types]));
            const size_t n = rnd() % 40;
            for (size_t k = 0; k < n; ++k) w.u8(static_cast<uint8_t>(rnd()));
            w.end_message(t);
        }
        a.send(junk);
        a.ping(555);
        EXPECT_TRUE(a.pump_until(
            [](const File& f) {
                for (const auto& p : f.pongs)
                    if (p.token == 555) return true;
                return false;
            },
            3000));
        EXPECT_FALSE(a.closed());
        a.set_stream_level(0);
        a.bye();
        a.pump_for(200);
    }
    wait_disconnected();
    {
        // unknown message types are skipped
        Consumer a;
        ASSERT_TRUE(connect_history(a));
        std::vector<uint8_t> unk;
        proto::Writer w(unk);
        size_t t = w.begin_message(static_cast<proto::Msg>(0xEE));
        w.u64(1);
        w.end_message(t);
        a.send(unk);
        a.ping(777);
        EXPECT_TRUE(a.pump_until(
            [](const File& x) {
                for (const auto& p : x.pongs)
                    if (p.token == 777) return true;
                return false;
            },
            3000));
        EXPECT_FALSE(a.closed());
        a.bye();
        a.pump_for(200);
    }
    wait_disconnected();
}

// SetStreamLevel filters this connection only
TEST(Server, SetStreamLevelFiltersThisConnectionOnly) {
    ASSERT_TRUE(env().ok);
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    a.set_stream_level(2);
    a.ping(4242);  // processed in order: once the Pong arrives, the level is in effect
    ASSERT_TRUE(a.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 4242) return true;
            return false;
        },
        3000));
    a.pump_for(50);
    SVKT_INSTANT("lvl_detail", svkt::Level::Detail);
    SVKT_INSTANT("lvl_normal", svkt::Level::Normal);
    SVKT_INSTANT("lvl_important", svkt::Level::Important);
    SVKT_INSTANT("lvl_critical", svkt::Level::Critical);
    ASSERT_TRUE(a.pump_until([](const File& x) { return count_instants(x, "lvl_critical") > 0; }, 5000));
    a.pump_for(200);
    EXPECT_EQ(count_instants(a.f, "lvl_important"), 1);
    EXPECT_EQ(count_instants(a.f, "lvl_detail"), 0);
    EXPECT_EQ(count_instants(a.f, "lvl_normal"), 0);
    a.bye();
    a.pump_for(200);
    wait_disconnected();

    // a new connection starts unfiltered (the Detail instant is part of its history)
    Consumer b;
    ASSERT_TRUE(connect_history(b));
    EXPECT_EQ(count_instants(b.f, "lvl_detail"), 1);
    EXPECT_EQ(count_instants(b.f, "lvl_normal"), 1);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

// set_system_info: application entries follow the machine's; a change while connected is resent
TEST(Server, SetSystemInfoApplicationEntriesFollowTheMachinesAChangeWhileConnectedIsResent) {
    ASSERT_TRUE(env().ok);
    auto value = [](const File& x, std::string_view key) {
        for (const auto& [k, v] : x.system_info)
            if (k == key) return v;
        return std::string();
    };
    ASSERT_TRUE(svkt::set_system_info("before_connect", "1"));
    Consumer c;
    ASSERT_TRUE(connect_history(c));
    EXPECT_EQ(c.f.system_info_count, 1);
    ASSERT_FALSE(c.f.system_info.empty());
    EXPECT_EQ(c.f.system_info.front().first, "os");  // the machine's entries first
    EXPECT_EQ(c.f.system_info.back().first, "before_connect");
    EXPECT_EQ(value(c.f, "before_connect"), "1");

    ASSERT_TRUE(svkt::set_system_info("version", "2.3.1 \xC3\xA9"));
    ASSERT_TRUE(c.pump_until([&](const File& x) { return value(x, "version") == "2.3.1 \xC3\xA9"; }, 3000));
    EXPECT_EQ(c.f.system_info_count, 2);
    EXPECT_EQ(value(c.f, "before_connect"), "1");  // complete, not just the change
    EXPECT_EQ(c.f.system_info.back().first, "version");
    // Setting the same value again changes nothing: no resend.
    EXPECT_TRUE(svkt::set_system_info("version", "2.3.1 \xC3\xA9"));
    c.pump_for(300);
    EXPECT_EQ(c.f.system_info_count, 2);
    // Replacing keeps the position; removing (empty value) drops the entry from the next SystemInfo.
    ASSERT_TRUE(svkt::set_system_info("before_connect", "2"));
    ASSERT_TRUE(c.pump_until([&](const File& x) { return value(x, "before_connect") == "2"; }, 3000));
    EXPECT_EQ(c.f.system_info.back().first, "version");
    ASSERT_TRUE(svkt::set_system_info("version", ""));
    ASSERT_TRUE(svkt::set_system_info("before_connect", ""));
    ASSERT_TRUE(c.pump_until(
        [&](const File& x) { return value(x, "version").empty() && value(x, "before_connect").empty(); }, 3000));
    EXPECT_FALSE(value(c.f, "os").empty());
    EXPECT_TRUE(c.f.errors.empty());
    c.bye();
    c.pump_for(200);
    wait_disconnected();
}

// severity over the wire: live records keep it, warn / error pass a Critical stream level
TEST(Server, SeverityOverTheWireLiveRecordsKeepItWarnErrorPassACriticalStreamLevel) {
    ASSERT_TRUE(env().ok);
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    a.set_stream_level(3);
    a.ping(4343);
    ASSERT_TRUE(a.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 4343) return true;
            return false;
        },
        3000));
    a.pump_for(50);
    SVKT_WARN("live_warn_normal", svkt::Level::Normal);  // an explicit level wins: filtered by the stream
    SVKT_INSTANT("live_info_critical", svkt::Level::Critical);
    SVKT_WARN("live_warn");
    SVKT_MESSAGEF(svkt::Severity::Error, "live error %d", 9);
    {
        SVKT_ZONE("live_zone_error", svkt::Level::Critical).severity(svkt::Severity::Error);
    }
    SVKT_ERROR("live_error").args("k", 1);
    ASSERT_TRUE(a.pump_until([](const File& x) { return count_instants(x, "live_error") > 0; }, 5000));
    a.pump_for(200);
    auto sev_of_instant = [](const File& x, const std::string& name) -> int {
        for (const auto& i : x.instants)
            if (x.name_of(i) == name) return i.severity;
        return -1;
    };
    EXPECT_EQ(sev_of_instant(a.f, "live_warn_normal"), -1);
    EXPECT_EQ(sev_of_instant(a.f, "live_info_critical"), 0);
    EXPECT_EQ(sev_of_instant(a.f, "live_warn"), 1);
    EXPECT_EQ(sev_of_instant(a.f, "live_error"), 2);
    int msg = -1;
    for (const auto& m : a.f.messages)
        if (m.text == "live error 9") msg = m.severity;
    EXPECT_EQ(msg, 2);
    int zone = -1;
    for (const auto& z : a.f.zones)
        if (a.f.name_of(z) == "live_zone_error") zone = z.severity;
    EXPECT_EQ(zone, 2);
    for (const auto& e : a.f.errors) ADD_FAILURE() << e;
    a.bye();
    a.pump_for(200);
    wait_disconnected();

    // in the history of a new (unfiltered) connection, the Normal warning too
    Consumer b;
    ASSERT_TRUE(connect_history(b));
    EXPECT_EQ(sev_of_instant(b.f, "live_warn_normal"), 1);
    EXPECT_EQ(sev_of_instant(b.f, "live_warn"), 1);
    EXPECT_EQ(sev_of_instant(b.f, "live_error"), 2);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

// SaveRequest: producer-chosen names, exclusive files, rate limit, quota, refusal from the network
TEST(Server, SaveRequestProducerChosenNamesExclusiveFilesRateLimitQuotaRefusalFromTheNetwork) {
    Env& e = env();
    ASSERT_TRUE(e.ok);
    std::error_code ec;
    fs::remove_all(e.save_dir, ec);
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    auto response = [&](uint32_t id) -> const ResponseMsg* {
        a.pump_until(
            [&](const File& x) {
                for (const auto& r : x.responses)
                    if (r.request_id == id) return true;
                return false;
            },
            20000);
        for (const auto& r : a.f.responses)
            if (r.request_id == id) return &r;
        return nullptr;
    };

    a.pump_for(1100);  // (rate limit: an earlier test case may have had the server save within the last second)
    SVKT_INSTANT("save_marker");
    a.save_request(1, 0, "my tag/../x");
    a.save_request(2, 1, "second");  // in flight / rate limited
    const ResponseMsg* r1 = response(1);
    ASSERT_TRUE(r1);
    EXPECT_EQ(r1->status, static_cast<uint8_t>(proto::ResponseStatus::Ok));
    const ResponseMsg* r2 = response(2);
    ASSERT_TRUE(r2);
    EXPECT_EQ(r2->status, static_cast<uint8_t>(proto::ResponseStatus::Refused));
    const fs::path p1 = sd::fsu::from_utf8(r1->message);
    EXPECT_TRUE(fs::exists(p1));
    EXPECT_TRUE(fs::equivalent(p1.parent_path(), fs::path(e.save_dir), ec));
    const std::string name = sd::fsu::to_utf8(p1.filename());
    const std::string prefix = "svkt_server_test_" + std::to_string(sd::os::process_id()) + "_";
    EXPECT_EQ(name.rfind(prefix, 0), 0);
    EXPECT_EQ(name.size(), prefix.size() + 15 + std::string("_my_tag____x.svkt").size());
    EXPECT_EQ(name.substr(name.size() - 17), "_my_tag____x.svkt");
    const std::string ts = name.substr(prefix.size(), 15);
    for (size_t i = 0; i < ts.size(); ++i) {
        if (i == 8) {
            EXPECT_EQ(ts[i], '-');
        } else {
            EXPECT_TRUE((ts[i] >= '0' && ts[i] <= '9'));
        }
    }
    File saved = load(sd::fsu::to_utf8(p1));
    check_clean(saved);
    EXPECT_TRUE(saved.has_hello);
    EXPECT_EQ(saved.history_reason, 1);
    EXPECT_EQ(count_instants(saved, "save_marker"), 1);

    // Chrome JSON
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(3, 1, "json");
    const ResponseMsg* r3 = response(3);
    ASSERT_TRUE(r3);
    ASSERT_EQ(r3->status, static_cast<uint8_t>(proto::ResponseStatus::Ok));
    EXPECT_GT(r3->message.size(), 5);
    EXPECT_EQ(r3->message.substr(r3->message.size() - 10), "_json.json");
    {
        // Parsed on another thread while `a` keeps pinging: with a full pool (earlier test cases) the export is
        // large and parsing it can take longer than the test heartbeat timeout.
        json::Value v;
        std::string err;
        bool parsed = false;
        std::atomic<bool> finished{false};
        std::thread parser([&] {
            std::vector<uint8_t> bytes = read_all(r3->message);
            std::string text(bytes.begin(), bytes.end());
            parsed = json::parse(text, v, err);
            finished.store(true, std::memory_order_release);
        });
        while (!finished.load(std::memory_order_acquire)) a.pump_for(20);
        parser.join();
        EXPECT_TRUE(parsed) << err;
        // PROTOCOL 9: the absolute origin (> 2^53) is a string
        bool origin = false;
        if (const json::Value* evs = v.get("traceEvents"))
            for (const auto& ev : evs->arr) {
                const json::Value* args = ev.get("args");
                const json::Value* o = args ? args->get("svkt_origin_realtime_ns") : nullptr;
                if (!o) continue;
                origin = true;
                ASSERT_EQ(o->type, json::Value::String);
                EXPECT_GT(std::strtoll(o->str.c_str(), nullptr, 10), 1500000000000000000ll);
            }
        EXPECT_TRUE(origin);
    }

    // quota: save_max_files = 3
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(4, 0, "third");
    const ResponseMsg* r4 = response(4);
    ASSERT_TRUE(r4);
    EXPECT_EQ(r4->status, static_cast<uint8_t>(proto::ResponseStatus::Ok));
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(5, 0, "fourth");
    const ResponseMsg* r5 = response(5);
    ASSERT_TRUE(r5);
    EXPECT_EQ(r5->status, static_cast<uint8_t>(proto::ResponseStatus::Refused));
    EXPECT_NE(r5->message.find("quota"), std::string::npos);
    EXPECT_EQ(sd::save_directory_usage(e.save_dir).files, 3);

    // unknown format
    a.save_request(6, 9, "");
    const ResponseMsg* r6 = response(6);
    ASSERT_TRUE(r6);
    EXPECT_EQ(r6->status, static_cast<uint8_t>(proto::ResponseStatus::Refused));

    // non-loopback peers are refused by default (simulated)
    fs::remove_all(e.save_dir, ec);
    sd::ServerTestHooks h = test_hooks();
    h.force_remote_peer = true;
    sd::server_set_test_hooks(h);
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(7, 0, "remote");
    const ResponseMsg* r7 = response(7);
    ASSERT_TRUE(r7);
    EXPECT_EQ(r7->status, static_cast<uint8_t>(proto::ResponseStatus::Refused));
    EXPECT_NE(r7->message.find("non-loopback"), std::string::npos);
    sd::server_set_test_hooks(test_hooks());
    EXPECT_EQ(sd::save_directory_usage(e.save_dir).files, 0);
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

// a save that throws after creating its file returns failure and leaves no file behind
TEST(Server, ASaveThatThrowsAfterCreatingItsFileReturnsFailureAndLeavesNoFileBehind) {
    // std::bad_alloc from the snapshot copy or the encoder (both up to the whole pool) must neither
    // unwind through svkt::save / the C API into the application nor leave a truncated file (a
    // SaveRequest's file would count against the save quota).
    Env& e = env();
    ASSERT_TRUE(e.ok);
    wait_disconnected();
    std::error_code ec;
    fs::remove_all(e.save_dir, ec);
    const fs::path dir = fs::path(e.dir) / "throwing_saves";
    fs::create_directories(dir, ec);
    SVKT_INSTANT("before_throwing_save");
    sd::g_save_test_hook.store(+[] { throw std::bad_alloc(); });
    const std::string p_native = (dir / "a.svkt").string(), p_json = (dir / "b.json").string();
    const std::string p_c_native = (dir / "c.svkt").string(), p_c_json = (dir / "d.json").string();
    bool ok_native = true, ok_json = true;
    EXPECT_NO_THROW(ok_native = svkt::save(p_native.c_str()));
    EXPECT_NO_THROW(ok_json = svkt::export_chrome_json(p_json.c_str()));
    EXPECT_FALSE(ok_native);
    EXPECT_FALSE(ok_json);
    int c_native = 1, c_json = 1;
    EXPECT_NO_THROW(c_native = svkt_save(p_c_native.c_str()));
    EXPECT_NO_THROW(c_json = svkt_export_chrome_json(p_c_json.c_str()));
    EXPECT_EQ(c_native, 0);
    EXPECT_EQ(c_json, 0);
    for (const std::string& p : {p_native, p_json, p_c_native, p_c_json}) {
        SCOPED_TRACE(p);
        EXPECT_FALSE(fs::exists(p));
    }
    // A path that existed before (a file to overwrite; on POSIX also a device such as /dev/null or
    // a symlink) was not created by the save: it is never removed (CIO-R3).
    const std::string p_pre_native = (dir / "pre.svkt").string(), p_pre_json = (dir / "pre.json").string();
    for (const std::string& p : {p_pre_native, p_pre_json}) {
        std::FILE* f = sd::os::fopen_utf8(p.c_str(), "wb");
        ASSERT_TRUE(f);
        std::fputs("existing", f);
        std::fclose(f);
    }
    EXPECT_FALSE(svkt::save(p_pre_native.c_str()));
    EXPECT_FALSE(svkt::export_chrome_json(p_pre_json.c_str()));
    EXPECT_TRUE(fs::is_regular_file(p_pre_native));
    EXPECT_TRUE(fs::is_regular_file(p_pre_json));
    // SaveRequest (exclusive file in the save directory), both formats.
    sd::ServerTestHooks h = test_hooks();
    h.save_min_interval_ms = 0;
    sd::server_set_test_hooks(h);
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    auto response = [&](uint32_t id) -> const ResponseMsg* {
        a.pump_until(
            [&](const File& x) {
                for (const auto& r : x.responses)
                    if (r.request_id == id) return true;
                return false;
            },
            20000);
        for (const auto& r : a.f.responses)
            if (r.request_id == id) return &r;
        return nullptr;
    };
    for (uint32_t id = 21; id <= 22; ++id) {
        a.save_request(id, static_cast<uint8_t>(id - 21), "throws");
        const ResponseMsg* r = response(id);
        ASSERT_TRUE(r);
        SCOPED_TRACE(r->message);
        EXPECT_EQ(r->status, static_cast<uint8_t>(proto::ResponseStatus::Failed));
        EXPECT_EQ(sd::save_directory_usage(e.save_dir).files, 0);
    }
    sd::g_save_test_hook.store(nullptr);
    // Saves work again.
    ASSERT_TRUE(svkt::save(p_native.c_str()));
    EXPECT_TRUE(fs::exists(p_native));
    sd::server_set_test_hooks(test_hooks());
    a.bye();
    a.pump_for(200);
    wait_disconnected();
    EXPECT_FALSE(svkt::stats().client_connected);
    fs::remove_all(dir, ec);
}

namespace {
// State of the hook of the next test case (the save test hook is a plain function pointer).
std::string g_inherit_path;
int g_inherit_state = 0;  // 0 = not checked, 1 = not inherited, 2 = inherited
#if defined(_WIN32)
PROCESS_INFORMATION g_inherit_child{};
#endif

// Runs while the save has its file open: a child process the application starts now, inheriting handles
// (std::system, _popen and most process libraries do), must not get the file.
void inherit_check_hook() {
#if defined(_WIN32)
    wchar_t cmd[] = L"cmd.exe /c ping -n 6 127.0.0.1 >nul";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (CreateProcessW(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &g_inherit_child))
        g_inherit_state = 1;  // decided below: whether the file can be removed while the child runs
#else
    struct stat want;
    if (::stat(g_inherit_path.c_str(), &want) == 0) {
        std::error_code ec;
        for (fs::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec)) {
            int fd = -1;
            try {
                fd = std::stoi(it->path().filename().string());
            } catch (...) {
                continue;
            }
            struct stat st;
            if (::fstat(fd, &st) != 0 || st.st_dev != want.st_dev || st.st_ino != want.st_ino) continue;
            g_inherit_state = (::fcntl(fd, F_GETFD) & FD_CLOEXEC) ? std::max(g_inherit_state, 1) : 2;
        }
    }
#endif
    throw std::bad_alloc();  // the save fails: its partial file must be removed
}
}  // namespace

// a file being saved is not inherited by a child process the application starts meanwhile
TEST(Server, AFileBeingSavedIsNotInheritedByAChildProcessTheApplicationStartsMeanwhile) {
    Env& e = env();
    ASSERT_TRUE(e.ok);
    const fs::path dir = fs::path(e.dir) / "inherit_saves";
    std::error_code ec;
    fs::create_directories(dir, ec);
    SVKT_INSTANT("before_inherit_save");
    sd::g_save_test_hook.store(&inherit_check_hook);
    for (const char* name : {"a.svkt", "b.json"}) {
        g_inherit_path = (dir / name).string();
        g_inherit_state = 0;
        SCOPED_TRACE(g_inherit_path);
        const bool json = std::string(name).find(".json") != std::string::npos;
        const bool saved = json ? svkt::export_chrome_json(g_inherit_path.c_str()) : svkt::save(g_inherit_path.c_str());
        EXPECT_FALSE(saved);
#if defined(_WIN32)
        if (g_inherit_state == 0) {
            SVKT_NOTE("child process could not be started; not verified");
            continue;
        }
        // An inherited handle (opened without FILE_SHARE_DELETE) would keep the partial file in place.
        const bool child_alive = WaitForSingleObject(g_inherit_child.hProcess, 0) == WAIT_TIMEOUT;
        EXPECT_FALSE(fs::exists(g_inherit_path));
        if (!child_alive) SVKT_NOTE("child exited before the check; not conclusive");
        TerminateProcess(g_inherit_child.hProcess, 0);
        WaitForSingleObject(g_inherit_child.hProcess, 5000);
        CloseHandle(g_inherit_child.hThread);
        CloseHandle(g_inherit_child.hProcess);
        g_inherit_child = {};
#else
        if (g_inherit_state == 0) SVKT_NOTE("no /proc/self/fd entry for the file; not verified");
        EXPECT_NE(g_inherit_state, 2);  // FD_CLOEXEC set
        EXPECT_FALSE(fs::exists(g_inherit_path));
#endif
    }
    sd::g_save_test_hook.store(nullptr);
    fs::remove_all(dir, ec);
}

// slow consumer: Dropped with exact accounting, demoted records recovered
TEST(Server, SlowConsumerDroppedWithExactAccountingDemotedRecordsRecovered) {
    ASSERT_TRUE(env().ok);
    Consumer a;
    ASSERT_TRUE(connect_history(a));

    constexpr int kWriters = 3;
    constexpr uint64_t kPerWriter = 400000;
    Latch go, exit_latch;
    std::atomic<int> done{0};
    std::vector<std::thread> ws;
    for (int w = 0; w < kWriters; ++w) {
        ws.emplace_back([&, w] {
            char name[32];
            std::snprintf(name, sizeof name, "slow writer %d", w);
            svkt::set_thread_name(name);
            go.wait();
            for (uint64_t i = 0; i < kPerWriter; ++i) {
                if (i % 16 == 0) {
                    SVKT_INSTANT("slow_important").args("i", i);  // Normal level: survives into tier 1
                } else {
                    SVKT_ZONE("slow_detail", svkt::Level::Detail);
                }
            }
            SVKT_INSTANT("slow_end", svkt::Level::Critical);
            done.fetch_add(1);
            exit_latch.wait();
        });
    }
    // Stall: stop reading (keep pinging so the heartbeat holds) while the writers overrun the
    // 7 MiB pool many times.
    go.open();
    const auto t0 = Clock::now();
    while (done.load() < kWriters || Clock::now() - t0 < std::chrono::milliseconds(1500)) {
        a.ping(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    // Resume: catch up until every writer's end marker arrived and recovery has settled.
    ASSERT_TRUE(a.pump_until([](const File& x) { return count_instants(x, "slow_end") == kWriters; }, 30000));
    a.pump_for(1500);
    check_clean(a.f);

    const File& f = a.f;
    uint64_t total_dropped = 0;
    for (int w = 0; w < kWriters; ++w) {
        char name[32];
        std::snprintf(name, sizeof name, "slow writer %d", w);
        const uint64_t tr = track_by_name(f, name);
        ASSERT_NE(tr, 0);
        uint64_t received = 0;
        std::set<uint64_t> idx;
        bool dup = false;
        for (const auto& z : f.zones) received += z.track == tr;
        for (const auto& in : f.instants) {
            if (in.track != tr) continue;
            ++received;
            if (f.name_of(in) == "slow_important") {
                const Arg* ia = f.arg(in.args, "i");
                ASSERT_TRUE(ia);
                dup = dup || !idx.insert(ia->u).second;
            }
        }
        uint64_t dropped = 0;
        for (const auto& d : f.dropped)
            if (d.src == tr) {
                dropped += d.count;
                EXPECT_LE(d.t_from, d.t_to);
            }
        SCOPED_TRACE(::testing::Message() << "writer " << w << " received " << received << " dropped " << dropped);
        EXPECT_FALSE(dup);
        // every record of the thread is accounted for exactly once: streamed or reported lost
        EXPECT_EQ(received + dropped, kPerWriter + 1);
        total_dropped += dropped;
    }
    EXPECT_GT(total_dropped, 0);
    EXPECT_GT(f.dropped.size(), 0);
    const sd::ServerDetails d = sd::server_details();
    SCOPED_TRACE(::testing::Message() << "recovered " << d.records_recovered << " lost " << d.records_lost << " scans "
                                      << d.recovery_scans);
    EXPECT_GT(d.records_recovered, 0);
    EXPECT_GE(svkt::stats().events_dropped_stream, total_dropped);

    exit_latch.open();
    for (auto& t : ws) t.join();
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

// discovery: registry file announces port, pid, instance and busy state
TEST(Server, DiscoveryRegistryFileAnnouncesPortPidInstanceAndBusyState) {
    Env& e = env();
    ASSERT_TRUE(e.ok);
    wait_disconnected();
    const std::string path = sd::registry_file_path(svkt::instance_id());
    EXPECT_EQ(fs::path(path).parent_path(), fs::path(e.reg_dir));
    auto parse = [&](uint8_t& busy, uint16_t& port, uint32_t& pid, uint64_t& inst, std::string& proc) {
        std::vector<uint8_t> b = read_all(path);
        if (b.size() < 8 || std::memcmp(b.data(), proto::kAnnounceMagic, 8) != 0) return false;
        proto::Reader r(b.data() + 8, b.size() - 8);
        const uint16_t ver = r.u16();
        port = r.u16();
        pid = r.u32();
        inst = r.u64();
        busy = r.u8();
        proc = std::string(r.str());
        r.str();
        r.str();
        return r.ok() && ver == proto::kVersion;
    };
    uint8_t busy = 9;
    uint16_t port = 0;
    uint32_t pid = 0;
    uint64_t inst = 0;
    std::string proc;
    for (int i = 0; i < 200; ++i) {
        if (parse(busy, port, pid, inst, proc) && busy == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(parse(busy, port, pid, inst, proc));
    EXPECT_EQ(busy, 0);
    EXPECT_EQ(port, e.port);
    EXPECT_EQ(pid, sd::os::process_id());
    EXPECT_EQ(inst, svkt::instance_id());
    EXPECT_EQ(proc, "svkt_server_test");

    // busy = every consumer slot taken (a new consumer would get Busy), not "a consumer is connected".
    const size_t slots = sd::server_details().max_consumers;
    ASSERT_GE(slots, 1);
    std::vector<Consumer> cs(slots);
    const auto pump_all = [&](int ms) {
        for (auto& c : cs)
            if (!c.closed()) c.pump_for(ms);
    };
    // One at a time while the earlier ones keep reading and pinging: a history transfer can take longer than the
    // test heartbeat timeout (TSan, loaded host), and a starved consumer would be closed (then never busy).
    const auto connect_next = [&](size_t k) {
        if (!cs[k].connect(env().port)) return false;
        const auto end = Clock::now() + std::chrono::seconds(20);
        while (!cs[k].f.history_end && !cs[k].closed() && Clock::now() < end) {
            cs[k].pump_for(10);
            for (size_t j = 0; j < k; ++j)
                if (!cs[j].closed()) cs[j].pump_for(5);
        }
        return cs[k].f.history_end;
    };
    const auto before = sd::server_details();
    for (size_t k = 0; k + 1 < slots; ++k) ASSERT_TRUE(connect_next(k));
    bool got_busy = false;
    for (int i = 0; i < 15 && !got_busy; ++i) {  // > 1 announcement period (the file is rewritten on changes)
        pump_all(20);
        got_busy = parse(busy, port, pid, inst, proc) && busy == 1;
    }
    EXPECT_FALSE(got_busy);
    ASSERT_TRUE(connect_next(slots - 1));
    for (auto& c : cs) ASSERT_FALSE(c.closed());
    // a consumer of this case closed by the server for silence, or replaced, would make it never busy
    EXPECT_EQ(sd::server_details().heartbeat_timeouts, before.heartbeat_timeouts);
    EXPECT_EQ(sd::server_details().connections_replaced, before.connections_replaced);
    for (int i = 0; i < 100 && !got_busy; ++i) {
        pump_all(20);
        got_busy = parse(busy, port, pid, inst, proc) && busy == 1;
    }
    EXPECT_TRUE(got_busy);

    // Multicast (loopback only in tests). Receiving loopback multicast depends on the host's
    // network configuration (e.g. Linux "lo" has no MULTICAST flag), so a missing datagram is
    // reported but does not fail the test; a received one must be a correct announcement.
    {
        uint32_t group = 0;
        sd::net::parse_ipv4(proto::kDiscoveryGroup, group);
        sd::net::Socket rx;
        if (!sd::net::open_multicast_receiver(group, proto::kDiscoveryPort, 0x7F000001u, rx)) {
            SVKT_NOTE("multicast receiver could not be opened on loopback; announcement not verified");
        } else {
            bool received = false;
            std::vector<uint8_t> dg(2048);
            const auto t_end = Clock::now() + std::chrono::milliseconds(3500);
            while (!received && Clock::now() < t_end) {
                pump_all(20 / static_cast<int>(slots) + 1);
                const long n = sd::net::recv_timeout(rx.get(), dg.data(), dg.size(), 50);
                if (n < 8 || std::memcmp(dg.data(), proto::kAnnounceMagic, 8) != 0) continue;
                proto::Reader r(dg.data() + 8, static_cast<size_t>(n) - 8);
                r.u16();
                const uint16_t mport = r.u16();
                r.u32();
                const uint64_t minst = r.u64();
                const uint8_t mbusy = r.u8();
                if (minst != svkt::instance_id()) continue;  // another producer on this host
                received = true;
                EXPECT_EQ(mport, e.port);
                EXPECT_EQ(mbusy, 1);
            }
            if (!received) SVKT_NOTE("no loopback multicast announcement received within 3.5 s (host configuration)");
        }
    }
    for (auto& c : cs) c.bye();
    pump_all(50);
    wait_disconnected();
}

// discovery: multicast announcements go out only on the interface the server is bound to
TEST(Server, DiscoveryMulticastAnnouncementsGoOutOnlyOnTheInterfaceTheServerIsBoundTo) {
    // A producer restricted to loopback (bind_address 127.0.0.1) must not announce itself (host
    // name, process, pid, port, machine id) on the network; one bound to one NIC only there.
    EXPECT_EQ(sd::announce_interface_for_bind("0.0.0.0"), 0u);
    EXPECT_EQ(sd::announce_interface_for_bind(""), 0x7F000001u);  // (refused by listen_tcp: never the network)
    EXPECT_EQ(sd::announce_interface_for_bind("127.0.0.1"), 0x7F000001u);
    EXPECT_EQ(sd::announce_interface_for_bind("127.4.5.6"), 0x7F000001u);
    EXPECT_EQ(sd::announce_interface_for_bind("192.0.2.17"), 0xC0000211u);
    ASSERT_TRUE(env().ok);
    sd::AnnounceInfo info;
    info.tcp_port = 1;
    info.pid = sd::os::process_id();
    info.instance_id = 0x5EED00000000B1D0ull;  // not this process's: its own registry file is untouched
    info.process_name = "svkt_server_test_bind";
    // 192.0.2.17 (TEST-NET-1) is on no interface: selecting it fails, so nothing is sent at all (in
    // particular not through the default route).
    for (const char* bind : {"127.0.0.1", "192.0.2.17"}) {
        SCOPED_TRACE(bind);
        sd::Discovery d;
        d.start(info, true, sd::announce_interface_for_bind(bind), sd::registry_for_bind(bind));
        ASSERT_TRUE(d.running());
        // The registry file only where local consumers connect to it, 127.0.0.1 (PROTOCOL 7.2): a server bound
        // to one interface's address would be listed there and refused.
        EXPECT_EQ(fs::exists(sd::registry_file_path(info.instance_id)), sd::registry_for_bind(bind));
        EXPECT_EQ(d.registry_path().empty(), !sd::registry_for_bind(bind));
        d.tick(1);
        d.set_busy(true);  // a state change rewrites an existing file only
        EXPECT_EQ(fs::exists(sd::registry_file_path(info.instance_id)), sd::registry_for_bind(bind));
        EXPECT_EQ(d.interfaces(), std::vector<uint32_t>{sd::announce_interface_for_bind(bind)});
        d.stop();
        EXPECT_FALSE(fs::exists(sd::registry_file_path(info.instance_id)));
    }
}

// discovery: the defaults keep a producer off the network; multicast is opt-out
TEST(Server, DiscoveryTheDefaultsKeepAProducerOffTheNetworkAndMulticastIsOptOut) {
    // Loopback listener, registry file and multicast on loopback only: nothing listens on or is announced to the
    // network unless the application asks for it (the stream is neither authenticated nor encrypted).
    const svkt::Config def;
    EXPECT_EQ(def.bind_address, "127.0.0.1");
    EXPECT_TRUE(def.enable_discovery);
    EXPECT_TRUE(def.discovery_multicast);
    EXPECT_EQ(sd::announce_interface_for_bind(def.bind_address), 0x7F000001u);
    // Opted out (discovery_multicast = false): registry file only, nothing is sent even for 0.0.0.0.
    ASSERT_TRUE(env().ok);
    sd::AnnounceInfo info;
    info.tcp_port = 1;
    info.pid = sd::os::process_id();
    info.instance_id = 0x5EED00000000B1D1ull;  // not this process's
    info.process_name = "svkt_server_test_nomc";
    sd::Discovery d;
    d.start(info, false, sd::announce_interface_for_bind("0.0.0.0"));
    ASSERT_TRUE(d.running());
    EXPECT_FALSE(d.multicast());
    EXPECT_TRUE(fs::exists(sd::registry_file_path(info.instance_id)));  // local consumers still find it
    d.tick(1);
    d.tick(2000000000ull);
    EXPECT_TRUE(d.interfaces().empty());  // tick() never got as far as choosing interfaces to send on
    d.stop();
    EXPECT_FALSE(fs::exists(sd::registry_file_path(info.instance_id)));
}

// a consumer that floods Pings without reading cannot grow the producer's output buffer
TEST(Server, AConsumerThatFloodsPingsWithoutReadingCannotGrowTheProducersOutputBuffer) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    const uint64_t dropped0 = sd::server_details().control_replies_dropped;
    std::vector<uint8_t> pings;
    {
        proto::Writer w(pings);
        for (int i = 0; i < 4096; ++i) {
            size_t t = w.begin_message(proto::Msg::Ping);
            w.u64(static_cast<uint64_t>(i));
            w.u64(0);
            w.end_message(t);
        }
    }
    // ~48 MB of Pings, never reading: the Pongs alone would be ~100 MB.
    bool sent = true;
    for (int i = 0; i < 560 && sent; ++i) sent = a.send(pings);
    ASSERT_TRUE(sent);
    const auto t_end = Clock::now() + std::chrono::seconds(10);
    while (sd::server_details().control_replies_dropped == dropped0 && Clock::now() < t_end)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const sd::ServerDetails d = sd::server_details();
    SCOPED_TRACE(::testing::Message() << "out_buffer_peak " << d.out_buffer_peak << " replies dropped "
                                      << d.control_replies_dropped - dropped0);
    EXPECT_GT(d.control_replies_dropped, dropped0);
    EXPECT_LT(d.out_buffer_peak, (28u << 20));
    EXPECT_TRUE(svkt::stats().client_connected);  // still pinging: kept (PROTOCOL 3 backpressure path)

    // Reading, but slower than the Pongs are generated: the backlog stays full while the consumer keeps reading,
    // so the bytes already sent must not accumulate in the buffer either.
    const uint64_t rx0 = a.bytes_received;
    const auto t_read_end = Clock::now() + std::chrono::seconds(10);
    while (a.bytes_received - rx0 < (40u << 20) && Clock::now() < t_read_end && !a.closed()) {
        for (int i = 0; i < 2 && sent; ++i) sent = a.send(pings);  // ~370 KB of Pongs per 64 KiB read
        a.receive_some(1, 64 * 1024);
    }
    const sd::ServerDetails d2 = sd::server_details();
    SVKT_NOTE("read while flooding: " << a.bytes_received - rx0 << " bytes, out_buffer_peak " << d2.out_buffer_peak
                                      << ", replies dropped " << d2.control_replies_dropped - dropped0);
    EXPECT_GE(a.bytes_received - rx0, (16u << 20));
    EXPECT_LT(d2.out_buffer_peak, (28u << 20));

    // Reading again: the stream is intact and replies resume once the backlog has drained (Pings that arrive
    // while it is full get no Pong).
    bool pong = false;
    for (uint64_t token = 0x5151; token < 0x5151 + 40 && !pong && !a.closed(); ++token) {
        a.ping(token);
        pong = a.pump_until(
            [token](const File& x) {
                for (const auto& p : x.pongs)
                    if (p.token == token) return true;
                return false;
            },
            500);
    }
    EXPECT_TRUE(pong);
    check_clean(a.f);
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

// oversized consumer messages are skipped like unknown types
TEST(Server, OversizedConsumerMessagesAreSkippedLikeUnknownTypes) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    std::vector<uint8_t> big;
    proto::Writer w(big);
    for (size_t n : {size_t(200) * 1024, size_t(3) << 20}) {
        size_t t = w.begin_message(static_cast<proto::Msg>(0xEE));
        for (size_t i = 0; i < n; ++i) w.u8(static_cast<uint8_t>(i));
        w.end_message(t);
    }
    // a known type with unknown trailing bytes beyond the buffering limit is skipped too
    {
        size_t t = w.begin_message(proto::Msg::SetStreamLevel);
        w.u8(0);
        for (size_t i = 0; i < 300 * 1024; ++i) w.u8(0x5A);
        w.end_message(t);
    }
    ASSERT_TRUE(a.send(big));
    a.ping(0x6262);
    EXPECT_TRUE(a.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 0x6262) return true;
            return false;
        },
        10000));
    EXPECT_FALSE(a.closed());
    EXPECT_TRUE(a.f.error_msgs.empty());
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

// an exception on the server thread drops the connection, not the application
TEST(Server, AnExceptionOnTheServerThreadDropsTheConnectionNotTheApplication) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    const uint64_t ex0 = sd::server_details().exceptions;
    sd::ServerTestHooks h = test_hooks();
    h.throw_in_handshake = true;  // std::bad_alloc after the history snapshot was taken
    sd::server_set_test_hooks(h);
    {
        Consumer a;
        a.auto_ping = false;
        ASSERT_TRUE(a.connect(env().port));
        a.pump_until([](const File&) { return false; }, 3000);
        EXPECT_TRUE(a.closed());
        EXPECT_FALSE(a.f.history_end);
    }
    sd::server_set_test_hooks(test_hooks());
    EXPECT_EQ(sd::server_details().exceptions, ex0 + 1);
    EXPECT_EQ(svkt::stats().port, env().port);
    wait_disconnected();
    Consumer b;
    ASSERT_TRUE(connect_history(b));
    check_clean(b.f);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

// an allocation failure while a save job is built does not block later saves
TEST(Server, AnAllocationFailureWhileASaveJobIsBuiltDoesNotBlockLaterSaves) {
    Env& e = env();
    ASSERT_TRUE(e.ok);
    wait_disconnected();
    std::error_code ec;
    fs::remove_all(e.save_dir, ec);
    const uint64_t ex0 = sd::server_details().exceptions;
    sd::ServerTestHooks h = test_hooks();
    // std::bad_alloc where the request's tag is copied into the job. (The hook was added with the fix; the test
    // failed against the old order only because the hook was placed at the old copy site, after the busy flag.)
    h.throw_in_save_job = true;
    sd::server_set_test_hooks(h);
    {
        Consumer a;
        ASSERT_TRUE(connect_history(a));
        a.save_request(1, 0, "doomed");
        a.pump_until([](const File&) { return false; }, 2000);
        EXPECT_TRUE(a.closed());  // the exception boundary dropped the connection
    }
    sd::server_set_test_hooks(test_hooks());
    EXPECT_EQ(sd::server_details().exceptions, ex0 + 1);
    wait_disconnected();
    Consumer b;
    ASSERT_TRUE(connect_history(b));
    b.pump_for(1100);  // (rate limit, in case the failed request counted as a start)
    b.save_request(2, 0, "after");
    ASSERT_TRUE(b.pump_until([](const File& x) { return !x.responses.empty(); }, 20000));
    ASSERT_EQ(b.f.responses.size(), 1);
    SCOPED_TRACE(b.f.responses[0].message);
    EXPECT_EQ(b.f.responses[0].status, static_cast<uint8_t>(proto::ResponseStatus::Ok));
    check_clean(b.f);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
    fs::remove_all(e.save_dir, ec);
}

namespace {
// Moves the calling thread's record sequence counter (owner-thread state) close to the 40-bit wrap, and its seq
// floor with it, as if it had recorded that many records and closed a chunk after the last (a consumer connecting
// now takes the floor as the thread's cursor; it must not lie 2^40 - 60 below the next seq).
// (Runs on worker threads: no test assertions here.)
bool set_my_seq(uint64_t seq) {
    sd::Global* g = sd::G();
    const uint64_t track = svkt::detail::current_track();
    if (!g || track == 0) return false;
    sd::ThreadSlot& t = g->slots[track & (sd::kMaxThreadsLimit - 1)];
    t.seq = seq;
    t.seq_floor.store(seq, std::memory_order_release);
    return true;
}
}  // namespace

// record seq numbers wrapping at 2^40 are streamed without loss
TEST(Server, RecordSeqNumbersWrappingAt240AreStreamedWithoutLoss) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    constexpr uint64_t kWrap = 1ull << 40;
    Latch h_done, l_ready, go, exit_latch;
    std::atomic<int> finished{0}, seq_set{0};
    // Its records cross the wrap before the consumer connects (history), then continue live.
    std::thread th([&] {
        svkt::register_thread("wrap history");
        seq_set.fetch_add(set_my_seq(kWrap - 60) ? 1 : 0);
        for (int i = 0; i < 100; ++i) {
            SVKT_ZONE("wrap_h");
        }
        h_done.open();
        go.wait();
        for (int i = 0; i < 100; ++i) {
            SVKT_ZONE("wrap_h2");
        }
        finished.fetch_add(1);
        exit_latch.wait();
    });
    // Wraps while the connection is open.
    std::thread tl([&] {
        svkt::register_thread("wrap live");
        seq_set.fetch_add(set_my_seq(kWrap - 60) ? 1 : 0);
        l_ready.open();
        go.wait();
        for (int i = 0; i < 200; ++i) {
            SVKT_ZONE("wrap_l");
        }
        finished.fetch_add(1);
        exit_latch.wait();
    });
    h_done.wait();
    l_ready.wait();
    EXPECT_EQ(seq_set.load(), 2);
    Consumer c;
    ASSERT_TRUE(connect_history(c));
    go.open();
    while (finished.load() < 2) std::this_thread::yield();
    EXPECT_TRUE(c.pump_until(
        [](const File& x) { return count_zones(x, "wrap_h2") == 100 && count_zones(x, "wrap_l") == 200; }, 5000));
    EXPECT_EQ(count_zones(c.f, "wrap_h"), 100);
    EXPECT_EQ(count_zones(c.f, "wrap_h2"), 100);
    EXPECT_EQ(count_zones(c.f, "wrap_l"), 200);
    const uint64_t t1 = track_by_name(c.f, "wrap history");
    const uint64_t t2 = track_by_name(c.f, "wrap live");
    for (const auto& d : c.f.dropped) {
        EXPECT_NE(d.src, t1);
        EXPECT_NE(d.src, t2);
    }
    check_clean(c.f);
    exit_latch.open();
    th.join();
    tl.join();
    c.bye();
    c.pump_for(200);
    wait_disconnected();
}

#if !defined(_WIN32)
// accept() out of descriptors does not make the server thread spin
TEST(Server, AcceptOutOfDescriptorsDoesNotMakeTheServerThreadSpin) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    rlimit old{};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &old), 0);
    // Fill the descriptor table up to a lowered limit, then free exactly one descriptor for the client socket.
    size_t open_fds = 0;
    for (const auto& e : fs::directory_iterator("/proc/self/fd")) {
        (void)e;
        ++open_fds;
    }
    rlimit low = old;
    low.rlim_cur = std::min<rlim_t>(old.rlim_cur, static_cast<rlim_t>(open_fds + 64));
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &low), 0);
    std::vector<int> fillers;
    for (;;) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) break;
        fillers.push_back(fd);
    }
    ASSERT_FALSE(fillers.empty());
    ::close(fillers.back());
    fillers.pop_back();
    const sd::ServerDetails d0 = sd::server_details();
    Consumer a;
    a.auto_ping = false;
    const bool connected = a.connect(env().port, false);  // the server's accept() now fails with EMFILE
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const sd::ServerDetails d1 = sd::server_details();
    for (int fd : fillers) ::close(fd);
    setrlimit(RLIMIT_NOFILE, &old);
    ASSERT_TRUE(connected);
    SCOPED_TRACE(::testing::Message() << "iterations " << d1.loop_iterations - d0.loop_iterations << " accept errors "
                                      << d1.accept_errors - d0.accept_errors);
    EXPECT_GT(d1.accept_errors, d0.accept_errors);
    EXPECT_LT(d1.loop_iterations - d0.loop_iterations, 200);  // a spinning thread does 100k+ in 600 ms
    // descriptors are available again: the pending connection is accepted
    const auto t_end = Clock::now() + std::chrono::seconds(3);
    while (sd::server_details().connections_accepted == d1.connections_accepted && Clock::now() < t_end)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_GT(sd::server_details().connections_accepted, d1.connections_accepted);
    a.disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    wait_disconnected();
}

// registry file is never written through a planted symlink
TEST(Server, RegistryFileIsNeverWrittenThroughAPlantedSymlink) {
    ASSERT_TRUE(env().ok);
    const fs::path dir = temp_path("reg_symlink");
    fs::create_directories(dir);
    const fs::path victim = dir / "victim.txt";
    {
        std::FILE* f = std::fopen(victim.c_str(), "wb");
        ASSERT_TRUE(f);
        std::fputs("precious", f);
        std::fclose(f);
    }
    const uint64_t inst = 0x5EC0DE0000000001ull;
    const std::string reg = sd::registry_file_path(inst);
    std::error_code ec;
    fs::remove(reg, ec);
    fs::remove(reg + ".tmp", ec);
    ASSERT_EQ(::symlink(victim.c_str(), (reg + ".tmp").c_str()), 0);
    sd::Discovery disc;
    sd::AnnounceInfo info;
    info.instance_id = inst;
    info.tcp_port = 1;
    info.process_name = "symlink test";
    disc.start(info, false);
    const std::vector<uint8_t> v = read_all(victim.string());
    EXPECT_EQ(std::string(v.begin(), v.end()), "precious");
    const std::vector<uint8_t> ann = read_all(reg);
    EXPECT_TRUE((ann.size() > 8 && std::memcmp(ann.data(), proto::kAnnounceMagic, 8) == 0));
    EXPECT_FALSE(fs::is_symlink(fs::symlink_status(reg, ec)));
    disc.stop();
    EXPECT_FALSE(fs::exists(reg));
    fs::remove(reg + ".tmp", ec);
}

// default save directory is private to the user
TEST(Server, DefaultSaveDirectoryIsPrivateToTheUser) {
    const std::string def = sd::default_save_directory();
    EXPECT_NE(def.find("svkt-" + std::to_string(::geteuid())), std::string::npos);
    const fs::path base = temp_path("private_save");
    fs::create_directories(base);
    // created 0700
    const fs::path p1 = base / "new";
    std::string err;
    ASSERT_TRUE(sd::prepare_save_directory(p1.string(), true, &err));
    struct stat st;
    ASSERT_EQ(::lstat(p1.c_str(), &st), 0);
    EXPECT_EQ((st.st_mode & 0777), 0700);
    // an existing permissive directory of ours is made private
    const fs::path p2 = base / "open";
    fs::create_directories(p2);
    ::chmod(p2.c_str(), 0777);
    ASSERT_TRUE(sd::prepare_save_directory(p2.string(), true, &err));
    ASSERT_EQ(::lstat(p2.c_str(), &st), 0);
    EXPECT_EQ((st.st_mode & 0777), 0700);
    // a symlink (to a directory someone else could control) is refused
    const fs::path p3 = base / "link";
    std::error_code ec;
    fs::remove(p3, ec);
    ASSERT_EQ(::symlink(p2.c_str(), p3.c_str()), 0);
    EXPECT_FALSE(sd::prepare_save_directory(p3.string(), true, &err));
    EXPECT_NE(err.find("symbolic link"), std::string::npos);
    // configured directories are used as they are
    EXPECT_TRUE(sd::prepare_save_directory(p3.string(), false, &err));
}
#endif

// Chrome JSON export does not depend on the C locale; thread metadata uses the TrackDef key names
TEST(Server, ChromeJSONExportDoesNotDependOnTheCLocaleThreadMetadataUsesTheTrackDefKeyNames) {
    ASSERT_TRUE(env().ok);
    {
        SVKT_ZONE("locale_zone").arg("locale_ratio", 0.25);
        SVKT_PLOT("locale_gain", 1.5);
    }
    const std::string path = (fs::path(env().dir) / "locale.json").string();
    std::error_code ec;
    fs::remove(path, ec);
    bool exported = false, comma = false;
    {
        CommaDecimalLocale cl;  // the export runs on this thread
        comma = cl.ok();
        exported = svkt::export_chrome_json(path.c_str());
    }
    if (!comma) SVKT_NOTE("no comma-decimal locale installed: this run exported in the C locale only");
    ASSERT_TRUE(exported);
    const std::vector<uint8_t> bytes = read_all(path);
    const std::string text(bytes.begin(), bytes.end());
    json::Value root;
    std::string err;
    ASSERT_TRUE(json::parse(text, root, err)) << err;
    const json::Value* evs = root.get("traceEvents");
    ASSERT_TRUE(evs);
    bool gain = false, ratio = false, os_thread = false;
    size_t thread_meta = 0;
    for (const json::Value& e : evs->arr) {
        const json::Value* a = e.get("args");
        if (e.s("ph") == "C" && e.s("name") == "locale_gain" && a && a->get("locale_gain"))
            gain = a->get("locale_gain")->type == json::Value::Number && a->get("locale_gain")->num == 1.5;
        if (e.s("ph") == "X" && e.s("name") == "locale_zone" && a && a->get("locale_ratio"))
            ratio = a->get("locale_ratio")->type == json::Value::Number && a->get("locale_ratio")->num == 0.25;
        if (e.s("ph") == "M" && e.s("name") == "thread_name") {
            ++thread_meta;
            ASSERT_TRUE(a);
            const std::string kind = a->s("track_kind");
            EXPECT_TRUE((kind == "thread" || kind == "fiber" || kind == "custom"));
            const json::Value* tid = a->get("os_thread_id");
            ASSERT_TRUE(tid);
            EXPECT_EQ(tid->type, json::Value::Number);
            if (kind == "thread" && tid->num > 0) os_thread = true;
            EXPECT_EQ(a->s("track_id").rfind("0x", 0), 0);
            EXPECT_FALSE(a->get("kind"));
            EXPECT_FALSE(a->get("os_tid"));
        }
    }
    EXPECT_TRUE(gain);
    EXPECT_TRUE(ratio);
    EXPECT_GT(thread_meta, 0);
    EXPECT_TRUE(os_thread);
}

namespace {
// Decodes the complete messages in a Streamer's output buffer (framed messages, no stream header) into f.
void feed(File& f, std::vector<uint8_t>& out) {
    size_t off = 0;
    while (out.size() - off >= 4) {
        uint32_t size;
        std::memcpy(&size, out.data() + off, 4);
        if (out.size() - off - 4 < size) break;
        svkt::proto::Reader m(out.data() + off + 4, size);
        decode_message(f, m, size);
        off += 4 + size;
    }
    out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(off));
}

void finish_history(sd::Streamer& st, File& f) {
    for (int i = 0; i < 1000 && st.in_history(); ++i) {
        st.pump(64u << 20);
        feed(f, st.out());
    }
}

// Live passes as the server runs them (track maintenance about every 10th pass here, or every `maint_every`th).
void live_passes(sd::Streamer& st, File& f, int n, int maint_every = 10) {
    for (int i = 0; i < n; ++i) {
        st.pump(64u << 20);
        feed(f, st.out());
        if (i % maint_every == maint_every - 1) {
            st.track_maintenance();
            feed(f, st.out());
        }
    }
}

template <int kLevel>
void exit_rec_zones(int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE("exit_rec", static_cast<svkt::Level>(kLevel));
    }
}

// A thread records `pre` zones (streamed while it runs), then 10 more, and exits; another thread then overruns
// tier 0 before the streamer gets to the exited thread's last chunk.
void exited_thread_scenario(int level, int pre, int maint_every = 10) {
    sd::Global* g = sd::G();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(g));
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    SVKT_THROW_ON_FAILURE(EXPECT_FALSE(st.in_history()));
    live_passes(st, f, 2);

    Latch pre_done, go_rest, filler_go;
    std::atomic<uint64_t> wtrack{0};
    auto zones = [level](int n) {
        if (level == static_cast<int>(svkt::Level::Important)) exit_rec_zones<2>(n);
        else exit_rec_zones<0>(n);
    };
    std::thread w([&] {
        svkt::register_thread("exit-recovery writer");
        zones(pre);
        wtrack.store(sd::current_track());
        pre_done.open();
        go_rest.wait();
        zones(10);
    });
    // Started before w exits, so that it never takes over w's thread slot.
    std::thread filler([&] {
        svkt::set_thread_name("exit-recovery filler");
        filler_go.wait();
        for (int i = 0; i < 1000000; ++i) {
            SVKT_ZONE("exit_filler", svkt::Level::Detail);  // discarded when leaving tier 0
        }
    });
    pre_done.wait();
    const uint64_t tr = wtrack.load();
    SVKT_THROW_ON_FAILURE(EXPECT_NE(tr, 0));
    if (pre) {
        live_passes(st, f, 2);  // the first records are streamed: the source has a cursor
        st.track_maintenance();
    }
    go_rest.open();
    w.join();
    st.track_maintenance();  // sees the thread ended
    feed(f, st.out());
    const uint64_t drops0 = sd::G()->chunks_dropped.load(), lost0 = sd::G()->events_lost_demote.load();
    filler_go.open();  // pushes w's last chunk out of tier 0 (4 MiB) many times over
    filler.join();
    const uint64_t drops = sd::G()->chunks_dropped.load() - drops0;
    const uint64_t lost_demote = sd::G()->events_lost_demote.load() - lost0;
    live_passes(st, f, 40, maint_every);
    check_clean(f);

    uint64_t received = 0, dropped = 0, dropped_msgs = 0;
    for (const auto& z : f.zones) received += z.track == tr && f.name_of(z) == "exit_rec";
    for (const auto& d : f.dropped)
        if (d.src == tr) {
            dropped += d.count;
            ++dropped_msgs;
            EXPECT_LE(d.t_from, d.t_to);
        }
    SCOPED_TRACE(::testing::Message() << "level " << level << " pre " << pre << ": received " << received << " dropped "
                                      << dropped << " chunks dropped undemoted during the overrun " << drops
                                      << ", records lost mid-demotion " << lost_demote << ", recovery scans "
                                      << st.counters().recovery_scans << " recovered "
                                      << st.counters().records_recovered);
    EXPECT_EQ(received + dropped, static_cast<uint64_t>(pre) + 10);
    if (level == static_cast<int>(svkt::Level::Important)) {
        // Retained in tier 1: recovered - unless the producer lost them while demoting them (an application
        // thread's bounded demotion copy gave up under contention). Such records are counted in
        // events_lost_demote, and w is the only writer here whose records qualify for tier 1 (the filler's are
        // Detail), so w's Dropped records are at most that count; chunks dropped without demotion
        // (chunks_dropped) are not in it, so the bound only holds without those.
        if (drops == 0) {
            EXPECT_LE(dropped, lost_demote);
        }
    } else {
        EXPECT_EQ(received, static_cast<uint64_t>(pre));  // Detail records do not leave tier 0
        EXPECT_EQ(dropped_msgs, 1);
    }
    EXPECT_EQ(f.track_end_count[tr], 1);  // once, after its records (check_clean: nothing of it follows)
    st.stop();
}

// Spawns short-lived recording threads until `track`'s thread slot holds another thread (the track then lives on
// in the graveyard only). Returns false if that never happened.
bool churn_threads_until_reused(uint64_t track) {
    sd::Global* g = sd::G();
    const sd::ThreadSlot& s = g->slots[track & (sd::kMaxThreadsLimit - 1)];
    for (uint32_t i = 0; i < 8 * g->max_threads; ++i) {
        if (s.ctx.track.load() != track) return true;
        std::thread([] { SVKT_INSTANT("slot_churn", svkt::Level::Detail); }).join();
    }
    return s.ctx.track.load() != track;
}

// Records of `src` received (zones + instants) and lost (Dropped counts).
void account_src(const File& f, uint64_t src, uint64_t& received, uint64_t& dropped, uint64_t& dropped_msgs) {
    received = dropped = dropped_msgs = 0;
    for (const auto& z : f.zones) received += z.track == src;
    for (const auto& in : f.instants) received += in.track == src;
    for (const auto& d : f.dropped)
        if (d.src == src) {
            dropped += d.count;
            ++dropped_msgs;
            EXPECT_LE(d.t_from, d.t_to);
        }
}

// Fills tier 0 (4 MiB) many times over with Detail zones, which no lower tier retains.
void overrun_tier0(const char* thread_name) {
    std::thread filler([thread_name] {
        svkt::set_thread_name(thread_name);
        for (int i = 0; i < 1000000; ++i) {
            SVKT_ZONE("tier0_overrun", svkt::Level::Detail);
        }
    });
    filler.join();
}
}  // namespace

// ---------------------------------------------------------------------------------------
// Fiber metadata in connect histories and live streams (DESIGN 1.8)
// ---------------------------------------------------------------------------------------
namespace {
// Destroys `n` fibers without records until `track`'s table slot holds another fiber (next-fit reuse:
// about max_fibers creations). Returns false if that never happened.
bool churn_until_reused(uint64_t track) {
    sd::Global* g = sd::G();
    for (uint32_t i = 0; i < 8 * g->max_fibers; ++i) {
        if (!sd::lookup_track(*g, track).known) return true;
        svkt::Fiber f2("churn");
    }
    return !sd::lookup_track(*g, track).known;
}
}  // namespace

// connect history: a dead fiber whose slot was reused is defined from its FiberEnd, ended and forgotten
TEST(Server, ConnectHistoryADeadFiberWhoseSlotWasReusedIsDefinedFromItsFiberEndEndedAndForgotten) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    ASSERT_TRUE(g);
    uint64_t dead = 0, parent = 0;
    {
        svkt::Fiber f("short-lived fiber");
        dead = f.track_id();
        parent = sd::current_track();
        SVKT_FIBER_ZONE(f, "dead_fiber_zone");
    }
    ASSERT_NE(dead, 0);
    ASSERT_TRUE(churn_until_reused(dead));  // the fiber table has nothing about it any more

    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_FALSE(st.in_history());
    check_clean(f);
    ASSERT_EQ(f.tracks.count(dead), 1);
    EXPECT_EQ(f.tracks.at(dead).name, "short-lived fiber");  // from its FiberEnd record
    EXPECT_EQ(f.tracks.at(dead).parent, parent);
    EXPECT_NE(f.tracks.at(dead).t_create, 0);
    ASSERT_EQ(f.track_end.count(dead), 1);
    EXPECT_NE(f.track_end.at(dead), 0);  // its destruction tick
    for (const auto& z : f.zones)
        if (z.track == dead) {
            EXPECT_LE(z.t1, f.track_end.at(dead));
        }
    EXPECT_EQ(st.encoder().tracks().count(dead), 0);  // ended at history end and forgotten
    st.stop();
}

// connect history: a dead fiber without FiberEnd and a reused slot is ended (TrackEnd t = 0)
TEST(Server, ConnectHistoryADeadFiberWithoutFiberEndAndAReusedSlotIsEndedTrackEndT0) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    uint64_t dead = 0;
    {
        svkt::Fiber f("lost metadata fiber");
        dead = f.track_id();
        {
            SVKT_FIBER_ZONE(f, "lost_meta_zone");
        }
        f.context()->levels_seen.store(0);  // as if its FiberEnd record had been lost
    }
    ASSERT_TRUE(churn_until_reused(dead));
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    check_clean(f);
    ASSERT_EQ(f.tracks.count(dead), 1);
    EXPECT_EQ(f.tracks.at(dead).name.rfind("fiber ", 0), 0);  // nothing known: fallback name
    ASSERT_EQ(f.track_end.count(dead), 1);                    // its slot holds another fiber: provably ended
    EXPECT_EQ(f.track_end.at(dead), 0);                       // at an unknown time
    st.stop();
}

// live stream: a fiber destroyed while connected is ended with its time; a late record re-defines it named
TEST(Server, LiveStreamAFiberDestroyedWhileConnectedIsEndedWithItsTimeALateRecordReDefinesItNamed) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_FALSE(st.in_history());
    static constinit svkt::SourceLoc late_loc{"late_fiber_zone", "f", "test_server.cpp", 1, 0, svkt::Level::Normal};
    uint64_t track = 0;
    sd::ZoneState late;
    {
        svkt::Fiber fb("live fiber");
        track = fb.track_id();
        {
            SVKT_FIBER_ZONE(fb, "live_fiber_zone");
        }
        // A zone of the fiber that ends after the fiber (and after its slot was reused): a record that
        // arrives after the fiber was ended and forgotten.
        sd::zone_begin_fiber(late, late_loc, fb);
    }
    live_passes(st, f, 10);  // records + FiberEnd streamed, TrackEnd(t_end) at a maintenance
    check_clean(f);
    ASSERT_EQ(f.tracks.count(track), 1);
    EXPECT_EQ(f.tracks.at(track).name, "live fiber");
    ASSERT_EQ(f.track_end.count(track), 1);
    const uint64_t t_end = f.track_end.at(track);
    EXPECT_NE(t_end, 0);
    EXPECT_EQ(st.encoder().tracks().count(track), 0);
    ASSERT_TRUE(churn_until_reused(track));
    const size_t defs = f.trackdefs_received;
    sd::zone_end(late);
    live_passes(st, f, 10);
    check_clean(f);
    EXPECT_GT(f.trackdefs_received, defs);             // defined again ...
    EXPECT_EQ(f.tracks.at(track).name, "live fiber");  // ... with its real name (live ended-fiber cache)
    EXPECT_EQ(count_zones(f, "late_fiber_zone"), 1);
    ASSERT_EQ(f.track_end.count(track), 1);
    EXPECT_EQ(f.track_end.at(track), t_end);
    st.stop();
}

// live stream: SetStreamLevel(Critical) still defines and ends fibers referenced by Critical records
TEST(Server, LiveStreamSetStreamLevelCriticalStillDefinesAndEndsFibersReferencedByCriticalRecords) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    st.set_min_level(3);  // (start() resets it, like a new connection)
    File f;
    finish_history(st, f);
    uint64_t track = 0;
    {
        svkt::Fiber fb("critical fiber");
        track = fb.track_id();
        svkt::FiberScope in(fb);
        {
            SVKT_ZONE("normal_in_critical_fiber");
        }
        SVKT_INSTANT("critical_in_fiber", svkt::Level::Critical);
    }
    live_passes(st, f, 10);
    check_clean(f);
    EXPECT_EQ(count_instants(f, "critical_in_fiber"), 1);
    EXPECT_EQ(count_zones(f, "normal_in_critical_fiber"), 0);
    ASSERT_EQ(f.tracks.count(track), 1);
    EXPECT_EQ(f.tracks.at(track).name, "critical fiber");
    ASSERT_EQ(f.track_end.count(track), 1);
    EXPECT_NE(f.track_end.at(track), 0);
    st.stop();
}

// live stream: an untracked alive fiber (table full) is never ended while alive
TEST(Server, LiveStreamAnUntrackedAliveFiberTableFullIsNeverEndedWhileAlive) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    std::vector<std::unique_ptr<svkt::Fiber>> fill;
    std::unique_ptr<svkt::Fiber> untracked;
    for (uint32_t i = 0; i < 2 * g->max_fibers + 8 && !untracked; ++i) {
        auto fb = std::make_unique<svkt::Fiber>("filler");
        if (sd::fiber_track_slot(fb->track_id()) == sd::kFiberNoSlot) untracked = std::move(fb);
        else fill.push_back(std::move(fb));
    }
    ASSERT_TRUE(untracked);
    EXPECT_GE(g->untracked_fibers.load(), 1);
    const uint64_t ut = untracked->track_id();
    for (int round = 0; round < 3; ++round) {
        {
            SVKT_FIBER_ZONE(*untracked, "untracked_zone");
        }
        live_passes(st, f, 20);
    }
    check_clean(f);
    EXPECT_EQ(count_zones(f, "untracked_zone"), 3);
    EXPECT_EQ(f.track_end.count(ut), 0);  // alive: never ended (no flapping)
    untracked.reset();
    fill.clear();
    live_passes(st, f, 20);
    check_clean(f);
    ASSERT_EQ(f.track_end.count(ut), 1);  // from its FiberEnd record
    EXPECT_NE(f.track_end.at(ut), 0);
    EXPECT_EQ(f.tracks.at(ut).name.rfind("fiber ", 0), 0);
    st.stop();
}

// an exited thread's records recycled out of tier 0 before streaming are recovered or reported
TEST(Server, AnExitedThreadsRecordsRecycledOutOfTier0BeforeStreamingAreRecoveredOrReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    for (int level : {static_cast<int>(svkt::Level::Important), static_cast<int>(svkt::Level::Detail)})
        for (int pre : {0, 5}) exited_thread_scenario(level, pre);
}

// an exited thread's TrackEnd waits until the gap at its end is recovered
TEST(Server, AnExitedThreadsTrackEndWaitsUntilTheGapAtItsEndIsRecovered) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    // Track maintenance after every pass: it runs between the pass that resolves the exit (and opens the gap) and
    // the pass that recovers it.
    for (int pre : {0, 5}) exited_thread_scenario(static_cast<int>(svkt::Level::Important), pre, 1);
}

// connect history: a thread that exits after the snapshot cut is ended after its live records
TEST(Server, ConnectHistoryAThreadThatExitsAfterTheSnapshotCutIsEndedAfterItsLiveRecords) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    Latch recorded, go;
    std::atomic<uint64_t> track{0};
    std::thread t([&] {
        svkt::set_thread_name("exits after the cut");
        {
            SVKT_ZONE("cut_before");
        }
        track.store(sd::current_track());
        recorded.open();
        go.wait();
        for (int i = 0; i < 10; ++i) {
            SVKT_ZONE("cut_after");
        }
    });
    recorded.wait();
    sd::Streamer st(*g);
    // The thread is alive at the cut (its first zone is in the history) and exits while the snapshot is taken,
    // before its TrackDef (with the TierCoverage) is encoded: that TrackDef finds it exited.
    struct Ctx {
        Latch* go;
        std::thread* t;
    } ctx{&go, &t};
    st.test_after_snapshot_arg = &ctx;
    st.test_after_snapshot = [](void* p) {
        Ctx* c = static_cast<Ctx*>(p);
        c->go->open();
        c->t->join();
    };
    st.start(0);
    ASSERT_FALSE(t.joinable());
    File f;
    finish_history(st, f);
    ASSERT_FALSE(st.in_history());
    live_passes(st, f, 30);
    check_clean(f);
    const uint64_t tr = track.load();
    size_t before = 0, after = 0;
    for (const auto& z : f.zones)
        if (z.track == tr) (f.name_of(z) == "cut_before" ? before : after) += 1;
    EXPECT_EQ(before, 1);
    EXPECT_EQ(after, 10);
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// a thread started after connecting and first streamed after its exit is tracked from its first record
TEST(Server, AThreadStartedAfterConnectingAndFirstStreamedAfterItsExitIsTrackedFromItsFirstRecord) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_FALSE(st.in_history());
    live_passes(st, f, 2);
    constexpr int kFirst = 5000, kRest = 10;  // kFirst: several 32 KiB chunks
    Latch first_done, go_rest;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("late starter");
        for (int i = 0; i < kFirst; ++i) {
            SVKT_ZONE("late_start", svkt::Level::Detail);
        }
        track.store(sd::current_track());
        first_done.open();
        go_rest.wait();
        for (int i = 0; i < kRest; ++i) {
            SVKT_ZONE("late_start", svkt::Level::Detail);
        }
    });
    first_done.wait();
    overrun_tier0("late starter filler");  // its closed chunks leave tier 0 unstreamed (Detail: not retained)
    go_rest.open();
    w.join();
    // No track maintenance before the first pass: the tier-0 walk meets the thread's last chunk before its exit
    // is observed.
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, track.load(), received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    EXPECT_EQ(received + dropped, static_cast<uint64_t>(kFirst + kRest));
    EXPECT_GT(dropped, 0);
    st.stop();
}

// ---------------------------------------------------------------------------------------
// Seq floors (DESIGN 1.7 "History on connect"): a thread attached before the connect with no record in the
// history still has a cursor, so its records lost from tier 0 before the live walk reached them are reported.
// ---------------------------------------------------------------------------------------
namespace {
// Zones numbered first .. first + n - 1 (arg "i": a record identity that does not depend on the tick resolution).
template <int kLevel>
void floor_zones(uint64_t first, int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE("floor_zone", static_cast<svkt::Level>(kLevel)).arg("i", first + static_cast<uint64_t>(i));
    }
}

// The indices of tr's floor zones received; false if one arrived twice.
bool floor_indices(const File& f, uint64_t tr, std::set<uint64_t>& idx) {
    bool once = true;
    for (const auto& z : f.zones) {
        if (z.track != tr || f.name_of(z) != "floor_zone") continue;
        const auto* a = f.arg(z.args, "i");
        if (!a) return false;
        once = idx.insert(a->u).second && once;
    }
    return once;
}

// [lo, hi) all in idx.
bool has_range(const std::set<uint64_t>& idx, uint64_t lo, uint64_t hi) {
    for (uint64_t i = lo; i < hi; ++i)
        if (!idx.count(i)) return false;
    return true;
}

// A thread attaches (register_thread, nothing recorded) before Streamer::start; after the cut it records kFirst
// zones, another thread overruns tier 0 (its chunks leave tier 0 unstreamed), then it records kRest more.
// during_history: the records and the overrun happen before the history is pumped out.
void attached_before_scenario(bool important, bool exits, bool during_history) {
    sd::Global* g = sd::G();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(g));
    constexpr int kFirst = 5000, kRest = 10;  // kFirst: several 32 KiB chunks
    Latch attached, go_first, first_done, go_rest, rest_done, go_exit;
    std::atomic<uint64_t> track{0};
    auto zones = [important](uint64_t first, int n) {
        if (important) floor_zones<static_cast<int>(svkt::Level::Important)>(first, n);
        else floor_zones<static_cast<int>(svkt::Level::Detail)>(first, n);
    };
    std::thread w([&] {
        svkt::register_thread("attached before the cut");
        track.store(sd::current_track());
        attached.open();
        go_first.wait();
        zones(0, kFirst);
        first_done.open();
        go_rest.wait();
        zones(kFirst, kRest);
        rest_done.open();
        if (!exits) go_exit.wait();
    });
    attached.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    if (!during_history) {
        finish_history(st, f);
        live_passes(st, f, 2);
    }
    go_first.open();
    first_done.wait();
    const uint64_t drops0 = g->chunks_dropped.load(), lost0 = g->events_lost_demote.load();
    overrun_tier0("attached before filler");
    const uint64_t drops = g->chunks_dropped.load() - drops0;
    const uint64_t lost_demote = g->events_lost_demote.load() - lost0;
    go_rest.open();
    rest_done.wait();
    if (exits) w.join();
    if (during_history) finish_history(st, f);
    EXPECT_FALSE(st.in_history());
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "important " << important << " exits " << exits << " during_history "
                                      << during_history << ": received " << received << " dropped " << dropped << " ("
                                      << msgs << " msgs), chunks dropped undemoted " << drops
                                      << ", records lost mid-demotion " << lost_demote << ", recovered "
                                      << st.counters().records_recovered);
    EXPECT_NE(tr, 0);
    EXPECT_EQ(received + dropped, static_cast<uint64_t>(kFirst + kRest));
    std::set<uint64_t> idx;
    EXPECT_TRUE(floor_indices(f, tr, idx));  // none twice
    EXPECT_EQ(idx.size(), received);
    EXPECT_TRUE(has_range(idx, kFirst, kFirst + kRest));  // recorded after the overrun: still in tier 0
    if (important) {
        // Retained in tier 1: recovered, except records the producer lost while demoting them (see
        // exited_thread_scenario for the bound).
        if (drops == 0) {
            EXPECT_LE(dropped, lost_demote);
        }
    } else {
        EXPECT_GT(dropped, 0);  // Detail records do not leave tier 0
    }
    if (exits) {
        EXPECT_EQ(f.track_end_count[tr], 1);
    }
    go_exit.open();
    if (w.joinable()) w.join();
    st.stop();
}

// A thread attaches before the cut, records kFirst Detail zones after it and exits; only then is tier 0 overrun,
// so none of its chunks (the one closed at its exit included) is left when the live walk runs: its source is
// first created from its exit (exit_source), not from a record or from a listed chunk found recycled.
void attached_before_exit_scenario() {
    sd::Global* g = sd::G();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(g));
    constexpr int kFirst = 5000;
    Latch attached, go_first;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::register_thread("attached before the cut, exits unstreamed");
        track.store(sd::current_track());
        attached.open();
        go_first.wait();
        floor_zones<static_cast<int>(svkt::Level::Detail)>(0, kFirst);
    });
    attached.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);  // (its writing chunk is empty)
    go_first.open();
    w.join();
    overrun_tier0("attached before exit filler");
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped << " (" << msgs << " msgs)");
    EXPECT_NE(tr, 0);
    // Without the floor in exit_source(): no cursor, the exit is not resolved against the final seq, nothing is
    // reported (dropped 0) and the track is ended silently.
    EXPECT_EQ(received + dropped, static_cast<uint64_t>(kFirst));
    EXPECT_GT(dropped, 0);
    EXPECT_EQ(msgs, 1);
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// test_after_listing hook of attached_before_suspect_scenario: once armed, has the thread close its writing chunk
// (the one just listed) and overruns tier 0, so that chunk is demoted and recycled before the pass copies it.
struct SuspectHook {
    std::atomic<bool> armed{false};
    Latch go_flush, flushed;
    uint64_t drops = 0, lost_demote = 0;
};
void suspect_hook(void* p) {
    auto* h = static_cast<SuspectHook*>(p);
    if (!h->armed.exchange(false)) return;
    h->go_flush.open();
    h->flushed.wait();
    sd::Global* g = sd::G();
    const uint64_t drops0 = g->chunks_dropped.load(), lost0 = g->events_lost_demote.load();
    overrun_tier0("attached before suspect filler");
    h->drops = g->chunks_dropped.load() - drops0;
    h->lost_demote = g->events_lost_demote.load() - lost0;
}

// A thread attaches before the cut and records kN Important zones (less than a chunk) after it; in the next live
// pass its listed writing chunk is closed, demoted to tier 1 and recycled before it is copied (SuspectHook). The
// thread then stays idle, so its source is first created by suspect(): the open gap recovers the records.
void attached_before_suspect_scenario() {
    sd::Global* g = sd::G();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(g));
    constexpr int kN = 200;
    Latch attached, go_rec, rec_done, go_exit;
    SuspectHook hook;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::register_thread("attached before the cut, chunk recycled while listed");
        track.store(sd::current_track());
        attached.open();
        go_rec.wait();
        floor_zones<static_cast<int>(svkt::Level::Important)>(0, kN);
        rec_done.open();
        hook.go_flush.wait();
        sd::flush_current_thread();
        hook.flushed.open();
        go_exit.wait();
    });
    attached.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    go_rec.open();
    rec_done.wait();
    st.test_after_listing = &suspect_hook;
    st.test_after_listing_arg = &hook;
    hook.armed = true;
    live_passes(st, f, 40);
    st.test_after_listing = nullptr;
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    std::set<uint64_t> idx;
    const bool once = floor_indices(f, tr, idx);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped << " (" << msgs
                                      << " msgs), chunks dropped undemoted " << hook.drops
                                      << ", records lost mid-demotion " << hook.lost_demote << ", recovered "
                                      << st.counters().records_recovered);
    EXPECT_NE(tr, 0);
    EXPECT_FALSE(hook.armed.load());  // the hook ran
    EXPECT_TRUE(once);
    // Without the floor in suspect(): no source, nothing recovered or reported (received 0). Records the producer
    // lost while demoting them are not recovered (exited_thread_scenario); w is the only writer of Important ones.
    EXPECT_LE(received + dropped, static_cast<uint64_t>(kN));
    if (hook.drops == 0) {
        EXPECT_GE(received + hook.lost_demote, static_cast<uint64_t>(kN));
    }
    if (hook.drops == 0 && hook.lost_demote == 0) {
        EXPECT_TRUE(has_range(idx, 0, kN));
    }
    go_exit.open();
    w.join();
    st.stop();
}

// close_writing() test hook: parks the armed thread right after its closed-list push (before it un-publishes
// the chunk), until released.
std::atomic<std::thread::id> g_floor_hook_armed{};
std::atomic<bool> g_floor_hook_parked{false}, g_floor_hook_release{false};
void floor_hook(uint32_t) {
    if (g_floor_hook_armed.load() != std::this_thread::get_id()) return;
    g_floor_hook_parked = true;
    while (!g_floor_hook_release.load()) std::this_thread::yield();
}

// A thread records kPre zones (indices 0 .. kPre - 1), then its chunk close parks between the closed-list push and
// the un-publish (seq floor kPre stored before the push). lost_before_cut: tier 0 is overrun meanwhile (the kPre
// records are discarded before the connect: tier coverage, not stream loss); the cut is taken with the owner
// still parked. After the release it records kFirst zones; with lost_before_cut these are overrun too, then kRest
// follow. idx: the indices received; once: none twice.
constexpr int kFloorPre = 300;
void floor_window_scenario(bool lost_before_cut, int kFirst, int kRest, uint64_t& received, uint64_t& dropped,
                           std::set<uint64_t>& idx, bool& once) {
    sd::Global* g = sd::G();
    constexpr int kPre = kFloorPre;
    Latch first_done, go_rest, rest_done, go_exit;
    std::atomic<uint64_t> track{0};
    g_floor_hook_armed = std::thread::id{};
    g_floor_hook_parked = false;
    g_floor_hook_release = false;
    sd::g_close_test_hook.store(&floor_hook);
    std::thread w([&] {
        svkt::register_thread("floor window writer");
        track.store(sd::current_track());
        floor_zones<static_cast<int>(svkt::Level::Detail)>(0, kPre);
        g_floor_hook_armed = std::this_thread::get_id();
        sd::flush_current_thread();  // close_writing: parks in the hook after the push
        g_floor_hook_armed = std::thread::id{};
        floor_zones<static_cast<int>(svkt::Level::Detail)>(kPre, kFirst);
        first_done.open();
        go_rest.wait();
        floor_zones<static_cast<int>(svkt::Level::Detail)>(kPre + kFirst, kRest);
        rest_done.open();
        go_exit.wait();
    });
    while (!g_floor_hook_parked.load()) std::this_thread::yield();
    if (lost_before_cut) overrun_tier0("floor window filler 1");  // the pushed chunk is drained and recycled
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    g_floor_hook_release = true;
    first_done.wait();
    sd::g_close_test_hook.store(nullptr);
    if (lost_before_cut) overrun_tier0("floor window filler 2");
    go_rest.open();
    rest_done.wait();
    live_passes(st, f, 40);
    check_clean(f);
    const uint64_t tr = track.load();
    uint64_t msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    once = floor_indices(f, tr, idx);
    go_exit.open();
    w.join();
    st.stop();
}

// test_after_snapshot hook of floor_after_snapshot_scenario: the thread records and closes its chunk now.
struct AfterSnapshotHook {
    Latch go_rec, rec_done;
};
void after_snapshot_hook(void* p) {
    auto* h = static_cast<AfterSnapshotHook*>(p);
    h->go_rec.open();
    h->rec_done.wait();
}

// A thread attaches before the cut with nothing recorded; between the snapshot and the first live pass
// (test_after_snapshot) it records kN zones and closes its chunk, raising its seq floor to kN. Those records are not
// in the history, so they belong to the live stream: start() must have read the floor (0) before the snapshot. A
// floor read after it would be kN, the cursor would pass them and they would be neither streamed nor reported.
void floor_after_snapshot_scenario(std::set<uint64_t>& idx, bool& once, uint64_t& dropped, uint64_t& in_history) {
    sd::Global* g = sd::G();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(g));
    constexpr int kN = 100;
    Latch attached, go_exit;
    AfterSnapshotHook hook;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::register_thread("records right after the snapshot");
        track.store(sd::current_track());
        attached.open();
        hook.go_rec.wait();
        floor_zones<static_cast<int>(svkt::Level::Detail)>(0, kN);
        sd::flush_current_thread();
        hook.rec_done.open();
        go_exit.wait();
    });
    attached.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.test_after_snapshot = &after_snapshot_hook;
    st.test_after_snapshot_arg = &hook;
    st.start(0);
    st.test_after_snapshot = nullptr;
    File f;
    finish_history(st, f);
    uint64_t received = 0, msgs = 0;
    account_src(f, tr, in_history, dropped, msgs);
    live_passes(st, f, 10);
    check_clean(f);
    account_src(f, tr, received, dropped, msgs);
    once = floor_indices(f, tr, idx);
    EXPECT_EQ(received, idx.size());
    go_exit.open();
    w.join();
    st.stop();
}
}  // namespace

// a thread attached before the connect that had recorded nothing: records lost from tier 0 are reported
TEST(Server, AThreadAttachedBeforeTheConnectThatHadRecordedNothingRecordsLostFromTier0AreReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, false, false);
}

// a thread attached before the connect that had recorded nothing and exits: its lost records are reported
TEST(Server, AThreadAttachedBeforeTheConnectThatHadRecordedNothingAndExitsItsLostRecordsAreReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, true, false);
}

// a thread attached before the connect that had recorded nothing: retained records are recovered
TEST(Server, AThreadAttachedBeforeTheConnectThatHadRecordedNothingRetainedRecordsAreRecovered) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_scenario(true, false, false);
}

// a thread attached before the connect: records lost while the history is sent are reported
TEST(Server, AThreadAttachedBeforeTheConnectRecordsLostWhileTheHistoryIsSentAreReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, false, true);
}

// a thread attached before the connect whose chunks all left tier 0 before its exit was seen: reported
TEST(Server, AThreadAttachedBeforeTheConnectWhoseChunksAllLeftTier0BeforeItsExitWasSeenReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_exit_scenario();
}

// a thread attached before the connect, idle after its listed chunk was recycled: its records recovered
TEST(Server, AThreadAttachedBeforeTheConnectIdleAfterItsListedChunkWasRecycledItsRecordsRecovered) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    attached_before_suspect_scenario();
}

// seq floor of an owner parked between push and un-publish: records lost before the cut are not reported
TEST(Server, SeqFloorOfAnOwnerParkedBetweenPushAndUnPublishRecordsLostBeforeTheCutAreNotReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    uint64_t received = 0, dropped = 0;
    std::set<uint64_t> idx;
    bool once = false;
    floor_window_scenario(true, 5000, 10, received, dropped, idx, once);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    // Exactly the records after the cut: the 300 discarded before it are not over-reported (a floor stored after
    // the push would be 0 here: 5310), and none is silent (no floor: 914 received, nothing dropped).
    EXPECT_EQ(received + dropped, 5010);
    EXPECT_GT(dropped, 0);
    EXPECT_TRUE(once);
    EXPECT_EQ(idx.size(), received);
    EXPECT_TRUE((idx.empty() || *idx.begin() >= static_cast<uint64_t>(kFloorPre)));  // none of the discarded ones
    EXPECT_TRUE(has_range(idx, kFloorPre + 5000, kFloorPre + 5010));                 // recorded after the overrun
}

// A regression guard (it also passes without seq floors, and with a floor stored after the push: the 300 records are
// in the history, which sets the cursor to 300 either way): the parked chunk reaches the streamer through the
// history and, still published, as a listed writing chunk; every record arrives once.
// seq floor of an owner parked between push and un-publish at the cut: every record streamed once
TEST(Server, SeqFloorOfAnOwnerParkedBetweenPushAndUnPublishAtTheCutEveryRecordStreamedOnce) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    uint64_t received = 0, dropped = 0;
    std::set<uint64_t> idx;
    bool once = false;
    floor_window_scenario(false, 100, 0, received, dropped, idx, once);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    EXPECT_EQ(received, 400);  // 300 in the history, 100 live
    EXPECT_TRUE(once);
    EXPECT_EQ(idx.size(), 400);
    EXPECT_TRUE(has_range(idx, 0, 400));
    EXPECT_EQ(dropped, 0);
}

// seq floor: records closed after the snapshot are streamed (the floors are read before it)
TEST(Server, SeqFloorRecordsClosedAfterTheSnapshotAreStreamedTheFloorsAreReadBeforeIt) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    std::set<uint64_t> idx;
    bool once = false;
    uint64_t dropped = 0, in_history = 0;
    floor_after_snapshot_scenario(idx, once, dropped, in_history);
    SCOPED_TRACE(::testing::Message() << "received " << idx.size() << " dropped " << dropped << " in the history "
                                      << in_history);
    EXPECT_EQ(in_history, 0);
    EXPECT_TRUE(once);
    EXPECT_EQ(idx.size(), 100);
    EXPECT_TRUE(has_range(idx, 0, 100));
    EXPECT_EQ(dropped, 0);
}

// an exited thread whose slot was reused before its exit was observed: the lost tail is reported
TEST(Server, AnExitedThreadWhoseSlotWasReusedBeforeItsExitWasObservedTheLostTailIsReported) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    Latch pre_done, go_rest;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("reused slot writer");
        for (int i = 0; i < 5; ++i) {
            SVKT_ZONE("reuse_tail", svkt::Level::Detail);
        }
        track.store(sd::current_track());
        pre_done.open();
        go_rest.wait();
        for (int i = 0; i < 10; ++i) {
            SVKT_ZONE("reuse_tail", svkt::Level::Detail);
        }
    });
    pre_done.wait();
    const uint64_t tr = track.load();
    live_passes(st, f, 2);  // the first records are streamed: the source has a cursor
    go_rest.open();
    w.join();
    // Not observed (no track maintenance: as during a history or a full output queue): its last chunk leaves tier
    // 0 unstreamed and its slot goes to another thread. The thread has a source, so this case needs only the final
    // seq in its graveyard entry (exit_pending's lookup); the graveyard scan is what the next test needs.
    overrun_tier0("reused slot filler");
    ASSERT_TRUE(churn_threads_until_reused(tr));
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    EXPECT_EQ(received, 5);
    EXPECT_EQ(dropped, 10);
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// a thread never streamed whose slot was reused before its exit was observed is reported lost
TEST(Server, AThreadNeverStreamedWhoseSlotWasReusedBeforeItsExitWasObservedIsReportedLost) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    constexpr int kN = 3000;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("unseen writer");
        for (int i = 0; i < kN; ++i) {
            SVKT_ZONE("unseen_zone", svkt::Level::Detail);
        }
        track.store(sd::current_track());
    });
    w.join();
    const uint64_t tr = track.load();
    overrun_tier0("unseen filler");  // every chunk of it leaves tier 0 unstreamed
    // No source and no defined track: only the exit scan's graveyard step (scan_graveyard) can find it.
    ASSERT_TRUE(churn_threads_until_reused(tr));
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    EXPECT_EQ(received + dropped, static_cast<uint64_t>(kN));
    EXPECT_EQ(received, 0);
    EXPECT_EQ(f.tracks.count(tr), 1);
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// recovery of a large gap is spread over passes: the output per pump stays bounded
TEST(Server, RecoveryOfALargeGapIsSpreadOverPassesTheOutputPerPumpStaysBounded) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    // Normal instants, several times tier 0 (4 MiB): most of them are recycled into tier 1 (2 MiB) before the
    // streamer runs. The writer stays alive (its records are walked as those of a running thread).
    constexpr uint64_t kN = 200000;
    Latch written, release;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("bulk recovery writer");
        for (uint64_t i = 0; i < kN; ++i) SVKT_INSTANT("bulk_recovery").args("i", i);
        track.store(sd::current_track());
        written.open();
        release.wait();
    });
    written.wait();
    const uint64_t tr = track.load();
    constexpr size_t kHighWater = 256u << 10;
    size_t max_out = 0;
    int recovering_pumps = 0;
    uint64_t received = 0, dropped = 0, msgs = 0;
    for (int i = 0; i < 20000; ++i) {
        const uint64_t rec0 = st.counters().records_recovered;
        st.pump(kHighWater);
        max_out = std::max(max_out, st.out().size());
        recovering_pumps += st.counters().records_recovered > rec0;
        feed(f, st.out());
        if (i % 10 == 9) {
            st.track_maintenance();
            feed(f, st.out());
        }
        account_src(f, tr, received, dropped, msgs);
        if (received + dropped >= kN) break;
    }
    release.open();
    w.join();
    check_clean(f);
    SVKT_NOTE("received " << received << " dropped " << dropped << " recovered " << st.counters().records_recovered
                          << " max out " << max_out << " recovering pumps " << recovering_pumps);
    EXPECT_EQ(received + dropped, kN);
    EXPECT_GT(st.counters().records_recovered, 0);
    EXPECT_LE(max_out, kHighWater + (512u << 10));
    EXPECT_GE(recovering_pumps, 2);
    std::set<uint64_t> idx;
    bool dup = false;
    for (const auto& in : f.instants)
        if (in.track == tr && f.name_of(in) == "bulk_recovery") {
            const Arg* a = f.arg(in.args, "i");
            ASSERT_TRUE(a);
            dup = dup || !idx.insert(a->u).second;
        }
    EXPECT_FALSE(dup);
    st.stop();
}

// a recovery round finishes while new chunks keep entering the tier it scans
TEST(Server, ARecoveryRoundFinishesWhileNewChunksKeepEnteringTheTierItScans) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    constexpr uint64_t kN = 200000;  // Normal instants, several times tier 0: a large gap with records in tier 1
    Latch written, release;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("round churn gap writer");
        for (uint64_t i = 0; i < kN; ++i) SVKT_INSTANT("round_gap").args("i", i);
        track.store(sd::current_track());
        written.open();
        release.wait();
    });
    written.wait();
    const uint64_t tr = track.load();
    // Two chunks per recovery step, while about ten chunks of Normal records enter tier 1 between two passes (this
    // thread writes them; tier 0 is full, so each new chunk pushes an old one down).
    st.test_recover_max_chunks = 2;
    // Chunks that entered tier 1 since completion seq `mark` (still in its FIFO: a lower bound).
    auto entered_tier1 = [g](uint64_t mark) {
        sd::BulkLock lk(g->mu);
        size_t n = 0;
        for (uint32_t c = g->tiers[1].tail; c != sd::kNone && g->chunks[c].close_seq > mark; c = g->chunks[c].prev) ++n;
        return n;
    };
    auto close_seq_now = [g] {
        sd::BulkLock lk(g->mu);
        return g->close_seq;
    };
    size_t max_entered = 0;  // per pump
    uint64_t received = 0, dropped = 0, msgs = 0;
    int pumps = 0;
    uint64_t mark = close_seq_now();
    for (; pumps < 3000; ++pumps) {
        for (int i = 0; i < 15000; ++i) SVKT_INSTANT("round_churn");
        // Since the previous pump (demotion runs asynchronously: whatever entered by now).
        max_entered = std::max(max_entered, entered_tier1(mark));
        mark = close_seq_now();
        st.pump(1u << 20);
        feed(f, st.out());
        if (pumps % 10 == 9) {
            st.track_maintenance();
            feed(f, st.out());
        }
        account_src(f, tr, received, dropped, msgs);
        if (received + dropped >= kN) break;
    }
    release.open();
    w.join();
    check_clean(f);
    SVKT_NOTE("received " << received << " dropped " << dropped << " after " << pumps << " pumps, recovery rounds "
                          << st.counters().recovery_scans << ", up to " << max_entered
                          << " chunks entered tier 1 between two pumps");
    EXPECT_GT(max_entered, 2);          // the premise: tier 1 filled faster than a recovery step scans
    EXPECT_EQ(received + dropped, kN);  // the round finished: its gap is recovered or reported
    EXPECT_LT(pumps, 3000);
    st.stop();
}

namespace {
// A thread that runs the given steps one at a time, each when the test asks for it (run(i) returns once step i
// has finished).
class Stepper {
public:
    Stepper(const char* name, std::vector<std::function<void()>> steps) : steps_(std::move(steps)) {
        t_ = std::thread([this, name] {
            svkt::set_thread_name(name);
            for (int i = 0; i < static_cast<int>(steps_.size()); ++i) {
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait(lk, [&] { return next_ > i; });
                }
                steps_[static_cast<size_t>(i)]();
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    done_ = i;
                }
                cv_.notify_all();
            }
        });
    }
    ~Stepper() {
        run(static_cast<int>(steps_.size()) - 1);
        t_.join();
    }
    void run(int i) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            next_ = std::max(next_, i + 1);
        }
        cv_.notify_all();
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return done_ >= i; });
    }

private:
    std::vector<std::function<void()>> steps_;
    std::mutex mu_;
    std::condition_variable cv_;
    int next_ = 0, done_ = -1;
    std::thread t_;
};
}  // namespace

// records demoted after a recovery round began are recovered when the round's open gap gets bounded
TEST(Server, RecordsDemotedAfterARecoveryRoundBeganAreRecoveredWhenTheRoundsOpenGapGetsBounded) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    live_passes(st, f, 2);
    constexpr uint64_t kPre = 5, kBulk = 200000, kLate = 500, kTail = 10;
    std::atomic<uint64_t> track{0};
    uint64_t next = 0;  // unique arg of every instant (written by the stepper thread only)
    Stepper s("open gap writer", {[&] {
                                      for (uint64_t i = 0; i < kPre; ++i) SVKT_INSTANT("og_pre").args("i", next++);
                                      track.store(sd::current_track());
                                  },
                                  [&] {
                                      for (uint64_t i = 0; i < kBulk; ++i) SVKT_INSTANT("og_bulk").args("i", next++);
                                      sd::flush_current_thread();  // nothing of it stays in a writing chunk
                                  },
                                  [&] {
                                      for (uint64_t i = 0; i < kLate; ++i) SVKT_INSTANT("og_late").args("i", next++);
                                      sd::flush_current_thread();
                                  },
                                  [&] {
                                      for (uint64_t i = 0; i < kTail; ++i) SVKT_INSTANT("og_tail").args("i", next++);
                                  },
                                  [] {}});
    s.run(0);
    const uint64_t tr = track.load();
    live_passes(st, f, 2);  // the first records are streamed: the source has a cursor, its writing chunk is listed
    // Between the writing-chunk listing and its copy: the thread fills and closes that chunk and many more, and tier
    // 0 is overrun, so the listed chunk is gone when it is copied: an open gap (suspected loss), no later record yet.
    struct Ctx {
        Stepper* s;
    } ctx{&s};
    st.test_after_listing_arg = &ctx;
    st.test_after_listing = [](void* p) {
        static_cast<Ctx*>(p)->s->run(1);
        overrun_tier0("open gap filler 1");
    };
    st.test_recover_max_chunks = 1;           // the recovery round takes a pass per chunk of tiers >= 1
    constexpr size_t kHighWater = 64u << 20;  // the live walk always gets through tier 0 to the writing chunks
    st.pump(kHighWater);
    feed(f, st.out());
    st.test_after_listing = nullptr;
    // Until the round has started (with the open gap; it waits while a demotion is in flight) and recovered some.
    const uint64_t rounds0 = st.counters().recovery_scans;
    for (int i = 0; i < 200 && (st.counters().recovery_scans == rounds0 || st.counters().records_recovered == 0); ++i) {
        st.pump(kHighWater);
        feed(f, st.out());
    }
    ASSERT_EQ(st.counters().recovery_scans, rounds0 + 1);
    ASSERT_GT(st.counters().records_recovered, 0);
    // During the round: more records of the thread leave tier 0 unstreamed into tier 1 (after the round scanned that
    // tier's demotion chunk), then a live record bounds the open gap.
    const uint64_t lost0 = g->events_lost_demote.load(), drops0 = g->chunks_dropped.load();
    s.run(2);
    overrun_tier0("open gap filler 2");
    const bool late_lost = g->events_lost_demote.load() != lost0 || g->chunks_dropped.load() != drops0;
    s.run(3);
    const uint64_t total = kPre + kBulk + kLate + kTail;
    uint64_t received = 0, dropped = 0, msgs = 0;
    for (int i = 0; i < 20000; ++i) {
        st.pump(kHighWater);
        feed(f, st.out());
        if (i % 10 == 9) {
            st.track_maintenance();
            feed(f, st.out());
        }
        account_src(f, tr, received, dropped, msgs);
        if (received + dropped >= total) break;
    }
    check_clean(f);
    size_t late = 0;
    for (const auto& in : f.instants) late += in.track == tr && f.name_of(in) == "og_late";
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped << " late received " << late
                                      << " (lost while demoting: " << late_lost << ")");
    EXPECT_EQ(received + dropped, total);
    if (late_lost) SVKT_NOTE("og_late check skipped: records were lost while being demoted");
    else {
        EXPECT_EQ(late, kLate);
    }  // retained in tier 1: recovered, not reported lost
    std::set<uint64_t> idx;
    bool dup = false;
    for (const auto& in : f.instants)
        if (in.track == tr) {
            const Arg* a = f.arg(in.args, "i");
            ASSERT_TRUE(a);
            dup = dup || !idx.insert(a->u).second;
        }
    EXPECT_FALSE(dup);
    st.stop();
}

// a thread track defined without a source whose thread is gone from the graveyard is ended after its record
TEST(Server, AThreadTrackDefinedWithoutASourceWhoseThreadIsGoneFromTheGraveyardIsEndedAfterItsRecord) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    Latch opened, go;
    std::atomic<uint64_t> track{0};
    std::thread t([&] {
        svkt::set_thread_name("evicted open zone");
        SVKT_ZONE("evicted_oz");  // its first instrumentation: no record of it in the history
        track.store(sd::current_track());
        opened.open();
        go.wait();
    });
    opened.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_EQ(f.tracks.count(tr), 1);  // defined by its OpenZone set
    go.open();
    t.join();  // the zone's record is written after the cut, then the thread exits
    // Its slot goes to another thread and its graveyard entry is overwritten: unknown, no final seq.
    ASSERT_TRUE(churn_threads_until_reused(tr));
    for (uint32_t i = 0; i < g->grave_cap + 16; ++i)
        std::thread([] { SVKT_INSTANT("grave_churn", svkt::Level::Detail); }).join();
    ASSERT_FALSE(sd::lookup_track(*g, tr).known);
    st.track_maintenance();  // before the first live pass: exit_pending finds no source for the track
    feed(f, st.out());
    live_passes(st, f, 30);
    check_clean(f);
    // The zone's record usually does not arrive: each of the ~300 threads above took a chunk, which pushes the
    // thread's chunk out of tier 0 before the walk, and a thread with neither a cursor (no record seen) nor a final
    // seq (evicted) cannot have that loss detected - the design limit of an evicted thread. What must hold: one
    // TrackEnd, after anything of the track (check_clean).
    size_t zones = 0;
    for (const auto& z : f.zones) zones += z.track == tr && f.name_of(z) == "evicted_oz";
    EXPECT_LE(zones, 1);
    ASSERT_EQ(f.track_end_count[tr], 1);
    EXPECT_EQ(f.track_end.at(tr), 0);  // ended at an unknown time
    st.stop();
}

// a thread track defined without a source whose thread recorded nothing is ended once, at its exit
TEST(Server, AThreadTrackDefinedWithoutASourceWhoseThreadRecordedNothingIsEndedOnceAtItsExit) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    static constinit svkt::SourceLoc never_ended{"never_ended_zone", "f", "test_server.cpp", 1, 0, svkt::Level::Normal};
    Latch opened, go;
    std::atomic<uint64_t> track{0};
    std::thread t([&] {
        svkt::set_thread_name("open zone, no record");
        sd::ZoneState z;
        sd::zone_begin(z, never_ended);  // never ended: the thread exits without any record (final seq 0)
        track.store(sd::current_track());
        opened.open();
        go.wait();
    });
    opened.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_EQ(f.tracks.count(tr), 1);  // defined by its OpenZone set
    go.open();
    t.join();
    const sd::TrackInfo ti = sd::lookup_track(*g, tr);
    ASSERT_TRUE(ti.final_known);
    ASSERT_EQ(ti.final_seq, 0);
    st.track_maintenance();  // exit_pending finds no source for the track
    feed(f, st.out());
    live_passes(st, f, 30);
    check_clean(f);
    ASSERT_EQ(f.track_end_count[tr], 1);
    EXPECT_EQ(f.track_end.at(tr), ti.t_end);
    st.stop();
}

// connect history: a thread known only from an open zone that ends after the cut is ended after it
TEST(Server, ConnectHistoryAThreadKnownOnlyFromAnOpenZoneThatEndsAfterTheCutIsEndedAfterIt) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    Latch opened, go;
    std::atomic<uint64_t> track{0};
    std::thread t([&] {
        svkt::set_thread_name("open zone only");
        SVKT_ZONE("oz_only");  // its first instrumentation: no record of it in the history
        track.store(sd::current_track());
        opened.open();
        go.wait();
    });
    opened.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    ASSERT_EQ(f.tracks.count(tr), 1);  // defined by its OpenZone set
    go.open();
    t.join();                // the zone's record is written after the cut, then the thread exits
    st.track_maintenance();  // before the first live pass (as after a history that took more than a second)
    feed(f, st.out());
    live_passes(st, f, 30);
    check_clean(f);
    size_t zones = 0;
    for (const auto& z : f.zones) zones += z.track == tr && f.name_of(z) == "oz_only";
    EXPECT_EQ(zones, 1);
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// an exit observed while the history is sent keeps its final seq when the graveyard overflows
TEST(Server, AnExitObservedWhileTheHistoryIsSentKeepsItsFinalSeqWhenTheGraveyardOverflows) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);  // history not sent yet
    constexpr int kN = 3000;
    std::atomic<uint64_t> track{0};
    std::thread w([&] {
        svkt::set_thread_name("exit during history");
        for (int i = 0; i < kN; ++i) {
            SVKT_ZONE("hist_exit_zone", svkt::Level::Detail);
        }
        track.store(sd::current_track());
    });
    w.join();
    const uint64_t tr = track.load();
    ASSERT_TRUE(st.in_history());
    st.observe_exits();                    // what the server does while track maintenance waits for the history
    overrun_tier0("history exit filler");  // every chunk of it leaves tier 0 unstreamed
    ASSERT_TRUE(churn_threads_until_reused(tr));
    // Its graveyard entry is overwritten: neither the graveyard scan nor a lookup knows the thread any more.
    for (uint32_t i = 0; i < g->grave_cap + 16; ++i)
        std::thread([] { SVKT_INSTANT("grave_churn", svkt::Level::Detail); }).join();
    EXPECT_FALSE(sd::lookup_track(*g, tr).known);
    File f;
    finish_history(st, f);
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    SCOPED_TRACE(::testing::Message() << "received " << received << " dropped " << dropped);
    EXPECT_EQ(received, 0);
    EXPECT_EQ(dropped, static_cast<uint64_t>(kN));
    EXPECT_EQ(f.track_end_count[tr], 1);
    st.stop();
}

// an inconclusive open-zone read keeps the previous OpenZone set
TEST(Server, AnInconclusiveOpenZoneReadKeepsThePreviousOpenZoneSet) {
    ASSERT_TRUE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    ASSERT_TRUE(g);
    Latch ready, release;
    std::atomic<uint64_t> track{0};
    std::thread th([&] {
        svkt::set_thread_name("open-zone seqlock");
        SVKT_ZONE("seqlock_outer");
        track.store(sd::current_track());
        ready.open();
        release.wait();
    });
    ready.wait();
    const uint64_t tr = track.load();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    st.open_zones();
    feed(f, st.out());
    auto open_on = [&] {
        size_t n = 0;
        for (const auto& o : f.open_zones) n += o.track == tr && f.loc_name(o.loc) == "seqlock_outer";
        return n;
    };
    auto empties = [&] { return std::count(f.empty_open_sets.begin(), f.empty_open_sets.end(), tr); };
    ASSERT_GE(open_on(), 1);
    const auto empties0 = empties();

    // A writer that never finishes its seqlock section (or keeps changing the stack): the read fails.
    sd::Context& c = g->slots[tr & (sd::kMaxThreadsLimit - 1)].ctx;
    const uint32_t s0 = c.seq.load();
    c.seq.store(s0 + 1);
    st.open_zones();
    feed(f, st.out());
    c.seq.store(s0);
    EXPECT_EQ(empties(), empties0);  // no "nothing open any more" for a zone that is still running
    st.open_zones();                 // unchanged set: nothing to send
    feed(f, st.out());
    EXPECT_EQ(empties(), empties0);

    release.open();
    th.join();
    st.open_zones();  // now really closed: the empty set follows
    feed(f, st.out());
    EXPECT_EQ(empties(), empties0 + 1);
    check_clean(f);
    st.stop();
}

// empty runtime names and arg keys are real strings; Chrome export follows PROTOCOL 9
TEST(Server, EmptyRuntimeNamesAndArgKeysAreRealStringsChromeExportFollowsPROTOCOL9) {
    ASSERT_TRUE(env().ok);
    std::thread th([] {
        svkt::set_thread_name("conformance writer");
        {
            // "svkt_truncated": an application arg of that name
            SVKT_ZONE("conf_loc").name("").arg("", int64_t{7}).arg("svkt_truncated", int64_t{1});
        }
        {
            SVKT_ZONE("conf_trunc_loc").name(std::string(2000, 'n'));  // does not fit the budget: truncated
        }
        SVKT_MESSAGE(svkt::Level::Normal, "");
        SVKT_PLOT("", 2.5).name("");
    });
    th.join();

    const std::string native = (fs::path(env().dir) / "conformance.svkt").string();
    const std::string chrome = (fs::path(env().dir) / "conformance.json").string();
    std::error_code ec;
    fs::remove(native, ec);
    fs::remove(chrome, ec);
    ASSERT_TRUE(svkt::save(native.c_str()));
    ASSERT_TRUE(svkt::export_chrome_json(chrome.c_str()));

    const File f = load(native);
    check_clean(f);  // includes: every arg key is a defined string
    const uint64_t tr = track_by_name(f, "conformance writer");
    ASSERT_NE(tr, 0);
    bool zone = false, trunc = false;
    for (const auto& z : f.zones) {
        if (z.track != tr) continue;
        if (f.loc_name(z.loc) == "conf_loc") {
            zone = true;
            EXPECT_NE(z.name_id, 0);  // "" is a name, not "use the loc's name"
            EXPECT_TRUE(f.name_of(z).empty());
            const Arg* a = f.arg(z.args, "");
            ASSERT_TRUE(a);
            EXPECT_EQ(a->u, 7);
        }
        if (f.loc_name(z.loc) == "conf_trunc_loc") trunc = (z.flags & svkt::proto::flags::Truncated) != 0;
    }
    EXPECT_TRUE(zone);
    EXPECT_TRUE(trunc);

    const std::vector<uint8_t> bytes = read_all(chrome);
    const std::string text(bytes.begin(), bytes.end());
    json::Value root;
    std::string err;
    ASSERT_TRUE(json::parse(text, root, err)) << err;
    const json::Value* evs = root.get("traceEvents");
    ASSERT_TRUE(evs);
    double tid = -1;
    for (const json::Value& e : evs->arr)
        if (e.s("ph") == "M" && e.s("name") == "thread_name" && e.get("args") &&
            e.get("args")->s("name") == "conformance writer")
            tid = e.get("tid")->num;
    ASSERT_GE(tid, 0);
    int zones = 0, messages = 0, counters = 0;
    for (const json::Value& e : evs->arr) {
        const json::Value* t = e.get("tid");
        if (e.s("ph") == "M" || !t || t->num != tid) continue;
        const json::Value* a = e.get("args");
        ASSERT_TRUE(a);
        EXPECT_NE(e.s("name"), "<unnamed>");
        EXPECT_FALSE(a->get("svkt_cross_context"));
        if (e.s("ph") == "X") {
            ++zones;
            if (a->get("")) {  // conf_loc: args 1:1, the application's own svkt_truncated included
                EXPECT_TRUE(e.s("name").empty());
                EXPECT_EQ(a->keys.size(), 2);
                EXPECT_TRUE(a->get("svkt_truncated"));
            } else {
                EXPECT_FALSE(a->get("svkt_truncated"));
            }
        } else if (e.s("cat") == "message") {
            ++messages;
            EXPECT_TRUE(e.s("name").empty());
            EXPECT_EQ(a->keys.size(), 2);  // text, level
        } else if (e.s("ph") == "C") {
            ++counters;
            EXPECT_TRUE(e.s("name").empty());
            ASSERT_TRUE(a->get(""));
            EXPECT_EQ(a->get("")->num, 2.5);
        }
    }
    EXPECT_EQ(zones, 2);
    EXPECT_EQ(messages, 1);
    EXPECT_EQ(counters, 1);
}

// texts the wire cuts at 4096 bytes are flagged TRUNCATED; Chrome export names flow points
TEST(Server, TextsTheWireCutsAt4096BytesAreFlaggedTRUNCATEDChromeExportNamesFlowPoints) {
    // PROTOCOL 1: a string value is at most 4096 bytes, producers truncate AND flag. The recording side bounds a
    // string only by the call's budget, which may be larger. PROTOCOL 5.4: a flow point is named after its loc in
    // the Chrome export too, as on the wire.
    ASSERT_TRUE(env().ok);
    constexpr uint64_t kFlowId = 0x5EEDF10Bull;
    std::thread th([] {
        svkt::set_thread_name("cut writer");
        {
            SVKT_ZONE("cut_arg").args<8192>("blob", std::string(6000, 'x'));
        }
        {
            SVKT_ZONE("cut_name").name<8192>(std::string(5000, 'n'));
        }
        SVKT_INSTANT("cut_instant").name<8192>(std::string(5000, 'i'));
        {
            SVKT_ZONE("fit_arg").args<8192>("blob", std::string(proto::kMaxTextBytes, 'y'));
        }  // exactly the limit
        SVKT_FLOW_BEGIN(kFlowId, "post");
        SVKT_FLOW_END(kFlowId);
    });
    th.join();

    const std::string native = (fs::path(env().dir) / "cut.svkt").string();
    const std::string chrome = (fs::path(env().dir) / "cut.json").string();
    std::error_code ec;
    fs::remove(native, ec);
    fs::remove(chrome, ec);
    ASSERT_TRUE(svkt::save(native.c_str()));
    ASSERT_TRUE(svkt::export_chrome_json(chrome.c_str()));

    const File f = load(native);
    check_clean(f);
    const uint64_t tr = track_by_name(f, "cut writer");
    ASSERT_NE(tr, 0);
    const auto truncated = [](uint16_t fl) { return (fl & svkt::proto::flags::Truncated) != 0; };
    int seen = 0;
    for (const auto& z : f.zones) {
        if (z.track != tr) continue;
        const std::string loc = f.loc_name(z.loc);
        SCOPED_TRACE(loc);
        if (loc == "cut_arg") {
            ++seen;
            const Arg* a = f.arg(z.args, "blob");
            ASSERT_TRUE(a);
            EXPECT_EQ(a->s.size(), proto::kMaxTextBytes);
            EXPECT_TRUE(truncated(z.flags));
        } else if (loc == "cut_name") {
            ++seen;
            EXPECT_EQ(f.name_of(z).size(), proto::kMaxTextBytes);
            EXPECT_TRUE(truncated(z.flags));
        } else if (loc == "fit_arg") {
            ++seen;
            const Arg* a = f.arg(z.args, "blob");
            ASSERT_TRUE(a);
            EXPECT_EQ(a->s.size(), proto::kMaxTextBytes);
            EXPECT_FALSE(truncated(z.flags));
        }
    }
    for (const auto& in : f.instants) {
        if (in.track != tr || f.loc_name(in.loc) != "cut_instant") continue;
        ++seen;
        EXPECT_EQ(f.name_of(in).size(), proto::kMaxTextBytes);
        EXPECT_TRUE(truncated(in.flags));
    }
    EXPECT_EQ(seen, 4);

    const std::vector<uint8_t> bytes = read_all(chrome);
    json::Value root;
    std::string err;
    ASSERT_TRUE(json::parse(std::string(bytes.begin(), bytes.end()), root, err)) << err;
    const json::Value* evs = root.get("traceEvents");
    ASSERT_TRUE(evs);
    double tid = -1;
    for (const json::Value& e : evs->arr)
        if (e.s("ph") == "M" && e.s("name") == "thread_name" && e.get("args") &&
            e.get("args")->s("name") == "cut writer")
            tid = e.get("tid")->num;
    ASSERT_GE(tid, 0);
    int begins = 0, ends = 0;
    for (const json::Value& e : evs->arr) {
        const json::Value* t = e.get("tid");
        if (e.s("cat") != "svkt.flow" || !t || t->num != tid) continue;
        if (e.s("ph") == "s") {
            ++begins;
            ASSERT_TRUE(e.get("args"));
            EXPECT_EQ(e.get("args")->s("name"), "post");
        } else if (e.s("ph") == "f") {
            ++ends;
            EXPECT_FALSE(e.get("args"));  // an unnamed point: no args
        }
    }
    EXPECT_EQ(begins, 1);
    EXPECT_EQ(ends, 1);
}

namespace {
std::atomic<sd::ThreadSlot*> g_tear_slot{nullptr};
std::atomic<int> g_tear_hits{0};
// Between the snapshot's load of a slot's discard count and its loads of the discarded time range: the slot is
// reset as attach_slow does it for a new thread (or the range is not stored yet by a discard in flight).
void coverage_tear_hook(uint64_t src, uint32_t tier) {
    sd::ThreadSlot* s = g_tear_slot.load();
    if (!s || s->ctx.track.load() != src) return;
    s->cov[tier].t_first.store(~0ull);
    s->cov[tier].t_last.store(0);
    ++g_tear_hits;
}
}  // namespace

// tier coverage: a discard range read torn never claims reduced detail until the end of time
TEST(Server, TierCoverageADiscardRangeReadTornNeverClaimsReducedDetailUntilTheEndOfTime) {
    ASSERT_TRUE(env().ok);
    sd::Global* g = sd::G();
    ASSERT_TRUE(g);
    ASSERT_GE(g->ntiers, 2);
    // A thread that is attached but holds no record (an idle thread whose only chunk was recycled): nothing in a
    // younger tier bounds its tier-1 range.
    std::mutex mu;
    std::condition_variable cv;
    sd::ThreadSlot* slot = nullptr;
    bool done = false;
    std::thread th([&] {
        sd::ThreadSlot* s = sd::current_slot();
        std::unique_lock<std::mutex> lk(mu);
        slot = s;
        cv.notify_all();
        cv.wait(lk, [&] { return done; });
    });
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return slot != nullptr; });
    }
    const uint64_t src = slot->ctx.track.load();
    const uint64_t t0 = slot->t_create.load();
    slot->cov[1].t_first.store(t0 + 1);
    slot->cov[1].t_last.store(t0 + 2);
    slot->cov[1].discarded.store(1);
    g_tear_slot.store(slot);
    g_tear_hits = 0;
    sd::g_snapshot_coverage_test_hook.store(&coverage_tear_hook);
    sd::Snapshot snap;
    const bool ok = sd::take_snapshot(snap);
    sd::g_snapshot_coverage_test_hook.store(nullptr);
    g_tear_slot.store(nullptr);
    slot->cov[1].discarded.store(0);
    slot->cov[1].t_first.store(~0ull);
    slot->cov[1].t_last.store(0);
    {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
    }
    cv.notify_all();
    th.join();
    ASSERT_TRUE(ok);
    EXPECT_GE(g_tear_hits.load(), 1);
    for (const sd::CoverageInfo& c : snap.coverage) {
        if (c.src != src) continue;
        SCOPED_TRACE(::testing::Message() << "tier " << int(c.tier) << ": " << c.t_first << ".." << c.t_last);
        EXPECT_NE(c.t_last, ~0ull);
        EXPECT_LE(c.t_first, c.t_last);
    }
}

#if !defined(_WIN32)
// a fork()ed child never blocks in stats() while parent threads are inside it
TEST(Server, AForkedChildNeverBlocksInStatsWhileParentThreadsAreInsideIt) {
    ASSERT_TRUE(env().ok);
    ASSERT_NE(svkt::stats().port, 0);
    // Parent threads keep entering the server status/details paths, so a fork() regularly lands while one of them
    // (or the server thread) holds a server mutex. The child has no server: it must neither block nor report it.
    std::atomic<bool> stop{false};
    std::vector<std::thread> pollers;
    for (int i = 0; i < 4; ++i)
        pollers.emplace_back([&stop] {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)svkt::stats();
                (void)sd::server_details();
            }
        });
    int forks = 0, hung = 0, bad = 0;
    // 3 s (SVKT_STRESS_SECONDS): 2000 forks take ~2 s when this case runs alone but ~20 s after the earlier
    // cases of this binary (fork() gets ~10x slower; not investigated).
    const auto t_end = Clock::now() + std::chrono::seconds(stress_seconds(3));
    for (; forks < 2000 && hung == 0 && Clock::now() < t_end; ++forks) {
        const pid_t p = ::fork();
        if (p == 0) {
            ::alarm(5);  // a hang ends with SIGALRM
            const svkt::Stats s = svkt::stats();
            const sd::ServerDetails d = sd::server_details();
            ::_exit(s.port == 0 && !s.client_connected && !d.running && d.port == 0 ? 0 : 3);
        }
        ASSERT_GT(p, 0);
        int st = 0;
        ASSERT_EQ(::waitpid(p, &st, 0), p);
        if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) ++hung;
        else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++bad;
    }
    stop = true;
    for (auto& t : pollers) t.join();
    SVKT_NOTE(forks << " forks");
    EXPECT_EQ(hung, 0);
    EXPECT_EQ(bad, 0);
    EXPECT_NE(svkt::stats().port, 0);  // the parent's server is untouched
}

// a fork()ed child holds none of the producer's sockets (else the port stays in LISTEN, answered by nobody, for as
// long as the child lives after the parent), and closing them there leaves the parent's connections alone
TEST(Server, AForkedChildHoldsNoneOfTheProducersSockets) {
    ASSERT_TRUE(env().ok);
    const uint16_t port = svkt::stats().port;
    ASSERT_NE(port, 0);
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    // Open sockets whose local port is the producer's: the listener and the accepted connections.
    const auto open_on_port = [port] {
        int n = 0;
        for (int fd = 0; fd < 1024; ++fd) {
            sockaddr_in sa{};
            socklen_t len = sizeof sa;
            if (::getsockname(fd, reinterpret_cast<sockaddr*>(&sa), &len) != 0) continue;
            n += sa.sin_family == AF_INET && ntohs(sa.sin_port) == port;
        }
        return n;
    };
    EXPECT_GE(open_on_port(), 2);  // (the count finds them in the parent)
    const pid_t p = ::fork();
    if (p == 0) ::_exit(open_on_port());
    ASSERT_GT(p, 0);
    int st = 0;
    ASSERT_EQ(::waitpid(p, &st, 0), p);
    ASSERT_TRUE(WIFEXITED(st));
    EXPECT_EQ(WEXITSTATUS(st), 0) << "producer sockets open in the child";
    EXPECT_GE(open_on_port(), 2);
    a.pump_for(300);
    EXPECT_FALSE(a.closed());
    Consumer b;  // the parent still accepts
    EXPECT_TRUE(connect_history(b));
}
#endif

// shutdown sends Goodbye and removes the registry file
TEST(Server, ShutdownSendsGoodbyeAndRemovesTheRegistryFile) {
    ASSERT_TRUE(env().ok);
    const std::string path = sd::registry_file_path(svkt::instance_id());
    EXPECT_TRUE(fs::exists(path));
    Consumer a;
    ASSERT_TRUE(connect_history(a));
    svkt::shutdown();
    a.pump_until([](const File& x) { return x.goodbye; }, 3000);
    EXPECT_TRUE(a.f.goodbye);
    a.pump_for(300);
    EXPECT_TRUE(a.closed());
    EXPECT_FALSE(fs::exists(path));
    EXPECT_EQ(svkt::stats().port, 0);
    EXPECT_FALSE(svkt::stats().client_connected);

    // init() after shutdown() restarts the server (and discovery) with the original config
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    const uint16_t port2 = svkt::stats().port;
    ASSERT_NE(port2, 0);
    EXPECT_TRUE(fs::exists(path));
    SVKT_INSTANT("after_restart");
    Consumer b;
    ASSERT_TRUE(b.connect(port2));
    ASSERT_TRUE(b.pump_until([](const File& x) { return x.history_end; }, 20000));
    EXPECT_EQ(count_instants(b.f, "after_restart"), 1);
    check_clean(b.f);
    b.bye();
    b.pump_for(200);
    svkt::shutdown();
    EXPECT_FALSE(fs::exists(path));
    reinit_after_shutdown();
}

// init() after a shutdown that timed out on a long save restarts the server
TEST(Server, InitAfterAShutdownThatTimedOutOnALongSaveRestartsTheServer) {
    ASSERT_TRUE(env().ok);
    sd::ServerTestHooks h = test_hooks();
    h.save_delay_ms = 4500;  // longer than shutdown() waits for the save worker (3 s)
    sd::server_set_test_hooks(h);
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    const uint16_t port = svkt::stats().port;
    ASSERT_NE(port, 0);
    {
        Consumer a;
        ASSERT_TRUE(a.connect(port));
        ASSERT_TRUE(a.pump_until([](const File& x) { return x.history_end; }, 20000));
        a.save_request(1, 0, "slow");
        a.pump_for(300);  // the save worker took the job
        svkt::shutdown();
    }
    sd::server_set_test_hooks(test_hooks());
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    const uint16_t port2 = svkt::stats().port;
    EXPECT_NE(port2, 0);
    if (port2 != 0) {
        Consumer b;
        ASSERT_TRUE(b.connect(port2));
        EXPECT_TRUE(b.pump_until([](const File& x) { return x.history_end; }, 20000));
        check_clean(b.f);
        b.bye();
        b.pump_for(200);
    }
    svkt::shutdown();
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));  // the old save worker finishes
    reinit_after_shutdown();
}
