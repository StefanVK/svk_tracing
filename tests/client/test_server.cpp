// Streaming server tests (DESIGN 1.7, PROTOCOL 3/4/6/7): an in-process producer on
// 127.0.0.1:<ephemeral> and test consumers (svkt_test_consumer.hpp) that decode every message.
// Timeouts are shortened through server_set_test_hooks(); discovery uses a temporary registry
// directory and loopback-only multicast.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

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
#include <sys/resource.h>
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
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(f.undefined_refs == 0);
    CHECK(f.thread_data_after_end == 0);  // a thread's TrackEnd follows its records (PROTOCOL 4)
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
            loc_ = newlocale(LC_NUMERIC_MASK, n, static_cast<locale_t>(0));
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
    locale_t loc_ = static_cast<locale_t>(0);
    locale_t old_ = static_cast<locale_t>(0);
#endif
};

}  // namespace

TEST_CASE("save request helpers: tag sanitising and file names") {
    CHECK(sd::sanitize_save_tag("ok-tag_1") == "ok-tag_1");
    CHECK(sd::sanitize_save_tag("a b/../c\\d:e") == "a_b____c_d_e");
    CHECK(sd::sanitize_save_tag(std::string(100, 'x')).size() == 48);
    CHECK(sd::sanitize_save_tag("") == "");
    CHECK(sd::sanitize_process_name("..") == "__");
    CHECK(sd::sanitize_process_name("") == "process");
    CHECK(sd::sanitize_process_name("my app.exe") == "my_app.exe");
    // 2024-02-03 04:05:06 UTC
    const uint64_t t = 1706933106ull * 1000000000ull;
    CHECK(sd::make_save_file_name("cam", 42, t, "", 0) == "cam_42_20240203-040506.svkt");
    CHECK(sd::make_save_file_name("cam", 42, t, "x/y", 1) == "cam_42_20240203-040506_x_y.json");
}

TEST_CASE("handshake, Hello, clock log, history, live events, definitions, open zones, ping") {
    Env& e = env();
    REQUIRE(e.ok);
    REQUIRE(e.port != 0);
    CHECK(svkt::stats().port == e.port);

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
    REQUIRE(connect_history(c));
    const File& f = c.f;
    CHECK(c.header_ok);
    CHECK(c.header_version == proto::kVersion);
    CHECK(c.header_role == static_cast<uint16_t>(proto::Role::Producer));
    REQUIRE(!f.msg_types.empty());
    CHECK(f.msg_types[0] == static_cast<uint8_t>(proto::Msg::Hello));
    // Hello, SystemInfo, all retained ClockSync, HistoryBegin
    size_t hb = 0;
    while (hb < f.msg_types.size() && f.msg_types[hb] != static_cast<uint8_t>(proto::Msg::HistoryBegin)) ++hb;
    REQUIRE(hb < f.msg_types.size());
    CHECK(hb >= 3);
    CHECK(f.msg_types[1] == static_cast<uint8_t>(proto::Msg::SystemInfo));
    for (size_t i = 2; i < hb; ++i) CHECK(f.msg_types[i] == static_cast<uint8_t>(proto::Msg::ClockSync));
    CHECK(f.hello.minor == proto::kMinorRevision);
    // The machine facts every supported OS provides (PROTOCOL 4); cpu may be missing (e.g. some VMs).
    std::map<std::string, std::string> si(f.system_info.begin(), f.system_info.end());
    CHECK(si.size() == f.system_info.size());  // no repeated keys
    CHECK(!si["os"].empty());
    CHECK(!si["arch"].empty());
    CHECK(std::stoull(si["logical_cpus"]) >= 1);
    CHECK(std::stoull(si["ram_bytes"]) >= (64ull << 20));
    CHECK(std::stoull(si["page_size"]) >= 4096);
    CHECK(f.history_reason == 0);
    CHECK(f.hello.instance == svkt::instance_id());
    CHECK(f.hello.process == "svkt_server_test");
    CHECK(f.hello.pid == sd::os::process_id());
    CHECK((f.hello.caps & proto::caps::PingPong) != 0);
    CHECK((f.hello.caps & proto::caps::SaveRequest) != 0);
    CHECK((f.hello.caps & proto::caps::SetStreamLevel) != 0);
    CHECK((f.hello.caps & proto::caps::OpenZones) != 0);
    CHECK(svkt::stats().client_connected);

    // history content
    REQUIRE(count_zones(f, "hist_zone") == 1);
    for (const auto& z : f.zones)
        if (f.name_of(z) == "hist_zone") {
            const Arg* a = f.arg(z.args, "k");
            REQUIRE(a);
            CHECK(a->u == 7);
        }
    CHECK(count_instants(f, "hist_instant") == 1);
    bool msg = false;
    for (const auto& m : f.messages) msg = msg || m.text == "hist message";
    CHECK(msg);
    const uint64_t hung_track = track_by_name(f, "hung thread");
    CHECK(hung_track != 0);
    bool hung_open = false;
    for (const auto& oz : f.open_zones)
        hung_open = hung_open || (oz.track == hung_track && f.loc_name(oz.loc) == "hung_zone");
    CHECK(hung_open);
    check_clean(f);

    // live events with args
    {
        SVKT_ZONE("live_zone").arg("frame", 42).arg("label", "abc");
    }
    REQUIRE(c.pump_until([](const File& x) { return count_zones(x, "live_zone") > 0; }, 5000));
    for (const auto& z : f.zones)
        if (f.name_of(z) == "live_zone") {
            const Arg* a = f.arg(z.args, "frame");
            const Arg* b = f.arg(z.args, "label");
            REQUIRE(a);
            REQUIRE(b);
            CHECK(a->u == 42);
            CHECK(b->s == "abc");
        }

    // live open zone (~10 Hz OpenZone sets)
    std::thread hung2([&] {
        svkt::set_thread_name("hung thread 2");
        SVKT_ZONE("live_open_zone");
        in_zone2 = true;
        release2.wait();
    });
    while (!in_zone2) std::this_thread::yield();
    CHECK(c.pump_until(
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
        REQUIRE(c.pump_until(
            [](const File& x) {
                for (const auto& oz : x.open_zones)
                    if (x.loc_name(oz.loc) == "transient_open_zone") return true;
                return false;
            },
            5000));
        const uint64_t tt = track_by_name(f, "transient open");
        CHECK(tt != 0);
        close_zone.open();
        while (!closed) std::this_thread::yield();
        CHECK(c.pump_until(
            [tt](const File& x) {
                return std::find(x.empty_open_sets.begin(), x.empty_open_sets.end(), tt) != x.empty_open_sets.end();
            },
            5000));
        exit_thread.open();
        t.join();
    }

    // Ping / Pong
    c.ping(0xABCDEF);
    CHECK(c.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 0xABCDEF) return true;
            return false;
        },
        3000));
    for (const auto& p : f.pongs)
        if (p.token == 0xABCDEF) {
            CHECK(p.mono > 0);
            CHECK(p.real > 0);
            CHECK(p.ticks > 0);
        }

    // ClockSync while streaming: PROTOCOL requires >= 1/s; the producer sends 10/s so consumers' extrapolation
    // beyond the newest sample stays short (slewed CLOCK_MONOTONIC). Generous bound against scheduling noise.
    const size_t clocks0 = f.clocks.size();
    c.pump_for(1300);
    CHECK(f.clocks.size() >= clocks0 + 5);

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
    REQUIRE(c.pump_until([](const File& x) { return count_instants(x, "rename_marker") > 0; }, 5000));
    const uint64_t rtrack = track_by_name(f, "before rename");
    CHECK(rtrack != 0);
    renamed.open();
    CHECK(c.pump_until([&](const File& x) { return x.track_name(rtrack) == "after rename"; }, 5000));

    // TrackEnd once a thread exited
    release.open();
    release2.open();
    hung.join();
    hung2.join();
    rename_exit.open();
    renamer.join();
    CHECK(c.pump_until([&](const File& x) { return x.track_end.count(hung_track) > 0; }, 5000));
    // the hung zones ended: their Zone records arrive
    CHECK(c.pump_until([](const File& x) { return count_zones(x, "live_open_zone") > 0; }, 5000));
    check_clean(f);

    // Bye: the producer closes the connection
    c.bye();
    c.pump_until([](const File&) { return false; }, 1000);
    CHECK(c.closed());
    wait_disconnected();
    CHECK_FALSE(svkt::stats().client_connected);
    CHECK(svkt::stats().events_streamed > 0);
}

TEST_CASE("max_consumers stream at once; one more gets Busy; the one silent the longest is replaced") {
    REQUIRE(env().ok);
    wait_disconnected();
    constexpr size_t kSlots = 4;  // Config::max_consumers default (the test config leaves it)
    REQUIRE(sd::server_details().max_consumers == kSlots);
    const uint64_t busy0 = sd::server_details().connections_rejected_busy;
    const uint64_t replaced0 = sd::server_details().connections_replaced;

    Consumer cs[kSlots];
    const auto all = {&cs[0], &cs[1], &cs[2], &cs[3]};
    REQUIRE(connect_history_all(all));
    CHECK(sd::server_details().consumers == kSlots);
    CHECK(svkt::stats().client_connected);

    // Every consumer receives every live record, exactly once.
    constexpr uint64_t kN = 2000;
    for (uint64_t i = 0; i < kN; ++i) SVKT_INSTANT("multi_live").args("i", i);
    REQUIRE(pump_all_until(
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
            REQUIRE(a);
            dup = !idx.insert(a->u).second || dup;
        }
        CHECK_FALSE(dup);
        CHECK(idx.size() == kN);
        CHECK(c.f.dropped.empty());
        check_clean(c.f);
    }

    // One more: Busy right after accept, closed.
    Consumer extra;
    extra.auto_ping = false;
    REQUIRE(extra.connect(env().port));
    pump_all_until(
        all,
        [&] {
            extra.pump_for(10);
            return extra.closed();
        },
        5000);
    CHECK(extra.header_ok);
    REQUIRE(extra.f.error_msgs.size() == 1);
    CHECK(extra.f.error_msgs[0].code == static_cast<uint32_t>(proto::ErrorCode::Busy));
    CHECK_FALSE(extra.f.has_hello);
    CHECK(extra.closed());
    CHECK(sd::server_details().connections_rejected_busy == busy0 + 1);

    // cs[1] stays silent longer than the replace threshold (but below the heartbeat timeout) while the others
    // keep pinging: a newcomer replaces cs[1], nobody else.
    cs[1].auto_ping = false;
    const auto others = {&cs[0], &cs[2], &cs[3]};
    const auto t0 = Clock::now();
    pump_all_until(others, [&] { return Clock::now() - t0 > std::chrono::milliseconds(1000); }, 5000);
    Consumer late;
    REQUIRE(connect_history_all({&late}, others));
    CHECK(late.f.has_hello);
    CHECK(pump_all_until(
        others,
        [&] {
            cs[1].pump_for(10);
            return cs[1].closed();
        },
        2000));
    for (Consumer* c : others) CHECK_FALSE(c->closed());
    CHECK(sd::server_details().connections_replaced == replaced0 + 1);
    CHECK(sd::server_details().consumers == kSlots);

    for (Consumer* c : others) c->bye();
    late.bye();
    pump_round({&cs[0], &cs[2], &cs[3], &late}, 50);
    wait_disconnected();
    // (ServerDetails is published at the end of a server pass, client_connected at the close itself)
    for (int i = 0; i < 100 && sd::server_details().consumers != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(sd::server_details().consumers == 0);
}

TEST_CASE("a long handshake does not make consumers that kept pinging look silent to the replace rule") {
    // The replace rule (PROTOCOL 3: silent > 5 s, 700 ms here) must measure silence from the last read of the
    // socket. A handshake snapshot longer than the threshold (large pool, loaded host) leaves every consumer's
    // Pings unread meanwhile: a newcomer pending after it was accepted before those were read and replaced a
    // consumer that never stopped pinging.
    REQUIRE(env().ok);
    wait_disconnected();
    constexpr size_t kSlots = 4;
    REQUIRE(sd::server_details().max_consumers == kSlots);
    sd::ServerTestHooks h = test_hooks();
    h.heartbeat_timeout_ms = 10000;  // the heartbeat check is not the subject here
    sd::server_set_test_hooks(h);
    Consumer cs[kSlots];
    const auto first = {&cs[0], &cs[1], &cs[2]};
    REQUIRE(connect_history_all(first));
    const auto before = sd::server_details();

    h.handshake_delay_ms = 1500;
    sd::server_set_test_hooks(h);
    REQUIRE(cs[3].connect(env().port));
    // While the server thread sleeps in cs[3]'s handshake the others keep pinging (unread until it returns), and
    // one more connection becomes pending.
    const auto t0 = Clock::now();
    pump_all_until(first, [&] { return Clock::now() - t0 > std::chrono::milliseconds(500); }, 5000);
    Consumer extra;
    extra.auto_ping = false;
    REQUIRE(extra.connect(env().port));
    REQUIRE(pump_all_until(
        first,
        [&] {
            if (!cs[3].closed()) cs[3].pump_for(10);
            extra.pump_for(10);
            return extra.closed() && (cs[3].f.history_end || cs[3].closed());
        },
        20000));
    REQUIRE(extra.f.error_msgs.size() == 1);
    CHECK(extra.f.error_msgs[0].code == static_cast<uint32_t>(proto::ErrorCode::Busy));
    for (auto& c : cs) CHECK_FALSE(c.closed());
    const auto after = sd::server_details();
    CHECK(after.connections_replaced == before.connections_replaced);
    CHECK(after.heartbeat_timeouts == before.heartbeat_timeouts);
    CHECK(after.connections_rejected_busy == before.connections_rejected_busy + 1);

    sd::server_set_test_hooks(test_hooks());
    for (auto& c : cs) c.bye();
    pump_round({&cs[0], &cs[1], &cs[2], &cs[3]}, 50);
    wait_disconnected();
}

TEST_CASE("a consumer joining while another streams gets every record once; the first one is undisturbed") {
    REQUIRE(env().ok);
    wait_disconnected();
    Consumer a;
    REQUIRE(connect_history(a));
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
    REQUIRE(b_ok);
    pump_all_until({&a, &b}, [&] { return written.load(std::memory_order_acquire) >= kN; }, 30000);
    w.join();
    REQUIRE(pump_all_until(
        {&a, &b}, [&] { return count_instants(a.f, "join_mark") >= kN && count_instants(b.f, "join_mark") >= kN; },
        15000));
    pump_round({&a, &b}, 100);
    for (Consumer* c : {&a, &b}) {
        std::set<uint64_t> idx;
        CHECK(marks(c->f, idx));  // no duplicates (history and live overlap nowhere)
        CHECK(idx.size() == kN);  // no loss
        CHECK(c->f.dropped.empty());
        check_clean(c->f);
    }
    INFO("b joined after " << at_join << " of " << kN << " records");
    CHECK(at_join < kN);  // b's history and live stream both contributed
    a.bye();
    b.bye();
    a.pump_for(100);
    b.pump_for(100);
    wait_disconnected();
}

TEST_CASE("a stalled consumer loses records (Dropped, exact accounting); another one is not held back") {
    REQUIRE(env().ok);
    wait_disconnected();
    Consumer a, b;
    REQUIRE(connect_history_all({&a, &b}));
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
    REQUIRE(pump_all_until(
        {&b},
        [&] {
            if (Clock::now() - last_ping > std::chrono::milliseconds(100)) {
                a.ping(1);
                last_ping = Clock::now();
            }
            return count_instants(b.f, "stall_end") == 1;
        },
        15000));
    CHECK_FALSE(a.closed());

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
    REQUIRE(account(b.f, rb, db));
    CHECK(db == 0);
    CHECK(rb == kN + 1);
    check_clean(b.f);

    // a resumes: everything is either received or reported lost, and it did lose some.
    REQUIRE(pump_all_until({&a, &b}, [&] { return count_instants(a.f, "stall_end") == 1; }, 30000));
    const auto t_settle = Clock::now();
    pump_all_until({&a, &b}, [&] { return Clock::now() - t_settle > std::chrono::milliseconds(1500); }, 5000);
    uint64_t ra = 0, da = 0;
    REQUIRE(account(a.f, ra, da));
    INFO("a received " << ra << " dropped " << da);
    CHECK(ra + da == kN + 1);
    CHECK(da > 0);
    check_clean(a.f);

    a.bye();
    b.bye();
    a.pump_for(100);
    b.pump_for(100);
    wait_disconnected();
}

TEST_CASE("heartbeat timeout and protocol errors close the connection") {
    REQUIRE(env().ok);
    const uint64_t before = sd::server_details().heartbeat_timeouts;
    {
        Consumer a;
        a.auto_ping = false;
        REQUIRE(a.connect(env().port));
        const auto t0 = Clock::now();
        a.pump_until([](const File&) { return false; }, 6000);
        CHECK(a.closed());
        CHECK(a.f.history_end);
        const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        CHECK(dt >= 1300);
        CHECK(dt < 5000);
    }
    {
        // connected but never sends the stream header
        Consumer a;
        a.auto_ping = false;
        REQUIRE(a.connect(env().port, false));
        a.pump_until([](const File&) { return false; }, 6000);
        CHECK(a.closed());
        CHECK_FALSE(a.header_seen);
    }
    CHECK(sd::server_details().heartbeat_timeouts >= before + 2);
    wait_disconnected();
    {
        Consumer a;
        a.auto_ping = false;
        REQUIRE(a.connect(env().port, true, 2));  // unsupported version
        a.pump_until([](const File& x) { return !x.error_msgs.empty(); }, 5000);
        REQUIRE(a.f.error_msgs.size() == 1);
        CHECK(a.f.error_msgs[0].code == static_cast<uint32_t>(proto::ErrorCode::VersionMismatch));
        CHECK_FALSE(a.f.has_hello);
    }
    wait_disconnected();
    {
        // garbage framing after the handshake
        Consumer a;
        REQUIRE(connect_history(a));
        std::vector<uint8_t> junk = {0xFF, 0xFF, 0xFF, 0x7F, 0x81};
        a.send(junk);
        a.auto_ping = false;
        a.pump_until([](const File&) { return false; }, 3000);
        CHECK(a.closed());
        REQUIRE(a.f.error_msgs.size() == 1);
        CHECK(a.f.error_msgs[0].code == static_cast<uint32_t>(proto::ErrorCode::Protocol));
    }
    wait_disconnected();
    {
        // random, validly framed messages (truncated / oversized payloads of known and unknown
        // types; no SaveRequest or Bye) must neither crash nor stall the producer
        Consumer a;
        REQUIRE(connect_history(a));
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
        CHECK(a.pump_until(
            [](const File& f) {
                for (const auto& p : f.pongs)
                    if (p.token == 555) return true;
                return false;
            },
            3000));
        CHECK_FALSE(a.closed());
        a.set_stream_level(0);
        a.bye();
        a.pump_for(200);
    }
    wait_disconnected();
    {
        // unknown message types are skipped
        Consumer a;
        REQUIRE(connect_history(a));
        std::vector<uint8_t> unk;
        proto::Writer w(unk);
        size_t t = w.begin_message(static_cast<proto::Msg>(0xEE));
        w.u64(1);
        w.end_message(t);
        a.send(unk);
        a.ping(777);
        CHECK(a.pump_until(
            [](const File& x) {
                for (const auto& p : x.pongs)
                    if (p.token == 777) return true;
                return false;
            },
            3000));
        CHECK_FALSE(a.closed());
        a.bye();
        a.pump_for(200);
    }
    wait_disconnected();
}

TEST_CASE("SetStreamLevel filters this connection only") {
    REQUIRE(env().ok);
    Consumer a;
    REQUIRE(connect_history(a));
    a.set_stream_level(2);
    a.ping(4242);  // processed in order: once the Pong arrives, the level is in effect
    REQUIRE(a.pump_until(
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
    REQUIRE(a.pump_until([](const File& x) { return count_instants(x, "lvl_critical") > 0; }, 5000));
    a.pump_for(200);
    CHECK(count_instants(a.f, "lvl_important") == 1);
    CHECK(count_instants(a.f, "lvl_detail") == 0);
    CHECK(count_instants(a.f, "lvl_normal") == 0);
    a.bye();
    a.pump_for(200);
    wait_disconnected();

    // a new connection starts unfiltered (the Detail instant is part of its history)
    Consumer b;
    REQUIRE(connect_history(b));
    CHECK(count_instants(b.f, "lvl_detail") == 1);
    CHECK(count_instants(b.f, "lvl_normal") == 1);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

TEST_CASE("set_system_info: application entries follow the machine's; a change while connected is resent") {
    REQUIRE(env().ok);
    auto value = [](const File& x, std::string_view key) {
        for (const auto& [k, v] : x.system_info)
            if (k == key) return v;
        return std::string();
    };
    REQUIRE(svkt::set_system_info("before_connect", "1"));
    Consumer c;
    REQUIRE(connect_history(c));
    CHECK(c.f.system_info_count == 1);
    REQUIRE(!c.f.system_info.empty());
    CHECK(c.f.system_info.front().first == "os");  // the machine's entries first
    CHECK(c.f.system_info.back().first == "before_connect");
    CHECK(value(c.f, "before_connect") == "1");

    REQUIRE(svkt::set_system_info("version", "2.3.1 \xC3\xA9"));
    REQUIRE(c.pump_until([&](const File& x) { return value(x, "version") == "2.3.1 \xC3\xA9"; }, 3000));
    CHECK(c.f.system_info_count == 2);
    CHECK(value(c.f, "before_connect") == "1");  // complete, not just the change
    CHECK(c.f.system_info.back().first == "version");
    // Setting the same value again changes nothing: no resend.
    CHECK(svkt::set_system_info("version", "2.3.1 \xC3\xA9"));
    c.pump_for(300);
    CHECK(c.f.system_info_count == 2);
    // Replacing keeps the position; removing (empty value) drops the entry from the next SystemInfo.
    REQUIRE(svkt::set_system_info("before_connect", "2"));
    REQUIRE(c.pump_until([&](const File& x) { return value(x, "before_connect") == "2"; }, 3000));
    CHECK(c.f.system_info.back().first == "version");
    REQUIRE(svkt::set_system_info("version", ""));
    REQUIRE(svkt::set_system_info("before_connect", ""));
    REQUIRE(c.pump_until(
        [&](const File& x) { return value(x, "version").empty() && value(x, "before_connect").empty(); }, 3000));
    CHECK(!value(c.f, "os").empty());
    CHECK(c.f.errors.empty());
    c.bye();
    c.pump_for(200);
    wait_disconnected();
}

TEST_CASE("severity over the wire: live records keep it, warn / error pass a Critical stream level") {
    REQUIRE(env().ok);
    Consumer a;
    REQUIRE(connect_history(a));
    a.set_stream_level(3);
    a.ping(4343);
    REQUIRE(a.pump_until(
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
    REQUIRE(a.pump_until([](const File& x) { return count_instants(x, "live_error") > 0; }, 5000));
    a.pump_for(200);
    auto sev_of_instant = [](const File& x, const std::string& name) -> int {
        for (const auto& i : x.instants)
            if (x.name_of(i) == name) return i.severity;
        return -1;
    };
    CHECK(sev_of_instant(a.f, "live_warn_normal") == -1);
    CHECK(sev_of_instant(a.f, "live_info_critical") == 0);
    CHECK(sev_of_instant(a.f, "live_warn") == 1);
    CHECK(sev_of_instant(a.f, "live_error") == 2);
    int msg = -1;
    for (const auto& m : a.f.messages)
        if (m.text == "live error 9") msg = m.severity;
    CHECK(msg == 2);
    int zone = -1;
    for (const auto& z : a.f.zones)
        if (a.f.name_of(z) == "live_zone_error") zone = z.severity;
    CHECK(zone == 2);
    for (const auto& e : a.f.errors) FAIL_CHECK(e);
    a.bye();
    a.pump_for(200);
    wait_disconnected();

    // in the history of a new (unfiltered) connection, the Normal warning too
    Consumer b;
    REQUIRE(connect_history(b));
    CHECK(sev_of_instant(b.f, "live_warn_normal") == 1);
    CHECK(sev_of_instant(b.f, "live_warn") == 1);
    CHECK(sev_of_instant(b.f, "live_error") == 2);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

TEST_CASE("SaveRequest: producer-chosen names, exclusive files, rate limit, quota, refusal from the network") {
    Env& e = env();
    REQUIRE(e.ok);
    std::error_code ec;
    fs::remove_all(e.save_dir, ec);
    Consumer a;
    REQUIRE(connect_history(a));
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

    SVKT_INSTANT("save_marker");
    a.save_request(1, 0, "my tag/../x");
    a.save_request(2, 1, "second");  // in flight / rate limited
    const ResponseMsg* r1 = response(1);
    REQUIRE(r1);
    CHECK(r1->status == static_cast<uint8_t>(proto::ResponseStatus::Ok));
    const ResponseMsg* r2 = response(2);
    REQUIRE(r2);
    CHECK(r2->status == static_cast<uint8_t>(proto::ResponseStatus::Refused));
    const fs::path p1 = sd::fsu::from_utf8(r1->message);
    CHECK(fs::exists(p1));
    CHECK(fs::equivalent(p1.parent_path(), fs::path(e.save_dir), ec));
    const std::string name = sd::fsu::to_utf8(p1.filename());
    const std::string prefix = "svkt_server_test_" + std::to_string(sd::os::process_id()) + "_";
    CHECK(name.rfind(prefix, 0) == 0);
    CHECK(name.size() == prefix.size() + 15 + std::string("_my_tag____x.svkt").size());
    CHECK(name.substr(name.size() - 17) == "_my_tag____x.svkt");
    const std::string ts = name.substr(prefix.size(), 15);
    for (size_t i = 0; i < ts.size(); ++i) {
        if (i == 8) CHECK(ts[i] == '-');
        else CHECK((ts[i] >= '0' && ts[i] <= '9'));
    }
    File saved = load(sd::fsu::to_utf8(p1));
    check_clean(saved);
    CHECK(saved.has_hello);
    CHECK(saved.history_reason == 1);
    CHECK(count_instants(saved, "save_marker") == 1);

    // Chrome JSON
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(3, 1, "json");
    const ResponseMsg* r3 = response(3);
    REQUIRE(r3);
    REQUIRE(r3->status == static_cast<uint8_t>(proto::ResponseStatus::Ok));
    CHECK(r3->message.size() > 5);
    CHECK(r3->message.substr(r3->message.size() - 10) == "_json.json");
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
        CHECK_MESSAGE(parsed, err);
        // PROTOCOL 9: the absolute origin (> 2^53) is a string
        bool origin = false;
        if (const json::Value* evs = v.get("traceEvents"))
            for (const auto& ev : evs->arr) {
                const json::Value* args = ev.get("args");
                const json::Value* o = args ? args->get("svkt_origin_realtime_ns") : nullptr;
                if (!o) continue;
                origin = true;
                REQUIRE(o->type == json::Value::String);
                CHECK(std::strtoll(o->str.c_str(), nullptr, 10) > 1500000000000000000ll);
            }
        CHECK(origin);
    }

    // quota: save_max_files = 3
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(4, 0, "third");
    const ResponseMsg* r4 = response(4);
    REQUIRE(r4);
    CHECK(r4->status == static_cast<uint8_t>(proto::ResponseStatus::Ok));
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(5, 0, "fourth");
    const ResponseMsg* r5 = response(5);
    REQUIRE(r5);
    CHECK(r5->status == static_cast<uint8_t>(proto::ResponseStatus::Refused));
    CHECK(r5->message.find("quota") != std::string::npos);
    CHECK(sd::save_directory_usage(e.save_dir).files == 3);

    // unknown format
    a.save_request(6, 9, "");
    const ResponseMsg* r6 = response(6);
    REQUIRE(r6);
    CHECK(r6->status == static_cast<uint8_t>(proto::ResponseStatus::Refused));

    // non-loopback peers are refused by default (simulated)
    fs::remove_all(e.save_dir, ec);
    sd::ServerTestHooks h = test_hooks();
    h.force_remote_peer = true;
    sd::server_set_test_hooks(h);
    a.pump_for(1100);  // (rate limit; pumping keeps the heartbeat, a full pool makes the steps between slow)
    a.save_request(7, 0, "remote");
    const ResponseMsg* r7 = response(7);
    REQUIRE(r7);
    CHECK(r7->status == static_cast<uint8_t>(proto::ResponseStatus::Refused));
    CHECK(r7->message.find("non-loopback") != std::string::npos);
    sd::server_set_test_hooks(test_hooks());
    CHECK(sd::save_directory_usage(e.save_dir).files == 0);
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

TEST_CASE("a save that throws after creating its file returns failure and leaves no file behind") {
    // std::bad_alloc from the snapshot copy or the encoder (both up to the whole pool) must neither
    // unwind through svkt::save / the C API into the application nor leave a truncated file (a
    // SaveRequest's file would count against the save quota).
    Env& e = env();
    REQUIRE(e.ok);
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
    CHECK_NOTHROW(ok_native = svkt::save(p_native.c_str()));
    CHECK_NOTHROW(ok_json = svkt::export_chrome_json(p_json.c_str()));
    CHECK_FALSE(ok_native);
    CHECK_FALSE(ok_json);
    int c_native = 1, c_json = 1;
    CHECK_NOTHROW(c_native = svkt_save(p_c_native.c_str()));
    CHECK_NOTHROW(c_json = svkt_export_chrome_json(p_c_json.c_str()));
    CHECK(c_native == 0);
    CHECK(c_json == 0);
    for (const std::string& p : {p_native, p_json, p_c_native, p_c_json}) {
        INFO(p);
        CHECK_FALSE(fs::exists(p));
    }
    // A path that existed before (a file to overwrite; on POSIX also a device such as /dev/null or
    // a symlink) was not created by the save: it is never removed (CIO-R3).
    const std::string p_pre_native = (dir / "pre.svkt").string(), p_pre_json = (dir / "pre.json").string();
    for (const std::string& p : {p_pre_native, p_pre_json}) {
        std::FILE* f = sd::os::fopen_utf8(p.c_str(), "wb");
        REQUIRE(f);
        std::fputs("existing", f);
        std::fclose(f);
    }
    CHECK_FALSE(svkt::save(p_pre_native.c_str()));
    CHECK_FALSE(svkt::export_chrome_json(p_pre_json.c_str()));
    CHECK(fs::is_regular_file(p_pre_native));
    CHECK(fs::is_regular_file(p_pre_json));
    // SaveRequest (exclusive file in the save directory), both formats.
    sd::ServerTestHooks h = test_hooks();
    h.save_min_interval_ms = 0;
    sd::server_set_test_hooks(h);
    Consumer a;
    REQUIRE(connect_history(a));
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
        REQUIRE(r);
        INFO(r->message);
        CHECK(r->status == static_cast<uint8_t>(proto::ResponseStatus::Failed));
        CHECK(sd::save_directory_usage(e.save_dir).files == 0);
    }
    sd::g_save_test_hook.store(nullptr);
    // Saves work again.
    REQUIRE(svkt::save(p_native.c_str()));
    CHECK(fs::exists(p_native));
    sd::server_set_test_hooks(test_hooks());
    a.bye();
    a.pump_for(200);
    wait_disconnected();
    CHECK_FALSE(svkt::stats().client_connected);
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

TEST_CASE("a file being saved is not inherited by a child process the application starts meanwhile") {
    Env& e = env();
    REQUIRE(e.ok);
    const fs::path dir = fs::path(e.dir) / "inherit_saves";
    std::error_code ec;
    fs::create_directories(dir, ec);
    SVKT_INSTANT("before_inherit_save");
    sd::g_save_test_hook.store(&inherit_check_hook);
    for (const char* name : {"a.svkt", "b.json"}) {
        g_inherit_path = (dir / name).string();
        g_inherit_state = 0;
        INFO(g_inherit_path);
        const bool json = std::string(name).find(".json") != std::string::npos;
        const bool saved = json ? svkt::export_chrome_json(g_inherit_path.c_str()) : svkt::save(g_inherit_path.c_str());
        CHECK_FALSE(saved);
#if defined(_WIN32)
        if (g_inherit_state == 0) {
            MESSAGE("child process could not be started; not verified");
            continue;
        }
        // An inherited handle (opened without FILE_SHARE_DELETE) would keep the partial file in place.
        const bool child_alive = WaitForSingleObject(g_inherit_child.hProcess, 0) == WAIT_TIMEOUT;
        CHECK_FALSE(fs::exists(g_inherit_path));
        if (!child_alive) MESSAGE("child exited before the check; not conclusive");
        TerminateProcess(g_inherit_child.hProcess, 0);
        WaitForSingleObject(g_inherit_child.hProcess, 5000);
        CloseHandle(g_inherit_child.hThread);
        CloseHandle(g_inherit_child.hProcess);
        g_inherit_child = {};
#else
        if (g_inherit_state == 0) MESSAGE("no /proc/self/fd entry for the file; not verified");
        CHECK(g_inherit_state != 2);  // FD_CLOEXEC set
        CHECK_FALSE(fs::exists(g_inherit_path));
#endif
    }
    sd::g_save_test_hook.store(nullptr);
    fs::remove_all(dir, ec);
}

TEST_CASE("slow consumer: Dropped with exact accounting, demoted records recovered") {
    REQUIRE(env().ok);
    Consumer a;
    REQUIRE(connect_history(a));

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
    REQUIRE(a.pump_until([](const File& x) { return count_instants(x, "slow_end") == kWriters; }, 30000));
    a.pump_for(1500);
    check_clean(a.f);

    const File& f = a.f;
    uint64_t total_dropped = 0;
    for (int w = 0; w < kWriters; ++w) {
        char name[32];
        std::snprintf(name, sizeof name, "slow writer %d", w);
        const uint64_t tr = track_by_name(f, name);
        REQUIRE(tr != 0);
        uint64_t received = 0;
        std::set<uint64_t> idx;
        bool dup = false;
        for (const auto& z : f.zones) received += z.track == tr;
        for (const auto& in : f.instants) {
            if (in.track != tr) continue;
            ++received;
            if (f.name_of(in) == "slow_important") {
                const Arg* ia = f.arg(in.args, "i");
                REQUIRE(ia);
                dup = dup || !idx.insert(ia->u).second;
            }
        }
        uint64_t dropped = 0;
        for (const auto& d : f.dropped)
            if (d.src == tr) {
                dropped += d.count;
                CHECK(d.t_from <= d.t_to);
            }
        INFO("writer " << w << " received " << received << " dropped " << dropped);
        CHECK_FALSE(dup);
        // every record of the thread is accounted for exactly once: streamed or reported lost
        CHECK(received + dropped == kPerWriter + 1);
        total_dropped += dropped;
    }
    CHECK(total_dropped > 0);
    CHECK(f.dropped.size() > 0);
    const sd::ServerDetails d = sd::server_details();
    INFO("recovered " << d.records_recovered << " lost " << d.records_lost << " scans " << d.recovery_scans);
    CHECK(d.records_recovered > 0);
    CHECK(svkt::stats().events_dropped_stream >= total_dropped);

    exit_latch.open();
    for (auto& t : ws) t.join();
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

TEST_CASE("discovery: registry file announces port, pid, instance and busy state") {
    Env& e = env();
    REQUIRE(e.ok);
    wait_disconnected();
    const std::string path = sd::registry_file_path(svkt::instance_id());
    CHECK(fs::path(path).parent_path() == fs::path(e.reg_dir));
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
    REQUIRE(parse(busy, port, pid, inst, proc));
    CHECK(busy == 0);
    CHECK(port == e.port);
    CHECK(pid == sd::os::process_id());
    CHECK(inst == svkt::instance_id());
    CHECK(proc == "svkt_server_test");

    // busy = every consumer slot taken (a new consumer would get Busy), not "a consumer is connected".
    const size_t slots = sd::server_details().max_consumers;
    REQUIRE(slots >= 1);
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
    for (size_t k = 0; k + 1 < slots; ++k) REQUIRE(connect_next(k));
    bool got_busy = false;
    for (int i = 0; i < 15 && !got_busy; ++i) {  // > 1 announcement period (the file is rewritten on changes)
        pump_all(20);
        got_busy = parse(busy, port, pid, inst, proc) && busy == 1;
    }
    CHECK_FALSE(got_busy);
    REQUIRE(connect_next(slots - 1));
    for (auto& c : cs) REQUIRE_FALSE(c.closed());
    // a consumer of this case closed by the server for silence, or replaced, would make it never busy
    CHECK(sd::server_details().heartbeat_timeouts == before.heartbeat_timeouts);
    CHECK(sd::server_details().connections_replaced == before.connections_replaced);
    for (int i = 0; i < 100 && !got_busy; ++i) {
        pump_all(20);
        got_busy = parse(busy, port, pid, inst, proc) && busy == 1;
    }
    CHECK(got_busy);

    // Multicast (loopback only in tests). Receiving loopback multicast depends on the host's
    // network configuration (e.g. Linux "lo" has no MULTICAST flag), so a missing datagram is
    // reported but does not fail the test; a received one must be a correct announcement.
    {
        uint32_t group = 0;
        sd::net::parse_ipv4(proto::kDiscoveryGroup, group);
        sd::net::Socket rx;
        if (!sd::net::open_multicast_receiver(group, proto::kDiscoveryPort, 0x7F000001u, rx)) {
            MESSAGE("multicast receiver could not be opened on loopback; announcement not verified");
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
                CHECK(mport == e.port);
                CHECK(mbusy == 1);
            }
            if (!received) MESSAGE("no loopback multicast announcement received within 3.5 s (host configuration)");
        }
    }
    for (auto& c : cs) c.bye();
    pump_all(50);
    wait_disconnected();
}

TEST_CASE("discovery: multicast announcements go out only on the interface the server is bound to") {
    // A producer restricted to loopback (bind_address 127.0.0.1) must not announce itself (host
    // name, process, pid, port, machine id) on the network; one bound to one NIC only there.
    CHECK(sd::announce_interface_for_bind("0.0.0.0") == 0u);
    CHECK(sd::announce_interface_for_bind("") == 0x7F000001u);  // (refused by listen_tcp: never the network)
    CHECK(sd::announce_interface_for_bind("127.0.0.1") == 0x7F000001u);
    CHECK(sd::announce_interface_for_bind("127.4.5.6") == 0x7F000001u);
    CHECK(sd::announce_interface_for_bind("192.0.2.17") == 0xC0000211u);
    REQUIRE(env().ok);
    sd::AnnounceInfo info;
    info.tcp_port = 1;
    info.pid = sd::os::process_id();
    info.instance_id = 0x5EED00000000B1D0ull;  // not this process's: its own registry file is untouched
    info.process_name = "svkt_server_test_bind";
    // 192.0.2.17 (TEST-NET-1) is on no interface: selecting it fails, so nothing is sent at all (in
    // particular not through the default route).
    for (const char* bind : {"127.0.0.1", "192.0.2.17"}) {
        INFO(bind);
        sd::Discovery d;
        d.start(info, true, sd::announce_interface_for_bind(bind), sd::registry_for_bind(bind));
        REQUIRE(d.running());
        // The registry file only where local consumers connect to it, 127.0.0.1 (PROTOCOL 7.2): a server bound
        // to one interface's address would be listed there and refused.
        CHECK(fs::exists(sd::registry_file_path(info.instance_id)) == sd::registry_for_bind(bind));
        CHECK(d.registry_path().empty() == !sd::registry_for_bind(bind));
        d.tick(1);
        d.set_busy(true);  // a state change rewrites an existing file only
        CHECK(fs::exists(sd::registry_file_path(info.instance_id)) == sd::registry_for_bind(bind));
        CHECK(d.interfaces() == std::vector<uint32_t>{sd::announce_interface_for_bind(bind)});
        d.stop();
        CHECK_FALSE(fs::exists(sd::registry_file_path(info.instance_id)));
    }
}

TEST_CASE("discovery: the defaults keep a producer off the network") {
    // Loopback listener, registry file only: nothing listens on or is announced to the network unless the
    // application asks for it (the stream is neither authenticated nor encrypted).
    const svkt::Config def;
    CHECK(def.bind_address == "127.0.0.1");
    CHECK(def.enable_discovery);
    CHECK_FALSE(def.discovery_multicast);
    REQUIRE(env().ok);
    sd::AnnounceInfo info;
    info.tcp_port = 1;
    info.pid = sd::os::process_id();
    info.instance_id = 0x5EED00000000B1D1ull;  // not this process's
    info.process_name = "svkt_server_test_nomc";
    sd::Discovery d;
    d.start(info, def.discovery_multicast, sd::announce_interface_for_bind("0.0.0.0"));
    REQUIRE(d.running());
    CHECK_FALSE(d.multicast());
    CHECK(fs::exists(sd::registry_file_path(info.instance_id)));  // local consumers still find it
    d.tick(1);
    d.tick(2000000000ull);
    CHECK(d.interfaces().empty());  // tick() never got as far as choosing interfaces to send on
    d.stop();
    CHECK_FALSE(fs::exists(sd::registry_file_path(info.instance_id)));
}

TEST_CASE("a consumer that floods Pings without reading cannot grow the producer's output buffer") {
    REQUIRE(env().ok);
    wait_disconnected();
    Consumer a;
    REQUIRE(connect_history(a));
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
    REQUIRE(sent);
    const auto t_end = Clock::now() + std::chrono::seconds(10);
    while (sd::server_details().control_replies_dropped == dropped0 && Clock::now() < t_end)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const sd::ServerDetails d = sd::server_details();
    INFO("out_buffer_peak " << d.out_buffer_peak << " replies dropped " << d.control_replies_dropped - dropped0);
    CHECK(d.control_replies_dropped > dropped0);
    CHECK(d.out_buffer_peak < (28u << 20));
    CHECK(svkt::stats().client_connected);  // still pinging: kept (PROTOCOL 3 backpressure path)

    // Reading, but slower than the Pongs are generated: the backlog stays full while the consumer keeps reading,
    // so the bytes already sent must not accumulate in the buffer either.
    const uint64_t rx0 = a.bytes_received;
    const auto t_read_end = Clock::now() + std::chrono::seconds(10);
    while (a.bytes_received - rx0 < (40u << 20) && Clock::now() < t_read_end && !a.closed()) {
        for (int i = 0; i < 2 && sent; ++i) sent = a.send(pings);  // ~370 KB of Pongs per 64 KiB read
        a.receive_some(1, 64 * 1024);
    }
    const sd::ServerDetails d2 = sd::server_details();
    MESSAGE("read while flooding: " << a.bytes_received - rx0 << " bytes, out_buffer_peak " << d2.out_buffer_peak
                                    << ", replies dropped " << d2.control_replies_dropped - dropped0);
    CHECK(a.bytes_received - rx0 >= (16u << 20));
    CHECK(d2.out_buffer_peak < (28u << 20));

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
    CHECK(pong);
    check_clean(a.f);
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

TEST_CASE("oversized consumer messages are skipped like unknown types") {
    REQUIRE(env().ok);
    wait_disconnected();
    Consumer a;
    REQUIRE(connect_history(a));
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
    REQUIRE(a.send(big));
    a.ping(0x6262);
    CHECK(a.pump_until(
        [](const File& x) {
            for (const auto& p : x.pongs)
                if (p.token == 0x6262) return true;
            return false;
        },
        10000));
    CHECK_FALSE(a.closed());
    CHECK(a.f.error_msgs.empty());
    a.bye();
    a.pump_for(200);
    wait_disconnected();
}

TEST_CASE("an exception on the server thread drops the connection, not the application") {
    REQUIRE(env().ok);
    wait_disconnected();
    const uint64_t ex0 = sd::server_details().exceptions;
    sd::ServerTestHooks h = test_hooks();
    h.throw_in_handshake = true;  // std::bad_alloc after the history snapshot was taken
    sd::server_set_test_hooks(h);
    {
        Consumer a;
        a.auto_ping = false;
        REQUIRE(a.connect(env().port));
        a.pump_until([](const File&) { return false; }, 3000);
        CHECK(a.closed());
        CHECK_FALSE(a.f.history_end);
    }
    sd::server_set_test_hooks(test_hooks());
    CHECK(sd::server_details().exceptions == ex0 + 1);
    CHECK(svkt::stats().port == env().port);
    wait_disconnected();
    Consumer b;
    REQUIRE(connect_history(b));
    check_clean(b.f);
    b.bye();
    b.pump_for(200);
    wait_disconnected();
}

TEST_CASE("an allocation failure while a save job is built does not block later saves") {
    Env& e = env();
    REQUIRE(e.ok);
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
        REQUIRE(connect_history(a));
        a.save_request(1, 0, "doomed");
        a.pump_until([](const File&) { return false; }, 2000);
        CHECK(a.closed());  // the exception boundary dropped the connection
    }
    sd::server_set_test_hooks(test_hooks());
    CHECK(sd::server_details().exceptions == ex0 + 1);
    wait_disconnected();
    Consumer b;
    REQUIRE(connect_history(b));
    b.pump_for(1100);  // (rate limit, in case the failed request counted as a start)
    b.save_request(2, 0, "after");
    REQUIRE(b.pump_until([](const File& x) { return !x.responses.empty(); }, 20000));
    REQUIRE(b.f.responses.size() == 1);
    INFO(b.f.responses[0].message);
    CHECK(b.f.responses[0].status == static_cast<uint8_t>(proto::ResponseStatus::Ok));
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
// (Runs on worker threads: no doctest assertions here.)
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

TEST_CASE("record seq numbers wrapping at 2^40 are streamed without loss") {
    REQUIRE(env().ok);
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
    CHECK(seq_set.load() == 2);
    Consumer c;
    REQUIRE(connect_history(c));
    go.open();
    while (finished.load() < 2) std::this_thread::yield();
    CHECK(c.pump_until(
        [](const File& x) { return count_zones(x, "wrap_h2") == 100 && count_zones(x, "wrap_l") == 200; }, 5000));
    CHECK(count_zones(c.f, "wrap_h") == 100);
    CHECK(count_zones(c.f, "wrap_h2") == 100);
    CHECK(count_zones(c.f, "wrap_l") == 200);
    const uint64_t t1 = track_by_name(c.f, "wrap history");
    const uint64_t t2 = track_by_name(c.f, "wrap live");
    for (const auto& d : c.f.dropped) {
        CHECK(d.src != t1);
        CHECK(d.src != t2);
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
TEST_CASE("accept() out of descriptors does not make the server thread spin") {
    REQUIRE(env().ok);
    wait_disconnected();
    rlimit old{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &old) == 0);
    // Fill the descriptor table up to a lowered limit, then free exactly one descriptor for the client socket.
    size_t open_fds = 0;
    for (const auto& e : fs::directory_iterator("/proc/self/fd")) {
        (void)e;
        ++open_fds;
    }
    rlimit low = old;
    low.rlim_cur = std::min<rlim_t>(old.rlim_cur, static_cast<rlim_t>(open_fds + 64));
    REQUIRE(setrlimit(RLIMIT_NOFILE, &low) == 0);
    std::vector<int> fillers;
    for (;;) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) break;
        fillers.push_back(fd);
    }
    REQUIRE(!fillers.empty());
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
    REQUIRE(connected);
    INFO("iterations " << d1.loop_iterations - d0.loop_iterations << " accept errors "
                       << d1.accept_errors - d0.accept_errors);
    CHECK(d1.accept_errors > d0.accept_errors);
    CHECK(d1.loop_iterations - d0.loop_iterations < 200);  // a spinning thread does 100k+ in 600 ms
    // descriptors are available again: the pending connection is accepted
    const auto t_end = Clock::now() + std::chrono::seconds(3);
    while (sd::server_details().connections_accepted == d1.connections_accepted && Clock::now() < t_end)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(sd::server_details().connections_accepted > d1.connections_accepted);
    a.disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    wait_disconnected();
}

TEST_CASE("registry file is never written through a planted symlink") {
    REQUIRE(env().ok);
    const fs::path dir = temp_path("reg_symlink");
    fs::create_directories(dir);
    const fs::path victim = dir / "victim.txt";
    {
        std::FILE* f = std::fopen(victim.c_str(), "wb");
        REQUIRE(f);
        std::fputs("precious", f);
        std::fclose(f);
    }
    const uint64_t inst = 0x5EC0DE0000000001ull;
    const std::string reg = sd::registry_file_path(inst);
    std::error_code ec;
    fs::remove(reg, ec);
    fs::remove(reg + ".tmp", ec);
    REQUIRE(::symlink(victim.c_str(), (reg + ".tmp").c_str()) == 0);
    sd::Discovery disc;
    sd::AnnounceInfo info;
    info.instance_id = inst;
    info.tcp_port = 1;
    info.process_name = "symlink test";
    disc.start(info, false);
    const std::vector<uint8_t> v = read_all(victim.string());
    CHECK(std::string(v.begin(), v.end()) == "precious");
    const std::vector<uint8_t> ann = read_all(reg);
    CHECK((ann.size() > 8 && std::memcmp(ann.data(), proto::kAnnounceMagic, 8) == 0));
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(reg, ec)));
    disc.stop();
    CHECK_FALSE(fs::exists(reg));
    fs::remove(reg + ".tmp", ec);
}

TEST_CASE("default save directory is private to the user") {
    const std::string def = sd::default_save_directory();
    CHECK(def.find("svkt-" + std::to_string(::geteuid())) != std::string::npos);
    const fs::path base = temp_path("private_save");
    fs::create_directories(base);
    // created 0700
    const fs::path p1 = base / "new";
    std::string err;
    REQUIRE(sd::prepare_save_directory(p1.string(), true, &err));
    struct stat st;
    REQUIRE(::lstat(p1.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
    // an existing permissive directory of ours is made private
    const fs::path p2 = base / "open";
    fs::create_directories(p2);
    ::chmod(p2.c_str(), 0777);
    REQUIRE(sd::prepare_save_directory(p2.string(), true, &err));
    REQUIRE(::lstat(p2.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
    // a symlink (to a directory someone else could control) is refused
    const fs::path p3 = base / "link";
    std::error_code ec;
    fs::remove(p3, ec);
    REQUIRE(::symlink(p2.c_str(), p3.c_str()) == 0);
    CHECK_FALSE(sd::prepare_save_directory(p3.string(), true, &err));
    CHECK(err.find("symbolic link") != std::string::npos);
    // configured directories are used as they are
    CHECK(sd::prepare_save_directory(p3.string(), false, &err));
}
#endif

TEST_CASE("Chrome JSON export does not depend on the C locale; thread metadata uses the TrackDef key names") {
    REQUIRE(env().ok);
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
    if (!comma) MESSAGE("no comma-decimal locale installed: this run exported in the C locale only");
    REQUIRE(exported);
    const std::vector<uint8_t> bytes = read_all(path);
    const std::string text(bytes.begin(), bytes.end());
    json::Value root;
    std::string err;
    REQUIRE_MESSAGE(json::parse(text, root, err), err);
    const json::Value* evs = root.get("traceEvents");
    REQUIRE(evs);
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
            REQUIRE(a);
            const std::string kind = a->s("track_kind");
            CHECK((kind == "thread" || kind == "fiber" || kind == "custom"));
            const json::Value* tid = a->get("os_thread_id");
            REQUIRE(tid);
            CHECK(tid->type == json::Value::Number);
            if (kind == "thread" && tid->num > 0) os_thread = true;
            CHECK(a->s("track_id").rfind("0x", 0) == 0);
            CHECK_FALSE(a->get("kind"));
            CHECK_FALSE(a->get("os_tid"));
        }
    }
    CHECK(gain);
    CHECK(ratio);
    CHECK(thread_meta > 0);
    CHECK(os_thread);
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
    REQUIRE(g);
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    REQUIRE_FALSE(st.in_history());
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
    REQUIRE(tr != 0);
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
            CHECK(d.t_from <= d.t_to);
        }
    INFO("level " << level << " pre " << pre << ": received " << received << " dropped " << dropped
                  << " chunks dropped undemoted during the overrun " << drops << ", records lost mid-demotion "
                  << lost_demote << ", recovery scans " << st.counters().recovery_scans << " recovered "
                  << st.counters().records_recovered);
    CHECK(received + dropped == static_cast<uint64_t>(pre) + 10);
    if (level == static_cast<int>(svkt::Level::Important)) {
        // Retained in tier 1: recovered - unless the producer lost them while demoting them (an application
        // thread's bounded demotion copy gave up under contention). Such records are counted in
        // events_lost_demote, and w is the only writer here whose records qualify for tier 1 (the filler's are
        // Detail), so w's Dropped records are at most that count; chunks dropped without demotion
        // (chunks_dropped) are not in it, so the bound only holds without those.
        if (drops == 0) CHECK(dropped <= lost_demote);
    } else {
        CHECK(received == static_cast<uint64_t>(pre));  // Detail records do not leave tier 0
        CHECK(dropped_msgs == 1);
    }
    CHECK(f.track_end_count[tr] == 1);  // once, after its records (check_clean: nothing of it follows)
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
            CHECK(d.t_from <= d.t_to);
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

TEST_CASE("connect history: a dead fiber whose slot was reused is defined from its FiberEnd, ended and forgotten") {
    REQUIRE(env().ok);
    sd::Global* g = sd::G();
    REQUIRE(g);
    uint64_t dead = 0, parent = 0;
    {
        svkt::Fiber f("short-lived fiber");
        dead = f.track_id();
        parent = sd::current_track();
        SVKT_FIBER_ZONE(f, "dead_fiber_zone");
    }
    REQUIRE(dead != 0);
    REQUIRE(churn_until_reused(dead));  // the fiber table has nothing about it any more

    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    REQUIRE_FALSE(st.in_history());
    check_clean(f);
    REQUIRE(f.tracks.count(dead) == 1);
    CHECK(f.tracks.at(dead).name == "short-lived fiber");  // from its FiberEnd record
    CHECK(f.tracks.at(dead).parent == parent);
    CHECK(f.tracks.at(dead).t_create != 0);
    REQUIRE(f.track_end.count(dead) == 1);
    CHECK(f.track_end.at(dead) != 0);  // its destruction tick
    for (const auto& z : f.zones)
        if (z.track == dead) CHECK(z.t1 <= f.track_end.at(dead));
    CHECK(st.encoder().tracks().count(dead) == 0);  // ended at history end and forgotten
    st.stop();
}

TEST_CASE("connect history: a dead fiber without FiberEnd and a reused slot is ended (TrackEnd t = 0)") {
    REQUIRE(env().ok);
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
    REQUIRE(churn_until_reused(dead));
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    check_clean(f);
    REQUIRE(f.tracks.count(dead) == 1);
    CHECK(f.tracks.at(dead).name.rfind("fiber ", 0) == 0);  // nothing known: fallback name
    REQUIRE(f.track_end.count(dead) == 1);                  // its slot holds another fiber: provably ended
    CHECK(f.track_end.at(dead) == 0);                       // at an unknown time
    st.stop();
}

TEST_CASE("live stream: a fiber destroyed while connected is ended with its time; a late record re-defines it named") {
    REQUIRE(env().ok);
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    REQUIRE_FALSE(st.in_history());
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
    REQUIRE(f.tracks.count(track) == 1);
    CHECK(f.tracks.at(track).name == "live fiber");
    REQUIRE(f.track_end.count(track) == 1);
    const uint64_t t_end = f.track_end.at(track);
    CHECK(t_end != 0);
    CHECK(st.encoder().tracks().count(track) == 0);
    REQUIRE(churn_until_reused(track));
    const size_t defs = f.trackdefs_received;
    sd::zone_end(late);
    live_passes(st, f, 10);
    check_clean(f);
    CHECK(f.trackdefs_received > defs);              // defined again ...
    CHECK(f.tracks.at(track).name == "live fiber");  // ... with its real name (live ended-fiber cache)
    CHECK(count_zones(f, "late_fiber_zone") == 1);
    REQUIRE(f.track_end.count(track) == 1);
    CHECK(f.track_end.at(track) == t_end);
    st.stop();
}

TEST_CASE("live stream: SetStreamLevel(Critical) still defines and ends fibers referenced by Critical records") {
    REQUIRE(env().ok);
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
    CHECK(count_instants(f, "critical_in_fiber") == 1);
    CHECK(count_zones(f, "normal_in_critical_fiber") == 0);
    REQUIRE(f.tracks.count(track) == 1);
    CHECK(f.tracks.at(track).name == "critical fiber");
    REQUIRE(f.track_end.count(track) == 1);
    CHECK(f.track_end.at(track) != 0);
    st.stop();
}

TEST_CASE("live stream: an untracked alive fiber (table full) is never ended while alive") {
    REQUIRE(env().ok);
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
    REQUIRE(untracked);
    CHECK(g->untracked_fibers.load() >= 1);
    const uint64_t ut = untracked->track_id();
    for (int round = 0; round < 3; ++round) {
        {
            SVKT_FIBER_ZONE(*untracked, "untracked_zone");
        }
        live_passes(st, f, 20);
    }
    check_clean(f);
    CHECK(count_zones(f, "untracked_zone") == 3);
    CHECK(f.track_end.count(ut) == 0);  // alive: never ended (no flapping)
    untracked.reset();
    fill.clear();
    live_passes(st, f, 20);
    check_clean(f);
    REQUIRE(f.track_end.count(ut) == 1);  // from its FiberEnd record
    CHECK(f.track_end.at(ut) != 0);
    CHECK(f.tracks.at(ut).name.rfind("fiber ", 0) == 0);
    st.stop();
}

TEST_CASE("an exited thread's records recycled out of tier 0 before streaming are recovered or reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    for (int level : {static_cast<int>(svkt::Level::Important), static_cast<int>(svkt::Level::Detail)})
        for (int pre : {0, 5}) exited_thread_scenario(level, pre);
}

TEST_CASE("an exited thread's TrackEnd waits until the gap at its end is recovered") {
    REQUIRE(env().ok);
    wait_disconnected();
    // Track maintenance after every pass: it runs between the pass that resolves the exit (and opens the gap) and
    // the pass that recovers it.
    for (int pre : {0, 5}) exited_thread_scenario(static_cast<int>(svkt::Level::Important), pre, 1);
}

TEST_CASE("connect history: a thread that exits after the snapshot cut is ended after its live records") {
    REQUIRE(env().ok);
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
    REQUIRE_FALSE(t.joinable());
    File f;
    finish_history(st, f);
    REQUIRE_FALSE(st.in_history());
    live_passes(st, f, 30);
    check_clean(f);
    const uint64_t tr = track.load();
    size_t before = 0, after = 0;
    for (const auto& z : f.zones)
        if (z.track == tr) (f.name_of(z) == "cut_before" ? before : after) += 1;
    CHECK(before == 1);
    CHECK(after == 10);
    CHECK(f.track_end_count[tr] == 1);
    st.stop();
}

TEST_CASE("a thread started after connecting and first streamed after its exit is tracked from its first record") {
    REQUIRE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    sd::Streamer st(*g);
    st.start(0);
    File f;
    finish_history(st, f);
    REQUIRE_FALSE(st.in_history());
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
    INFO("received " << received << " dropped " << dropped);
    CHECK(received + dropped == static_cast<uint64_t>(kFirst + kRest));
    CHECK(dropped > 0);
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
    REQUIRE(g);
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
    CHECK_FALSE(st.in_history());
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    INFO("important " << important << " exits " << exits << " during_history " << during_history << ": received "
                      << received << " dropped " << dropped << " (" << msgs << " msgs), chunks dropped undemoted "
                      << drops << ", records lost mid-demotion " << lost_demote << ", recovered "
                      << st.counters().records_recovered);
    CHECK(tr != 0);
    CHECK(received + dropped == static_cast<uint64_t>(kFirst + kRest));
    std::set<uint64_t> idx;
    CHECK(floor_indices(f, tr, idx));  // none twice
    CHECK(idx.size() == received);
    CHECK(has_range(idx, kFirst, kFirst + kRest));  // recorded after the overrun: still in tier 0
    if (important) {
        // Retained in tier 1: recovered, except records the producer lost while demoting them (see
        // exited_thread_scenario for the bound).
        if (drops == 0) CHECK(dropped <= lost_demote);
    } else {
        CHECK(dropped > 0);  // Detail records do not leave tier 0
    }
    if (exits) CHECK(f.track_end_count[tr] == 1);
    go_exit.open();
    if (w.joinable()) w.join();
    st.stop();
}

// A thread attaches before the cut, records kFirst Detail zones after it and exits; only then is tier 0 overrun,
// so none of its chunks (the one closed at its exit included) is left when the live walk runs: its source is
// first created from its exit (exit_source), not from a record or from a listed chunk found recycled.
void attached_before_exit_scenario() {
    sd::Global* g = sd::G();
    REQUIRE(g);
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
    INFO("received " << received << " dropped " << dropped << " (" << msgs << " msgs)");
    CHECK(tr != 0);
    // Without the floor in exit_source(): no cursor, the exit is not resolved against the final seq, nothing is
    // reported (dropped 0) and the track is ended silently.
    CHECK(received + dropped == static_cast<uint64_t>(kFirst));
    CHECK(dropped > 0);
    CHECK(msgs == 1);
    CHECK(f.track_end_count[tr] == 1);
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
    REQUIRE(g);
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
    INFO("received " << received << " dropped " << dropped << " (" << msgs << " msgs), chunks dropped undemoted "
                     << hook.drops << ", records lost mid-demotion " << hook.lost_demote << ", recovered "
                     << st.counters().records_recovered);
    CHECK(tr != 0);
    CHECK_FALSE(hook.armed.load());  // the hook ran
    CHECK(once);
    // Without the floor in suspect(): no source, nothing recovered or reported (received 0). Records the producer
    // lost while demoting them are not recovered (exited_thread_scenario); w is the only writer of Important ones.
    CHECK(received + dropped <= static_cast<uint64_t>(kN));
    if (hook.drops == 0) CHECK(received + hook.lost_demote >= static_cast<uint64_t>(kN));
    if (hook.drops == 0 && hook.lost_demote == 0) CHECK(has_range(idx, 0, kN));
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
    REQUIRE(g);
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
    CHECK(received == idx.size());
    go_exit.open();
    w.join();
    st.stop();
}
}  // namespace

TEST_CASE("a thread attached before the connect that had recorded nothing: records lost from tier 0 are reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, false, false);
}

TEST_CASE("a thread attached before the connect that had recorded nothing and exits: its lost records are reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, true, false);
}

TEST_CASE("a thread attached before the connect that had recorded nothing: retained records are recovered") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_scenario(true, false, false);
}

TEST_CASE("a thread attached before the connect: records lost while the history is sent are reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_scenario(false, false, true);
}

TEST_CASE("a thread attached before the connect whose chunks all left tier 0 before its exit was seen: reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_exit_scenario();
}

TEST_CASE("a thread attached before the connect, idle after its listed chunk was recycled: its records recovered") {
    REQUIRE(env().ok);
    wait_disconnected();
    attached_before_suspect_scenario();
}

TEST_CASE("seq floor of an owner parked between push and un-publish: records lost before the cut are not reported") {
    REQUIRE(env().ok);
    wait_disconnected();
    uint64_t received = 0, dropped = 0;
    std::set<uint64_t> idx;
    bool once = false;
    floor_window_scenario(true, 5000, 10, received, dropped, idx, once);
    INFO("received " << received << " dropped " << dropped);
    // Exactly the records after the cut: the 300 discarded before it are not over-reported (a floor stored after
    // the push would be 0 here: 5310), and none is silent (no floor: 914 received, nothing dropped).
    CHECK(received + dropped == 5010);
    CHECK(dropped > 0);
    CHECK(once);
    CHECK(idx.size() == received);
    CHECK((idx.empty() || *idx.begin() >= static_cast<uint64_t>(kFloorPre)));  // none of the discarded ones
    CHECK(has_range(idx, kFloorPre + 5000, kFloorPre + 5010));                 // recorded after the overrun
}

// A regression guard (it also passes without seq floors, and with a floor stored after the push: the 300 records are
// in the history, which sets the cursor to 300 either way): the parked chunk reaches the streamer through the
// history and, still published, as a listed writing chunk; every record arrives once.
TEST_CASE("seq floor of an owner parked between push and un-publish at the cut: every record streamed once") {
    REQUIRE(env().ok);
    wait_disconnected();
    uint64_t received = 0, dropped = 0;
    std::set<uint64_t> idx;
    bool once = false;
    floor_window_scenario(false, 100, 0, received, dropped, idx, once);
    INFO("received " << received << " dropped " << dropped);
    CHECK(received == 400);  // 300 in the history, 100 live
    CHECK(once);
    CHECK(idx.size() == 400);
    CHECK(has_range(idx, 0, 400));
    CHECK(dropped == 0);
}

TEST_CASE("seq floor: records closed after the snapshot are streamed (the floors are read before it)") {
    REQUIRE(env().ok);
    wait_disconnected();
    std::set<uint64_t> idx;
    bool once = false;
    uint64_t dropped = 0, in_history = 0;
    floor_after_snapshot_scenario(idx, once, dropped, in_history);
    INFO("received " << idx.size() << " dropped " << dropped << " in the history " << in_history);
    CHECK(in_history == 0);
    CHECK(once);
    CHECK(idx.size() == 100);
    CHECK(has_range(idx, 0, 100));
    CHECK(dropped == 0);
}

TEST_CASE("an exited thread whose slot was reused before its exit was observed: the lost tail is reported") {
    REQUIRE(env().ok);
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
    REQUIRE(churn_threads_until_reused(tr));
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    INFO("received " << received << " dropped " << dropped);
    CHECK(received == 5);
    CHECK(dropped == 10);
    CHECK(f.track_end_count[tr] == 1);
    st.stop();
}

TEST_CASE("a thread never streamed whose slot was reused before its exit was observed is reported lost") {
    REQUIRE(env().ok);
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
    REQUIRE(churn_threads_until_reused(tr));
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    INFO("received " << received << " dropped " << dropped);
    CHECK(received + dropped == static_cast<uint64_t>(kN));
    CHECK(received == 0);
    CHECK(f.tracks.count(tr) == 1);
    CHECK(f.track_end_count[tr] == 1);
    st.stop();
}

TEST_CASE("recovery of a large gap is spread over passes: the output per pump stays bounded") {
    REQUIRE(env().ok);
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
    MESSAGE("received " << received << " dropped " << dropped << " recovered " << st.counters().records_recovered
                        << " max out " << max_out << " recovering pumps " << recovering_pumps);
    CHECK(received + dropped == kN);
    CHECK(st.counters().records_recovered > 0);
    CHECK(max_out <= kHighWater + (512u << 10));
    CHECK(recovering_pumps >= 2);
    std::set<uint64_t> idx;
    bool dup = false;
    for (const auto& in : f.instants)
        if (in.track == tr && f.name_of(in) == "bulk_recovery") {
            const Arg* a = f.arg(in.args, "i");
            REQUIRE(a);
            dup = dup || !idx.insert(a->u).second;
        }
    CHECK_FALSE(dup);
    st.stop();
}

TEST_CASE("a recovery round finishes while new chunks keep entering the tier it scans") {
    REQUIRE(env().ok);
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
    MESSAGE("received " << received << " dropped " << dropped << " after " << pumps << " pumps, recovery rounds "
                        << st.counters().recovery_scans << ", up to " << max_entered
                        << " chunks entered tier 1 between two pumps");
    CHECK(max_entered > 2);           // the premise: tier 1 filled faster than a recovery step scans
    CHECK(received + dropped == kN);  // the round finished: its gap is recovered or reported
    CHECK(pumps < 3000);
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

TEST_CASE("records demoted after a recovery round began are recovered when the round's open gap gets bounded") {
    REQUIRE(env().ok);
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
    REQUIRE(st.counters().recovery_scans == rounds0 + 1);
    REQUIRE(st.counters().records_recovered > 0);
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
    INFO("received " << received << " dropped " << dropped << " late received " << late
                     << " (lost while demoting: " << late_lost << ")");
    CHECK(received + dropped == total);
    if (late_lost) MESSAGE("og_late check skipped: records were lost while being demoted");
    else CHECK(late == kLate);  // retained in tier 1: recovered, not reported lost
    std::set<uint64_t> idx;
    bool dup = false;
    for (const auto& in : f.instants)
        if (in.track == tr) {
            const Arg* a = f.arg(in.args, "i");
            REQUIRE(a);
            dup = dup || !idx.insert(a->u).second;
        }
    CHECK_FALSE(dup);
    st.stop();
}

TEST_CASE("a thread track defined without a source whose thread is gone from the graveyard is ended after its record") {
    REQUIRE(env().ok);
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
    REQUIRE(f.tracks.count(tr) == 1);  // defined by its OpenZone set
    go.open();
    t.join();  // the zone's record is written after the cut, then the thread exits
    // Its slot goes to another thread and its graveyard entry is overwritten: unknown, no final seq.
    REQUIRE(churn_threads_until_reused(tr));
    for (uint32_t i = 0; i < g->grave_cap + 16; ++i)
        std::thread([] { SVKT_INSTANT("grave_churn", svkt::Level::Detail); }).join();
    REQUIRE_FALSE(sd::lookup_track(*g, tr).known);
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
    CHECK(zones <= 1);
    REQUIRE(f.track_end_count[tr] == 1);
    CHECK(f.track_end.at(tr) == 0);  // ended at an unknown time
    st.stop();
}

TEST_CASE("a thread track defined without a source whose thread recorded nothing is ended once, at its exit") {
    REQUIRE(env().ok);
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
    REQUIRE(f.tracks.count(tr) == 1);  // defined by its OpenZone set
    go.open();
    t.join();
    const sd::TrackInfo ti = sd::lookup_track(*g, tr);
    REQUIRE(ti.final_known);
    REQUIRE(ti.final_seq == 0);
    st.track_maintenance();  // exit_pending finds no source for the track
    feed(f, st.out());
    live_passes(st, f, 30);
    check_clean(f);
    REQUIRE(f.track_end_count[tr] == 1);
    CHECK(f.track_end.at(tr) == ti.t_end);
    st.stop();
}

TEST_CASE("connect history: a thread known only from an open zone that ends after the cut is ended after it") {
    REQUIRE(env().ok);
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
    REQUIRE(f.tracks.count(tr) == 1);  // defined by its OpenZone set
    go.open();
    t.join();                // the zone's record is written after the cut, then the thread exits
    st.track_maintenance();  // before the first live pass (as after a history that took more than a second)
    feed(f, st.out());
    live_passes(st, f, 30);
    check_clean(f);
    size_t zones = 0;
    for (const auto& z : f.zones) zones += z.track == tr && f.name_of(z) == "oz_only";
    CHECK(zones == 1);
    CHECK(f.track_end_count[tr] == 1);
    st.stop();
}

TEST_CASE("an exit observed while the history is sent keeps its final seq when the graveyard overflows") {
    REQUIRE(env().ok);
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
    REQUIRE(st.in_history());
    st.observe_exits();                    // what the server does while track maintenance waits for the history
    overrun_tier0("history exit filler");  // every chunk of it leaves tier 0 unstreamed
    REQUIRE(churn_threads_until_reused(tr));
    // Its graveyard entry is overwritten: neither the graveyard scan nor a lookup knows the thread any more.
    for (uint32_t i = 0; i < g->grave_cap + 16; ++i)
        std::thread([] { SVKT_INSTANT("grave_churn", svkt::Level::Detail); }).join();
    CHECK_FALSE(sd::lookup_track(*g, tr).known);
    File f;
    finish_history(st, f);
    live_passes(st, f, 40);
    check_clean(f);
    uint64_t received = 0, dropped = 0, msgs = 0;
    account_src(f, tr, received, dropped, msgs);
    INFO("received " << received << " dropped " << dropped);
    CHECK(received == 0);
    CHECK(dropped == static_cast<uint64_t>(kN));
    CHECK(f.track_end_count[tr] == 1);
    st.stop();
}

TEST_CASE("an inconclusive open-zone read keeps the previous OpenZone set") {
    REQUIRE(env().ok);
    wait_disconnected();
    sd::Global* g = sd::G();
    REQUIRE(g);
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
    REQUIRE(open_on() >= 1);
    const auto empties0 = empties();

    // A writer that never finishes its seqlock section (or keeps changing the stack): the read fails.
    sd::Context& c = g->slots[tr & (sd::kMaxThreadsLimit - 1)].ctx;
    const uint32_t s0 = c.seq.load();
    c.seq.store(s0 + 1);
    st.open_zones();
    feed(f, st.out());
    c.seq.store(s0);
    CHECK(empties() == empties0);  // no "nothing open any more" for a zone that is still running
    st.open_zones();               // unchanged set: nothing to send
    feed(f, st.out());
    CHECK(empties() == empties0);

    release.open();
    th.join();
    st.open_zones();  // now really closed: the empty set follows
    feed(f, st.out());
    CHECK(empties() == empties0 + 1);
    check_clean(f);
    st.stop();
}

TEST_CASE("empty runtime names and arg keys are real strings; Chrome export follows PROTOCOL 9") {
    REQUIRE(env().ok);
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
    REQUIRE(svkt::save(native.c_str()));
    REQUIRE(svkt::export_chrome_json(chrome.c_str()));

    const File f = load(native);
    check_clean(f);  // includes: every arg key is a defined string
    const uint64_t tr = track_by_name(f, "conformance writer");
    REQUIRE(tr != 0);
    bool zone = false, trunc = false;
    for (const auto& z : f.zones) {
        if (z.track != tr) continue;
        if (f.loc_name(z.loc) == "conf_loc") {
            zone = true;
            CHECK(z.name_id != 0);  // "" is a name, not "use the loc's name"
            CHECK(f.name_of(z).empty());
            const Arg* a = f.arg(z.args, "");
            REQUIRE(a);
            CHECK(a->u == 7);
        }
        if (f.loc_name(z.loc) == "conf_trunc_loc") trunc = (z.flags & svkt::proto::flags::Truncated) != 0;
    }
    CHECK(zone);
    CHECK(trunc);

    const std::vector<uint8_t> bytes = read_all(chrome);
    const std::string text(bytes.begin(), bytes.end());
    json::Value root;
    std::string err;
    REQUIRE_MESSAGE(json::parse(text, root, err), err);
    const json::Value* evs = root.get("traceEvents");
    REQUIRE(evs);
    double tid = -1;
    for (const json::Value& e : evs->arr)
        if (e.s("ph") == "M" && e.s("name") == "thread_name" && e.get("args") &&
            e.get("args")->s("name") == "conformance writer")
            tid = e.get("tid")->num;
    REQUIRE(tid >= 0);
    int zones = 0, messages = 0, counters = 0;
    for (const json::Value& e : evs->arr) {
        const json::Value* t = e.get("tid");
        if (e.s("ph") == "M" || !t || t->num != tid) continue;
        const json::Value* a = e.get("args");
        REQUIRE(a);
        CHECK(e.s("name") != "<unnamed>");
        CHECK_FALSE(a->get("svkt_cross_context"));
        if (e.s("ph") == "X") {
            ++zones;
            if (a->get("")) {  // conf_loc: args 1:1, the application's own svkt_truncated included
                CHECK(e.s("name").empty());
                CHECK(a->keys.size() == 2);
                CHECK(a->get("svkt_truncated"));
            } else {
                CHECK_FALSE(a->get("svkt_truncated"));
            }
        } else if (e.s("cat") == "message") {
            ++messages;
            CHECK(e.s("name").empty());
            CHECK(a->keys.size() == 2);  // text, level
        } else if (e.s("ph") == "C") {
            ++counters;
            CHECK(e.s("name").empty());
            REQUIRE(a->get(""));
            CHECK(a->get("")->num == 2.5);
        }
    }
    CHECK(zones == 2);
    CHECK(messages == 1);
    CHECK(counters == 1);
}

TEST_CASE("texts the wire cuts at 4096 bytes are flagged TRUNCATED; Chrome export names flow points") {
    // PROTOCOL 1: a string value is at most 4096 bytes, producers truncate AND flag. The recording side bounds a
    // string only by the call's budget, which may be larger. PROTOCOL 5.4: a flow point is named after its loc in
    // the Chrome export too, as on the wire.
    REQUIRE(env().ok);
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
    REQUIRE(svkt::save(native.c_str()));
    REQUIRE(svkt::export_chrome_json(chrome.c_str()));

    const File f = load(native);
    check_clean(f);
    const uint64_t tr = track_by_name(f, "cut writer");
    REQUIRE(tr != 0);
    const auto truncated = [](uint16_t fl) { return (fl & svkt::proto::flags::Truncated) != 0; };
    int seen = 0;
    for (const auto& z : f.zones) {
        if (z.track != tr) continue;
        const std::string loc = f.loc_name(z.loc);
        INFO(loc);
        if (loc == "cut_arg") {
            ++seen;
            const Arg* a = f.arg(z.args, "blob");
            REQUIRE(a);
            CHECK(a->s.size() == proto::kMaxTextBytes);
            CHECK(truncated(z.flags));
        } else if (loc == "cut_name") {
            ++seen;
            CHECK(f.name_of(z).size() == proto::kMaxTextBytes);
            CHECK(truncated(z.flags));
        } else if (loc == "fit_arg") {
            ++seen;
            const Arg* a = f.arg(z.args, "blob");
            REQUIRE(a);
            CHECK(a->s.size() == proto::kMaxTextBytes);
            CHECK_FALSE(truncated(z.flags));
        }
    }
    for (const auto& in : f.instants) {
        if (in.track != tr || f.loc_name(in.loc) != "cut_instant") continue;
        ++seen;
        CHECK(f.name_of(in).size() == proto::kMaxTextBytes);
        CHECK(truncated(in.flags));
    }
    CHECK(seen == 4);

    const std::vector<uint8_t> bytes = read_all(chrome);
    json::Value root;
    std::string err;
    REQUIRE_MESSAGE(json::parse(std::string(bytes.begin(), bytes.end()), root, err), err);
    const json::Value* evs = root.get("traceEvents");
    REQUIRE(evs);
    double tid = -1;
    for (const json::Value& e : evs->arr)
        if (e.s("ph") == "M" && e.s("name") == "thread_name" && e.get("args") &&
            e.get("args")->s("name") == "cut writer")
            tid = e.get("tid")->num;
    REQUIRE(tid >= 0);
    int begins = 0, ends = 0;
    for (const json::Value& e : evs->arr) {
        const json::Value* t = e.get("tid");
        if (e.s("cat") != "svkt.flow" || !t || t->num != tid) continue;
        if (e.s("ph") == "s") {
            ++begins;
            REQUIRE(e.get("args"));
            CHECK(e.get("args")->s("name") == "post");
        } else if (e.s("ph") == "f") {
            ++ends;
            CHECK_FALSE(e.get("args"));  // an unnamed point: no args
        }
    }
    CHECK(begins == 1);
    CHECK(ends == 1);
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

TEST_CASE("tier coverage: a discard range read torn never claims reduced detail until the end of time") {
    REQUIRE(env().ok);
    sd::Global* g = sd::G();
    REQUIRE(g);
    REQUIRE(g->ntiers >= 2);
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
    REQUIRE(ok);
    CHECK(g_tear_hits.load() >= 1);
    for (const sd::CoverageInfo& c : snap.coverage) {
        if (c.src != src) continue;
        INFO("tier " << int(c.tier) << ": " << c.t_first << ".." << c.t_last);
        CHECK(c.t_last != ~0ull);
        CHECK(c.t_first <= c.t_last);
    }
}

#if !defined(_WIN32)
TEST_CASE("a fork()ed child never blocks in stats() while parent threads are inside it") {
    REQUIRE(env().ok);
    REQUIRE(svkt::stats().port != 0);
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
        REQUIRE(p > 0);
        int st = 0;
        REQUIRE(::waitpid(p, &st, 0) == p);
        if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) ++hung;
        else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) ++bad;
    }
    stop = true;
    for (auto& t : pollers) t.join();
    MESSAGE(forks << " forks");
    CHECK(hung == 0);
    CHECK(bad == 0);
    CHECK(svkt::stats().port != 0);  // the parent's server is untouched
}
#endif

TEST_CASE("shutdown sends Goodbye and removes the registry file") {
    REQUIRE(env().ok);
    const std::string path = sd::registry_file_path(svkt::instance_id());
    CHECK(fs::exists(path));
    Consumer a;
    REQUIRE(connect_history(a));
    svkt::shutdown();
    a.pump_until([](const File& x) { return x.goodbye; }, 3000);
    CHECK(a.f.goodbye);
    a.pump_for(300);
    CHECK(a.closed());
    CHECK_FALSE(fs::exists(path));
    CHECK(svkt::stats().port == 0);
    CHECK_FALSE(svkt::stats().client_connected);

    // init() after shutdown() restarts the server (and discovery) with the original config
    REQUIRE(svkt::init(svkt::Config{}));
    const uint16_t port2 = svkt::stats().port;
    REQUIRE(port2 != 0);
    CHECK(fs::exists(path));
    SVKT_INSTANT("after_restart");
    Consumer b;
    REQUIRE(b.connect(port2));
    REQUIRE(b.pump_until([](const File& x) { return x.history_end; }, 20000));
    CHECK(count_instants(b.f, "after_restart") == 1);
    check_clean(b.f);
    b.bye();
    b.pump_for(200);
    svkt::shutdown();
    CHECK_FALSE(fs::exists(path));
}

TEST_CASE("init() after a shutdown that timed out on a long save restarts the server") {
    REQUIRE(env().ok);
    sd::ServerTestHooks h = test_hooks();
    h.save_delay_ms = 4500;  // longer than shutdown() waits for the save worker (3 s)
    sd::server_set_test_hooks(h);
    REQUIRE(svkt::init(svkt::Config{}));
    const uint16_t port = svkt::stats().port;
    REQUIRE(port != 0);
    {
        Consumer a;
        REQUIRE(a.connect(port));
        REQUIRE(a.pump_until([](const File& x) { return x.history_end; }, 20000));
        a.save_request(1, 0, "slow");
        a.pump_for(300);  // the save worker took the job
        svkt::shutdown();
    }
    sd::server_set_test_hooks(test_hooks());
    REQUIRE(svkt::init(svkt::Config{}));
    const uint16_t port2 = svkt::stats().port;
    CHECK(port2 != 0);
    if (port2 != 0) {
        Consumer b;
        REQUIRE(b.connect(port2));
        CHECK(b.pump_until([](const File& x) { return x.history_end; }, 20000));
        check_clean(b.f);
        b.bye();
        b.pump_for(200);
    }
    svkt::shutdown();
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));  // the old save worker finishes
}
