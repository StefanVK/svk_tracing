// End-to-end tests of the public API: record -> save() -> decode, export, threads, fibers,
// cross-context zones, open zones, levels, stats.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core.hpp"
#include "json_check.hpp"
#include "platform.hpp"
#include "snapshot.hpp"
#include "test_common.hpp"

#include <svkt/coro.hpp>
#include <svkt/svkt_c.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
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
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace svkt_test;
namespace proto = svkt::proto;

namespace {

void ensure_init() {
    static bool done = [] {
        svkt::Config c = test_config();
        c.process_name = "svkt_api_test";
        c.tiers = {{16ull << 20, svkt::Level::Detail},
                   {4ull << 20, svkt::Level::Normal},
                   {2ull << 20, svkt::Level::Important}};
        c.max_threads = 64;
        c.max_fibers = 256;
        return svkt::init(c);
    }();
    REQUIRE(done);
    REQUIRE(svkt::is_active());
}

std::vector<const Zone*> zones_named(const File& f, const std::string& name) {
    std::vector<const Zone*> v;
    for (const auto& z : f.zones)
        if (f.name_of(z) == name) v.push_back(&z);
    return v;
}

void check_clean(const File& f) {
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(f.errors.empty());
    CHECK(f.has_hello);
    CHECK(f.has_system_info);  // right after Hello in saves too (PROTOCOL 8)
    CHECK(f.history_begin);
    CHECK(f.history_end);
    CHECK(f.undefined_refs == 0);
}

enum class Mode : int8_t { A = -3 };

void named_function_for_test() { SVKT_FUNCTION(); }

// The zone types behind the macros, for zones that are not the scope of a macro (begun on one thread and
// ended on another, kept on the heap): no payload / the 256-byte buffer of a named zone.
using PlainZone = svkt::detail::ZoneN<0>;
using ArgZone = svkt::detail::ZoneN<svkt::detail::kNamedBytes>;

}  // namespace

TEST_CASE("hello, clocks and basic zones round trip") {
    ensure_init();
    {
        SVKT_ZONE("rt_outer");
        {
            SVKT_ZONE("rt_inner_detail", svkt::Level::Detail);
            SVKT_ZONE("rt_colored", svkt::Level::Critical, svkt::Color{0x123456});
        }
        named_function_for_test();
    }
    File f = save_and_load("basic.svkt");
    check_clean(f);
    CHECK(f.hello.version == 1);
    CHECK(f.hello.process == "svkt_api_test");
    CHECK(f.hello.instance == svkt::instance_id());
    CHECK((f.hello.caps & proto::caps::PingPong) != 0);
    CHECK(f.hello.lib.rfind("svkt-cpp", 0) == 0);
    CHECK(f.hello.ns_per_tick > 0);
    CHECK(f.history_reason == 1);
    REQUIRE(f.clocks.size() >= 2);
    for (size_t i = 1; i < f.clocks.size(); ++i) {
        CHECK(f.clocks[i].ticks >= f.clocks[i - 1].ticks);
        CHECK(f.clocks[i].mono >= f.clocks[i - 1].mono);
    }
    auto outer = zones_named(f, "rt_outer");
    auto inner = zones_named(f, "rt_inner_detail");
    auto colored = zones_named(f, "rt_colored");
    std::vector<const Zone*> fn;
    for (const auto& z : f.zones) {
        const std::string n = f.name_of(z);
        if (n.size() >= 23 && n.compare(n.size() - 23, 23, "named_function_for_test") == 0) fn.push_back(&z);
    }
    REQUIRE(outer.size() == 1);
    REQUIRE(inner.size() == 1);
    REQUIRE(colored.size() == 1);
    REQUIRE(fn.size() == 1);
    CHECK(outer[0]->depth == 0);
    CHECK(inner[0]->depth == 1);
    CHECK(colored[0]->depth == 2);
    CHECK(fn[0]->depth == 1);
    CHECK(outer[0]->level == 1);
    CHECK(inner[0]->level == 0);
    CHECK(colored[0]->level == 3);
    CHECK(f.locs.at(colored[0]->loc).color == 0x123456);
    CHECK(f.locs.at(colored[0]->loc).level == 3);
    CHECK(f.str(f.locs.at(colored[0]->loc).file).find("test_api.cpp") != std::string::npos);
    CHECK(f.locs.at(colored[0]->loc).line > 0);
    CHECK(outer[0]->t0 <= inner[0]->t0);
    CHECK(inner[0]->t1 <= outer[0]->t1);
    CHECK(inner[0]->track == outer[0]->track);
    CHECK(f.tracks.at(outer[0]->track).kind == 0);
}

TEST_CASE("zone args, runtime names and zone-bound flows") {
    ensure_init();
    const uint64_t fid = svkt::new_flow_id();
    std::string dyn = "dynamic_name_";
    dyn += "42";
    {
        SVKT_ZONE_NAMED(z, "zx_named");
        z.arg("i", -5).arg("u", uint64_t{1} << 60).arg("d", 2.5).arg("b", false);
        z.arg("cs", "c-string").arg("str", std::string("std::string")).arg("sv", std::string_view("view"));
        z.arg("enum", Mode::A).arg("small_u", 7u);
        z.flow_begin(fid);
    }
    {
        SVKT_ZONE("zx_dyn_site").name(dyn);
        dyn.assign("OVERWRITTEN");  // the name was copied at begin
    }
    {
        SVKT_ZONE("zx_args").args("k1", 1, "k2", "two");
    }
    {
        SVKT_ZONE_NAMED(z2, "zx_named_site");
        z2.name(std::string_view("zx_named_dyn"));
        z2.flow_step(fid).flow_end(fid).name("zx_renamed");
    }
    File f = save_and_load("zoneex.svkt");
    check_clean(f);
    auto zn = zones_named(f, "zx_named");
    REQUIRE(zn.size() == 1);
    const Zone& z = *zn[0];
    CHECK((z.flags & proto::flags::HasArgs) != 0);
    CHECK((z.flags & proto::flags::HasFlows) != 0);
    CHECK((z.flags & proto::flags::Truncated) == 0);
    REQUIRE(z.flows.size() == 1);
    CHECK(z.flows[0].phase == 1);
    CHECK(z.flows[0].id == fid);
    REQUIRE(f.arg(z.args, "i"));
    CHECK(f.arg(z.args, "i")->type == 1);
    CHECK(static_cast<int64_t>(f.arg(z.args, "i")->u) == -5);
    CHECK(f.arg(z.args, "u")->type == 2);
    CHECK(f.arg(z.args, "u")->u == (uint64_t{1} << 60));
    CHECK(f.arg(z.args, "d")->f == 2.5);
    CHECK(f.arg(z.args, "b")->type == 4);
    CHECK(f.arg(z.args, "b")->u == 0);
    CHECK(f.arg(z.args, "cs")->s == "c-string");
    CHECK(f.arg(z.args, "str")->s == "std::string");
    CHECK(f.arg(z.args, "sv")->s == "view");
    CHECK(static_cast<int64_t>(f.arg(z.args, "enum")->u) == -3);
    CHECK(f.arg(z.args, "small_u")->u == 7);

    auto zd = zones_named(f, "dynamic_name_42");
    REQUIRE(zd.size() == 1);
    CHECK(f.loc_name(zd[0]->loc) == "zx_dyn_site");  // the site's name stays the fallback
    CHECK(zones_named(f, "OVERWRITTEN").empty());
    CHECK(zones_named(f, "zx_dyn_site").empty());
    auto za = zones_named(f, "zx_args");
    REQUIRE(za.size() == 1);
    CHECK(f.arg(za[0]->args, "k1")->u == 1);
    CHECK(f.arg(za[0]->args, "k2")->s == "two");
    auto zr = zones_named(f, "zx_renamed");
    REQUIRE(zr.size() == 1);  // last name wins
    CHECK(zones_named(f, "zx_named_dyn").empty());
    REQUIRE(zr[0]->flows.size() == 2);
    CHECK(zr[0]->flows[0].phase == 2);
    CHECK(zr[0]->flows[1].phase == 3);
    CHECK(zr[0]->flows[1].id == fid);
}

TEST_CASE("truncation of names and args through the full pipeline") {
    ensure_init();
    std::string longval;
    for (int i = 0; i < 150; ++i) longval += "\xC3\xA9";  // é, 2 bytes each
    {
        SVKT_ZONE_NAMED(z, "trunc_zone");
        z.arg("long", longval);
    }
    File f = save_and_load("trunc.svkt");
    check_clean(f);
    auto zs = zones_named(f, "trunc_zone");
    REQUIRE(zs.size() == 1);
    CHECK((zs[0]->flags & proto::flags::Truncated) != 0);
    const Arg* a = f.arg(zs[0]->args, "long");
    REQUIRE(a);
    CHECK(a->s.size() % 2 == 0);
    CHECK(a->s.size() < longval.size());
    CHECK(longval.compare(0, a->s.size(), a->s) == 0);
}

TEST_CASE("instants, counters, messages, frames and standalone flows") {
    ensure_init();
    const uint64_t fid = svkt::new_flow_id();
    std::string longmsg(3000, 'x');
    {
        SVKT_ZONE("ev_parent");
        SVKT_INSTANT("ev_instant");
        SVKT_INSTANT("ev_instant_crit", svkt::Level::Critical);
        SVKT_INSTANT("ev_instant_args").args("n", 3, "s", "abc");
        SVKT_PLOT("ev_plot", 1.5);
        SVKT_PLOT("ev_plot_site", 42).name(std::string("ev_plot_dyn"));
        SVKT_MESSAGE(svkt::Level::Important, "ev hello message");
        SVKT_MESSAGEF(svkt::Level::Normal, "ev formatted %d %s", 17, "ok");
        SVKT_MESSAGEF(svkt::Level::Normal, "%s", longmsg.c_str());
        SVKT_FRAME("ev_camera0");
        SVKT_FLOW_BEGIN(fid);
        SVKT_FLOW_END(fid);
    }
    SVKT_FLOW_STEP(fid);  // no zone open: depth = innermost marker
    // Named points: the application says what each one is.
    const uint64_t fid_named = svkt::new_flow_id();
    SVKT_FLOW_BEGIN(fid_named, "post");
    SVKT_FLOW_STEP(fid_named, "hop");
    if (fid_named != 0) SVKT_FLOW_END(fid_named, "run");  // a single statement in an unbraced if
    File f = save_and_load("events.svkt");
    check_clean(f);
    auto parent = zones_named(f, "ev_parent");
    REQUIRE(parent.size() == 1);
    int found = 0;
    for (const auto& i : f.instants) {
        std::string n = f.name_of(i);
        if (n == "ev_instant") {
            ++found;
            CHECK(i.level == 1);
        }
        if (n == "ev_instant_crit") {
            ++found;
            CHECK(i.level == 3);
        }
        if (n == "ev_instant_args") {
            ++found;
            CHECK(f.arg(i.args, "n")->u == 3);
            CHECK(f.arg(i.args, "s")->s == "abc");
        }
        if (n.rfind("ev_", 0) == 0) {
            CHECK(i.t >= parent[0]->t0);
            CHECK(i.t <= parent[0]->t1);
        }
    }
    CHECK(found == 3);
    int counters = 0;
    for (const auto& c : f.counters) {
        if (f.name_of(c) == "ev_plot") {
            ++counters;
            CHECK(c.value == 1.5);
        }
        if (f.name_of(c) == "ev_plot_dyn") {
            ++counters;
            CHECK(c.value == 42);
        }
        CHECK(f.name_of(c) != "ev_plot_site");  // the runtime name replaces the site's
    }
    CHECK(counters == 2);
    int msgs = 0;
    for (const auto& m : f.messages) {
        if (m.text == "ev hello message") {
            ++msgs;
            CHECK(m.level == 2);
        }
        if (m.text == "ev formatted 17 ok") {
            ++msgs;
            CHECK(m.level == 1);
        }
        if (m.text.size() == 1024 && m.text[0] == 'x') {
            ++msgs;
            CHECK((m.flags & proto::flags::Truncated) != 0);
        }
    }
    CHECK(msgs == 3);
    int frames = 0;
    for (const auto& fr : f.frames)
        if (f.name_of(fr) == "ev_camera0") {
            ++frames;
            CHECK(fr.level == 2);
        }
    CHECK(frames == 1);
    std::vector<const FlowRec*> fl;
    for (const auto& x : f.flows)
        if (x.id == fid) fl.push_back(&x);
    REQUIRE(fl.size() == 3);
    CHECK(fl[0]->phase == 1);
    CHECK(fl[0]->depth == parent[0]->depth);  // bound to the innermost open zone
    CHECK(fl[1]->phase == 3);
    CHECK(fl[2]->phase == 2);
    for (const FlowRec* x : fl) CHECK(x->name_id == 0);  // SVKT_FLOW_*: a location without a name, so no name
    std::vector<std::string> named;
    for (const auto& x : f.flows)
        if (x.id == fid_named) named.push_back(std::to_string(x.phase) + ":" + f.str(x.name_id));
    CHECK(named == std::vector<std::string>{"1:post", "2:hop", "3:run"});
    CHECK(fl[2]->depth == proto::kFlowDepthInnermost);
}

TEST_CASE("severity: warn / error instants, messages and zones; default level Critical, explicit level wins") {
    ensure_init();
    const int code = 7;
    const std::string longmsg(3000, 'w');
    {
        SVKT_ZONE("sev_parent");
        SVKT_INSTANT("sev_info");
        SVKT_WARN("sev_warn");
        SVKT_ERROR("sev_error");
        SVKT_WARN("sev_warn_detail", svkt::Level::Detail);
        SVKT_ERROR("sev_error_normal", svkt::Level::Normal);
        SVKT_WARN("sev_warn_args").args("code", code);
        SVKT_ERROR("sev_error_args").args("code", code, "what", "grab");
        SVKT_WARN("sev_warn_args_important", svkt::Level::Important).args("k", 1);
        SVKT_ERROR("sev_error_args_detail", svkt::Level::Detail).args("k", 2);
        SVKT_INSTANT("sev_warn_option", svkt::Severity::Warning);  // the option: default level Critical too
        SVKT_INSTANT("sev_error_option_detail", svkt::Severity::Error | svkt::Level::Detail);
        // A run-time severity is a chained call: it keeps the site's level.
        const svkt::Severity runtime = code > 0 ? svkt::Severity::Error : svkt::Severity::Info;
        SVKT_INSTANT("sev_runtime", svkt::Level::Detail).severity(runtime);
        SVKT_MESSAGE(svkt::Level::Normal, "sev plain message");
        SVKT_MESSAGE(svkt::Severity::Warning, "sev warn message");
        SVKT_MESSAGEF(svkt::Severity::Warning, "sev warn %d", code);
        SVKT_MESSAGE(svkt::Severity::Error, "sev error message");
        SVKT_MESSAGEF(svkt::Severity::Error, "sev error %s", "formatted");
        SVKT_MESSAGE(svkt::Level::Normal | svkt::Severity::Warning, "sev normal warning");
        SVKT_MESSAGEF(svkt::Severity::Error | svkt::Level::Detail, "sev detail %s", "error");
        SVKT_MESSAGE(svkt::Level::Important | svkt::Severity::Info, "sev info message");
        SVKT_MESSAGE(svkt::Severity::Warning, longmsg);  // truncated: TRUNCATED and the severity together
        {
            SVKT_ZONE_NAMED(z, "sev_zone_error");
            z.severity(svkt::Severity::Warning).severity(svkt::Severity::Error);  // the last call wins
        }
        {
            SVKT_ZONE_NAMED(z, "sev_zone_warn_args");
            z.arg("k", 1).severity(svkt::Severity::Warning);
        }
        {
            SVKT_ZONE_NAMED(z, "sev_zone_back_to_info");
            z.severity(svkt::Severity::Error).severity(svkt::Severity::Info);
        }
        {
            SVKT_ZONE_NAMED(z, "sev_zone_plain");
            z.arg("k", 1);
        }
    }
    // The runtime filter applies unchanged: a Normal warning is filtered, a (default) Critical one kept.
    svkt::set_min_level(svkt::Level::Critical);
    SVKT_WARN("sev_filtered_normal", svkt::Level::Normal);
    SVKT_MESSAGE(svkt::Severity::Error, "sev kept at critical");
    SVKT_MESSAGE(svkt::Level::Important | svkt::Severity::Error, "sev filtered important");
    SVKT_ERROR("sev_kept_critical");
    svkt::set_min_level(svkt::Level::Detail);

    File f = save_and_load("severity.svkt");
    check_clean(f);
    struct Want {
        uint8_t level, severity;
    };
    const std::map<std::string, Want> want_instants = {
        {"sev_info", {1, 0}},
        {"sev_warn", {3, 1}},
        {"sev_error", {3, 2}},
        {"sev_warn_detail", {0, 1}},
        {"sev_error_normal", {1, 2}},
        {"sev_warn_args", {3, 1}},
        {"sev_error_args", {3, 2}},
        {"sev_warn_args_important", {2, 1}},
        {"sev_error_args_detail", {0, 2}},
        {"sev_warn_option", {3, 1}},
        {"sev_error_option_detail", {0, 2}},
        {"sev_runtime", {0, 2}},
        {"sev_kept_critical", {3, 2}},
    };
    std::map<std::string, int> seen;
    for (const auto& i : f.instants) {
        const std::string n = f.name_of(i);
        if (n.rfind("sev_", 0) != 0) continue;
        ++seen[n];
        auto it = want_instants.find(n);
        REQUIRE_MESSAGE(it != want_instants.end(), n);
        INFO(n);
        CHECK(i.level == it->second.level);
        CHECK(i.severity == it->second.severity);
        CHECK(severity_of(i.flags) == i.severity);
        CHECK(f.locs.at(i.loc).level == it->second.level);  // the location carries the level, not the severity
    }
    for (const auto& kv : want_instants) CHECK_MESSAGE(seen[kv.first] == 1, kv.first);
    for (const auto& i : f.instants) {
        const std::string n = f.name_of(i);
        if (n == "sev_error_args") {
            CHECK(f.arg(i.args, "code")->u == 7);
            CHECK(f.arg(i.args, "what")->s == "grab");
            CHECK(i.args.size() == 2);  // the severity is not an arg
            CHECK((i.flags & proto::flags::HasArgs) != 0);
        }
        if (n == "sev_warn") CHECK((i.flags & ~proto::flags::SeverityMask) == 0);
    }

    const std::map<std::string, Want> want_msgs = {
        {"sev plain message", {1, 0}}, {"sev warn message", {3, 1}},    {"sev warn 7", {3, 1}},
        {"sev error message", {3, 2}}, {"sev error formatted", {3, 2}}, {"sev normal warning", {1, 1}},
        {"sev detail error", {0, 2}},  {"sev info message", {2, 0}},    {"sev kept at critical", {3, 2}},
    };
    std::map<std::string, int> seen_msgs;
    bool long_seen = false;
    for (const auto& m : f.messages) {
        if (m.text.size() == 1024 && m.text[0] == 'w') {
            long_seen = true;
            CHECK((m.flags & proto::flags::Truncated) != 0);
            CHECK(m.severity == 1);
            CHECK(m.level == 3);
            continue;
        }
        if (m.text.rfind("sev ", 0) != 0) continue;
        ++seen_msgs[m.text];
        auto it = want_msgs.find(m.text);
        REQUIRE_MESSAGE(it != want_msgs.end(), m.text);
        INFO(m.text);
        CHECK(m.level == it->second.level);
        CHECK(m.severity == it->second.severity);
        CHECK((m.flags & proto::flags::Truncated) == 0);
    }
    CHECK(long_seen);
    for (const auto& kv : want_msgs) CHECK_MESSAGE(seen_msgs[kv.first] == 1, kv.first);

    const std::map<std::string, int> want_zones = {
        {"sev_parent", 0},     {"sev_zone_error", 2}, {"sev_zone_warn_args", 1}, {"sev_zone_back_to_info", 0},
        {"sev_zone_plain", 0},
    };
    for (const auto& kv : want_zones) {
        auto zs = zones_named(f, kv.first);
        REQUIRE_MESSAGE(zs.size() == 1, kv.first);
        INFO(kv.first);
        CHECK(zs[0]->severity == kv.second);
        CHECK(zs[0]->level == 1);  // a zone's severity does not change its level
    }
    CHECK(f.arg(zones_named(f, "sev_zone_warn_args")[0]->args, "k")->u == 1);
    // Every other record of this test is Info (no stray severity bits).
    for (const auto& c : f.counters) CHECK(c.severity == 0);
    for (const auto& fr : f.frames) CHECK(fr.severity == 0);
    for (const auto& fl : f.flows) CHECK(fl.severity == 0);
}

TEST_CASE("severity in the Chrome JSON export: \",warning\" / \",error\" appended to cat, never an arg") {
    ensure_init();
    {
        SVKT_ZONE("jsev_parent");
        SVKT_INSTANT("jsev_info");
        SVKT_WARN("jsev_warn");
        SVKT_ERROR("jsev_error").args("code", 3);
        SVKT_WARN("jsev_warn_detail", svkt::Level::Detail);
        SVKT_MESSAGE(svkt::Severity::Warning, "jsev warn message");
        SVKT_MESSAGEF(svkt::Severity::Error, "jsev error %d", 5);
        SVKT_MESSAGE(svkt::Level::Normal, "jsev info message");
        {
            SVKT_ZONE_NAMED(z, "jsev_zone_error");
            z.severity(svkt::Severity::Error);
        }
    }
    std::string p = temp_path("severity.json");
    REQUIRE(svkt::export_chrome_json(p.c_str()));
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    in.close();
    std::error_code ec;
    std::filesystem::remove(p, ec);
    json::Value v;
    std::string err;
    REQUIRE_MESSAGE(json::parse(ss.str(), v, err), err);
    const json::Value* evs = v.get("traceEvents");
    REQUIRE(evs);
    std::map<std::string, std::string> cat;  // ph:name -> cat
    std::map<std::string, std::vector<std::string>> arg_keys;
    for (const auto& e : evs->arr) {
        const std::string name = e.s("name");
        if (name.rfind("jsev", 0) != 0) continue;
        const std::string key = e.s("ph") + ":" + name;
        CHECK_MESSAGE(cat.count(key) == 0, key);
        cat[key] = e.s("cat");
        if (const json::Value* a = e.get("args")) arg_keys[key] = a->keys;
    }
    CHECK(cat["X:jsev_parent"] == "normal");
    CHECK(cat["i:jsev_info"] == "normal");
    CHECK(cat["i:jsev_warn"] == "critical,warning");
    CHECK(cat["i:jsev_error"] == "critical,error");
    CHECK(cat["i:jsev_warn_detail"] == "detail,warning");
    CHECK(cat["i:jsev warn message"] == "message,warning");
    CHECK(cat["i:jsev error 5"] == "message,error");
    CHECK(cat["i:jsev info message"] == "message");
    CHECK(cat["X:jsev_zone_error"] == "normal,error");
    // args are exactly the record's args (Message: exactly {text, level})
    CHECK(arg_keys["i:jsev_error"] == std::vector<std::string>{"code"});
    CHECK(arg_keys["i:jsev_warn"].empty());
    CHECK(arg_keys["X:jsev_zone_error"].empty());
    CHECK(arg_keys["i:jsev warn message"] == std::vector<std::string>{"text", "level"});
}

TEST_CASE("levels: runtime min_level filter") {
    ensure_init();
    svkt::set_min_level(svkt::Level::Important);
    CHECK(svkt::min_level() == svkt::Level::Important);
    {
        SVKT_ZONE("lvl_normal_filtered");
        SVKT_ZONE("lvl_important_kept", svkt::Level::Important);
    }
    svkt::set_min_level(svkt::Level::Detail);
    {
        SVKT_ZONE("lvl_detail_kept", svkt::Level::Detail);
    }
    File f = save_and_load("levels.svkt");
    check_clean(f);
    CHECK(zones_named(f, "lvl_normal_filtered").empty());
    REQUIRE(zones_named(f, "lvl_important_kept").size() == 1);
    CHECK(zones_named(f, "lvl_important_kept")[0]->depth == 0);
    CHECK(zones_named(f, "lvl_detail_kept").size() == 1);
}

TEST_CASE("min_level() may be read while another thread changes it") {
    // svkt::min_level() takes no lock: it must not race with set_min_level() (run under TSan).
    ensure_init();
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const svkt::Level l = svkt::min_level();
            if (l != svkt::Level::Detail && l != svkt::Level::Important) bad.fetch_add(1);
        }
    });
    for (int i = 0; i < 2000; ++i) svkt::set_min_level((i & 1) ? svkt::Level::Important : svkt::Level::Detail);
    svkt::set_min_level(svkt::Level::Detail);
    stop = true;
    reader.join();
    CHECK(bad.load() == 0);
    CHECK(svkt::min_level() == svkt::Level::Detail);
}

TEST_CASE("the OS thread name is picked up when a thread attaches") {
    ensure_init();
    std::string got;
    std::thread([&] {
        svkt::detail::os::set_current_thread_name("native-\xC3\xA4-name");  // "native-a-umlaut-name" (UTF-8)
        got = svkt::detail::current_slot()->name;
    }).join();
    CHECK(got == "native-\xC3\xA4-name");
#if defined(_WIN32)
    // A description longer than the stack buffer: truncated to 63 bytes at a code-point boundary.
    std::string long_name;
    std::wstring long_wide;
    for (int i = 0; i < 150; ++i) {
        long_name += "\xC3\xA4";
        long_wide += static_cast<wchar_t>(0x00E4);
    }
    std::thread([&] {
        SetThreadDescription(GetCurrentThread(), long_wide.c_str());
        got = svkt::detail::current_slot()->name;
    }).join();
    CHECK(got == long_name.substr(0, 62));
#endif
}

TEST_CASE("open-zone reads never pair a reused fiber entry's new track with the previous fiber's zones") {
    // Fiber entries are reused (max_fibers = 256 here). The reset of a reused entry (depth, track)
    // must be inside the open-stack seqlock, or a concurrent read_open_zones() can validate the
    // previous fiber's depth/entries together with the new fiber's track.
    ensure_init();
    static constinit svkt::SourceLoc loc_even{"reuse even", "f", "test_api.cpp", 1, 0, svkt::Level::Normal};
    static constinit svkt::SourceLoc loc_odd{"reuse odd", "f", "test_api.cpp", 2, 0, svkt::Level::Normal};
    auto Gp = svkt::detail::G();
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> mismatches{0}, zones_seen{0};
    std::thread reader([&] {
        std::vector<svkt::detail::OpenZoneInfo> out;
        while (!stop.load(std::memory_order_relaxed)) {
            for (uint32_t i = 0; i < Gp->max_fibers; ++i) {
                out.clear();
                svkt::detail::read_open_zones(&Gp->fibers[i].ctx, out);
                for (const auto& z : out) {
                    if (z.loc != loc_even.id.load() && z.loc != loc_odd.id.load()) continue;  // other tests
                    zones_seen.fetch_add(1, std::memory_order_relaxed);
                    const uint64_t id = z.track & ~svkt::detail::kFiberTrackBit;
                    const uint32_t want = ((id >> 8) & 1) ? loc_odd.id.load() : loc_even.id.load();
                    if (z.loc != want) mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    });
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < t_end) {
        for (int i = 0; i < 256; ++i) {
            auto f = std::make_unique<svkt::Fiber>("reuse");
            const uint64_t id = f->track_id() & ~svkt::detail::kFiberTrackBit;
            svkt::detail::ZoneState z;
            // left open: the entry is reused while its depth is 1 (a zone open when the fiber ended)
            svkt::detail::zone_begin_fiber(z, ((id >> 8) & 1) ? loc_odd : loc_even, *f);
        }
    }
    stop = true;
    reader.join();
    MESSAGE("open zones seen " << zones_seen.load() << ", mismatched " << mismatches.load());
    CHECK(zones_seen.load() > 0);
    CHECK(mismatches.load() == 0);
}

TEST_CASE("thread exit: records survive and names resolve") {
    ensure_init();
    uint64_t os_tid = 0;
    std::thread t([&] {
        svkt::set_thread_name("exiting-worker");
        os_tid = svkt::detail::current_slot()->os_tid;
        for (int i = 0; i < 100; ++i) {
            SVKT_ZONE("exit_zone");
        }
    });
    t.join();
    File f = save_and_load("exit.svkt");
    check_clean(f);
    auto zs = zones_named(f, "exit_zone");
    REQUIRE(zs.size() == 100);
    const uint64_t track = zs[0]->track;
    for (auto* z : zs) CHECK(z->track == track);
    CHECK(f.track_name(track) == "exiting-worker");
    CHECK(f.tracks.at(track).os_tid == os_tid);
    CHECK(f.track_end.count(track) == 1);
    CHECK(f.track_end.at(track) >= zs.back()->t1);
}

TEST_CASE("many short-lived threads (slot reuse, graveyard names)") {
    ensure_init();
    constexpr int kThreads = 200;  // > max_threads (64): slots are reused
    for (int batch = 0; batch < kThreads / 20; ++batch) {
        std::vector<std::thread> ts;
        for (int i = 0; i < 20; ++i) {
            int id = batch * 20 + i;
            ts.emplace_back([id] {
                char name[32];
                std::snprintf(name, sizeof name, "short-%d", id);
                svkt::set_thread_name(name);
                for (int k = 0; k < 10; ++k) {
                    SVKT_ZONE_NAMED(z, "short_zone");
                    z.arg("id", id);
                }
            });
        }
        for (auto& t : ts) t.join();
    }
    File f = save_and_load("short.svkt");
    check_clean(f);
    auto zs = zones_named(f, "short_zone");
    CHECK(zs.size() == static_cast<size_t>(kThreads * 10));
    std::map<int64_t, std::set<uint64_t>> tracks_per_id;
    for (auto* z : zs) tracks_per_id[static_cast<int64_t>(f.arg(z->args, "id")->u)].insert(z->track);
    CHECK(tracks_per_id.size() == static_cast<size_t>(kThreads));
    std::set<uint64_t> all_tracks;
    int named_ok = 0;
    for (auto& kv : tracks_per_id) {
        CHECK(kv.second.size() == 1);  // one track per thread
        all_tracks.insert(*kv.second.begin());
        if (f.track_name(*kv.second.begin()) == "short-" + std::to_string(kv.first)) ++named_ok;
    }
    CHECK(all_tracks.size() == static_cast<size_t>(kThreads));  // track ids never reused
    CHECK(named_ok == kThreads);                                // graveyard keeps names of reused slots
}

namespace {
constinit svkt::SourceLoc g_loc_cross{"cross_zone", "test", "test_api.cpp", 1, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_fiber_outer{"fiber_outer", "test", "test_api.cpp", 2, 0, svkt::Level::Normal};
}  // namespace

TEST_CASE("CROSS_CONTEXT: thread-context zone ending on another thread") {
    ensure_init();
    PlainZone* z = nullptr;
    uint64_t track_a = 0;
    std::thread a([&] {
        svkt::set_thread_name("cross-A");
        z = new PlainZone(g_loc_cross);
        track_a = svkt::detail::current_track();
    });
    a.join();
    std::thread b([&] {
        svkt::set_thread_name("cross-B");
        SVKT_ZONE("cross_b_zone");
        delete z;  // ends on B
    });
    b.join();
    {
        // main-thread depth is untouched by unrelated cross zones
        SVKT_ZONE("cross_main_after");
    }
    File f = save_and_load("cross.svkt");
    check_clean(f);
    auto cz = zones_named(f, "cross_zone");
    REQUIRE(cz.size() == 1);
    CHECK(cz[0]->track == track_a);
    CHECK((cz[0]->flags & proto::flags::CrossContext) != 0);
    auto bz = zones_named(f, "cross_b_zone");
    REQUIRE(bz.size() == 1);
    CHECK(bz[0]->track != track_a);
    CHECK(bz[0]->depth == 0);
    CHECK((bz[0]->flags & proto::flags::CrossContext) == 0);
}

namespace {
constinit svkt::SourceLoc g_loc_xtask{"xctx_task", "test", "test_api.cpp", 3, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_xnext{"xctx_next", "test", "test_api.cpp", 4, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_xflow{"xctx_flow", "test", "test_api.cpp", 5, 0, svkt::Level::Normal};

// Open zones currently reported for a context, restricted to one source location.
size_t open_count(const svkt::detail::Context* c, const svkt::SourceLoc& loc) {
    std::vector<svkt::detail::OpenZoneInfo> out;
    REQUIRE(svkt::detail::read_open_zones(c, out));
    return static_cast<size_t>(std::count_if(
        out.begin(), out.end(), [&](const svkt::detail::OpenZoneInfo& z) { return z.loc == loc.id.load(); }));
}
}  // namespace

TEST_CASE("CROSS_CONTEXT: a zone ended on another thread leaves no phantom open zone and no extra depth") {
    // w0 begins 'task', w1 ends it (CROSS_CONTEXT), w0 then begins and ends 'next' (with a flow);
    // twice. The origin's later zones and flows keep their depth, and the ended zone is no longer
    // reported as open (live OpenZone sets, saves).
    ensure_init();
    std::unique_ptr<PlainZone> task;
    svkt::detail::Context* w0_ctx = nullptr;
    uint64_t w0_track = 0;
    std::atomic<int> step{0};
    size_t open_after_end[2] = {9, 9};
    std::thread w0([&] {
        svkt::set_thread_name("xctx-w0");
        w0_ctx = &svkt::detail::current_slot()->ctx;
        w0_track = svkt::detail::current_track();
        for (int round = 0; round < 2; ++round) {
            task = std::make_unique<PlainZone>(g_loc_xtask);
            step.store(1 + 2 * round);
            while (step.load() != 2 + 2 * round) std::this_thread::yield();
            open_after_end[round] = open_count(w0_ctx, g_loc_xtask);
            PlainZone next(g_loc_xnext);
            svkt::detail::flow(g_loc_xflow, 1, svkt::new_flow_id());
        }
    });
    std::thread w1([&] {
        for (int round = 0; round < 2; ++round) {
            while (step.load() != 1 + 2 * round) std::this_thread::yield();
            task.reset();  // ends on w1
            step.store(2 + 2 * round);
        }
    });
    w1.join();
    w0.join();
    CHECK(open_after_end[0] == 0);
    CHECK(open_after_end[1] == 0);
    File f = save_and_load("xctx_depth.svkt");
    check_clean(f);
    auto nz = zones_named(f, "xctx_next");
    REQUIRE(nz.size() == 2);
    for (auto* z : nz) {
        CHECK(z->track == w0_track);
        CHECK(z->depth == 0);
        CHECK((z->flags & proto::flags::CrossContext) == 0);
    }
    auto tz = zones_named(f, "xctx_task");
    REQUIRE(tz.size() == 2);
    for (auto* z : tz) {
        CHECK(z->depth == 0);
        CHECK((z->flags & proto::flags::CrossContext) != 0);
    }
    int flows = 0;
    for (const auto& fl : f.flows) {
        if (fl.track != w0_track) continue;
        ++flows;
        CHECK(fl.depth == 0);  // bound to 'next' at depth 0, not to a phantom
    }
    CHECK(flows == 2);
    for (const auto& o : f.open_zones) CHECK(o.track != w0_track);
}

TEST_CASE("CROSS_CONTEXT: fiber slices and standalone flows after a zone ended elsewhere are not one level deeper") {
    // w0 begins 'task', w1 ends it (CROSS_CONTEXT). Before any further zone begin on w0, w0 records
    // a standalone flow (no open zone: innermost marker, not bound to the ended zone) and enters a
    // fiber (its slice at depth 0, not nested under the ended zone).
    ensure_init();
    std::unique_ptr<PlainZone> task;
    uint64_t w0_track = 0;
    svkt::Fiber fib("xctx-fiber");
    std::atomic<int> step{0};
    std::thread w0([&] {
        svkt::set_thread_name("xctx2-w0");
        (void)svkt::detail::current_slot();  // attach
        w0_track = svkt::detail::current_track();
        task = std::make_unique<PlainZone>(g_loc_xtask);
        step.store(1);
        while (step.load() != 2) std::this_thread::yield();
        svkt::detail::flow(g_loc_xflow, 1, svkt::new_flow_id());
        {
            svkt::FiberScope fs(fib);
            CHECK(fs.entered());
        }
        PlainZone next(g_loc_xnext);
    });
    std::thread w1([&] {
        while (step.load() != 1) std::this_thread::yield();
        task.reset();  // ends on w1
        step.store(2);
    });
    w1.join();
    w0.join();
    File f = save_and_load("xctx_depth2.svkt");
    check_clean(f);
    int flows = 0;
    for (const auto& fl : f.flows) {
        if (fl.track != w0_track) continue;
        ++flows;
        CHECK(fl.depth == proto::kFlowDepthInnermost);
    }
    CHECK(flows == 1);
    int slices = 0;
    for (const auto& s : f.slices) {
        if (s.track != w0_track) continue;
        ++slices;
        CHECK(s.fiber == fib.track_id());
        CHECK(s.depth == 0);
    }
    CHECK(slices == 1);
    int nexts = 0;
    for (auto* z : zones_named(f, "xctx_next")) {
        if (z->track != w0_track) continue;
        ++nexts;
        CHECK(z->depth == 0);
    }
    CHECK(nexts == 1);
}

TEST_CASE("open zones of a busy deep stack are always read (outer zones survive inner churn)") {
    // A thread keeps an outer zone open and runs short zones in a tight loop 40 levels deeper. A
    // zone open during the whole read must be reported by every read_open_zones() call.
    ensure_init();
    static constinit svkt::SourceLoc outer{"busy_outer", "f", "test_api.cpp", 6, 0, svkt::Level::Normal};
    static constinit svkt::SourceLoc mid{"busy_mid", "f", "test_api.cpp", 7, 0, svkt::Level::Detail};
    static constinit svkt::SourceLoc inner{"busy_inner", "f", "test_api.cpp", 8, 0, svkt::Level::Detail};
    std::atomic<bool> stop{false};
    std::atomic<svkt::detail::Context*> ctx{nullptr};
    std::thread hot([&] {
        PlainZone o(outer);
        std::vector<std::unique_ptr<PlainZone>> nest;
        for (int i = 0; i < 40; ++i) nest.push_back(std::make_unique<PlainZone>(mid));
        ctx = &svkt::detail::current_slot()->ctx;
        while (!stop.load(std::memory_order_relaxed)) {
            PlainZone z(inner);
        }
        while (!nest.empty()) nest.pop_back();
    });
    while (!ctx.load()) std::this_thread::yield();
    // the outer and the 40 middle zones were opened before the reads: always reported
    int reads = 0, failed = 0, missing_outer = 0, short_reads = 0;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < t_end || reads < 2000) {
        std::vector<svkt::detail::OpenZoneInfo> out;  // fresh (allocating) vector every time
        ++reads;
        if (!svkt::detail::read_open_zones(ctx.load(), out)) {
            ++failed;
            continue;
        }
        if (out.empty() || out[0].loc != outer.id.load() || out[0].depth != 0) ++missing_outer;
        if (out.size() < 41) ++short_reads;
        if (reads > 200000) break;
    }
    stop = true;
    hot.join();
    MESSAGE("reads " << reads << ", failed " << failed << ", outer missing " << missing_outer << ", short "
                     << short_reads);
    CHECK(failed == 0);
    CHECK(missing_outer == 0);
    CHECK(short_reads == 0);
}

TEST_CASE("concurrent fiber zones on one fiber from several threads never make its open zones unreadable") {
    // SVKT_FIBER_ZONE on one Fiber from two threads at once (e.g. an IO-completion thread and a
    // worker): depth is undefined then, but the open-stack seqlock must never stay odd, so the
    // fiber's (and a later fiber reusing the entry's) open zones stay readable.
    ensure_init();
    static constinit svkt::SourceLoc fz{"two_writer_zone", "f", "test_api.cpp", 9, 0, svkt::Level::Normal};
    static constinit svkt::SourceLoc after{"two_writer_after", "f", "test_api.cpp", 10, 0, svkt::Level::Normal};
    auto fiber = std::make_unique<svkt::Fiber>("two writers");
    svkt::detail::Context* c = fiber->context();
    REQUIRE(c != nullptr);
    REQUIRE(c->open_cap > 0);  // a table entry (not the fallback context)
    std::atomic<bool> stop{false};
    auto writer = [&] {
        while (!stop.load(std::memory_order_relaxed)) {
            svkt::detail::ZoneState z;
            svkt::detail::zone_begin_fiber(z, fz, *fiber);
            svkt::detail::zone_end(z);
        }
    };
    std::thread a(writer), b(writer);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop = true;
    a.join();
    b.join();
    CHECK((c->seq.load() & 1u) == 0);
    for (uint32_t i = 0; i < c->open_cap; ++i)
        CHECK(((c->open[i].loc_level.load() >> svkt::detail::kOpenVerShift) & 1u) == 0);
    // Correct use afterwards: one zone opened on the fiber is reported.
    c->depth.store(0);  // (depth itself is undefined after concurrent use)
    svkt::detail::ZoneState z;
    svkt::detail::zone_begin_fiber(z, after, *fiber);
    CHECK(open_count(c, after) == 1);
    svkt::detail::zone_end(z);
}

TEST_CASE("a thread that found the thread table full counts every lost event and attaches once a slot is free") {
    ensure_init();
    static constinit svkt::SourceLoc late_loc{"late_zone", "f", "test_api.cpp", 11, 0, svkt::Level::Normal};
    auto* Gp = svkt::detail::G();
    // Occupy every free slot with blocked threads.
    std::atomic<bool> release{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> blockers;
    for (uint32_t i = 0; i < Gp->max_threads; ++i) {
        blockers.emplace_back([&] {
            svkt::register_thread("blocker");
            ready.fetch_add(1);
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
    }
    while (ready.load() < static_cast<int>(Gp->max_threads)) std::this_thread::yield();
    std::atomic<int> phase{0};
    svkt::Stats s0{}, s1{}, s2{};
    std::thread late([&] {
        s0 = svkt::stats();
        for (int i = 0; i < 1000; ++i) {
            SVKT_ZONE("late_zone_full");
        }
        s1 = svkt::stats();
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        for (int i = 0; i < 1000; ++i) {
            PlainZone z(late_loc);
        }
        s2 = svkt::stats();
    });
    while (phase.load() != 1) std::this_thread::yield();
    release = true;
    for (auto& t : blockers) t.join();  // their slots are released at thread exit
    phase = 2;
    late.join();
    CHECK(s1.events_dropped_no_chunk - s0.events_dropped_no_chunk == 1000);
    CHECK(s1.events_written == s0.events_written);
    CHECK(s2.events_dropped_no_chunk == s1.events_dropped_no_chunk);
    CHECK(s2.events_written - s1.events_written == 1000);
    File f = save_and_load("late_attach.svkt");
    CHECK(zones_named(f, "late_zone").size() == 1000);
    CHECK(zones_named(f, "late_zone_full").empty());
}

TEST_CASE("fibers: zones across threads keep the fiber track and depth") {
    ensure_init();
    auto* fiber = new svkt::Fiber("conn 17");
    REQUIRE(fiber->track_id() != 0);
    const uint64_t main_track = svkt::detail::current_track();
    ArgZone* outer = nullptr;
    std::thread a([&] {
        outer = new ArgZone(g_loc_fiber_outer, fiber);
        outer->arg("started_on", "A");
        SVKT_FIBER_ZONE(*fiber, "fiber_step_a");
    });
    a.join();
    std::thread b([&] {
        {
            SVKT_FIBER_ZONE_NAMED(inner, *fiber, "fiber_step_b");
            inner.arg("x", 1);
        }
        delete outer;  // ends on B
    });
    b.join();
    const uint64_t ftrack = fiber->track_id();
    File f = save_and_load("fibers.svkt");
    check_clean(f);
    REQUIRE(f.tracks.count(ftrack));
    CHECK(f.tracks.at(ftrack).kind == 1);
    CHECK(f.tracks.at(ftrack).name == "conn 17");
    CHECK(f.tracks.at(ftrack).parent == main_track);
    auto o = zones_named(f, "fiber_outer");
    auto sa = zones_named(f, "fiber_step_a");
    auto sb = zones_named(f, "fiber_step_b");
    REQUIRE(o.size() == 1);
    REQUIRE(sa.size() == 1);
    REQUIRE(sb.size() == 1);
    CHECK(o[0]->track == ftrack);
    CHECK(sa[0]->track == ftrack);
    CHECK(sb[0]->track == ftrack);
    CHECK(o[0]->depth == 0);
    CHECK(sa[0]->depth == 1);
    CHECK(sb[0]->depth == 1);
    CHECK((o[0]->flags & proto::flags::CrossContext) == 0);
    CHECK(f.arg(o[0]->args, "started_on")->s == "A");
    delete fiber;
    File f2 = save_and_load("fibers2.svkt");
    check_clean(f2);
    CHECK(f2.track_end.count(ftrack) == 1);
}

TEST_CASE("AsyncZone: overlapping zones of one group, each on its own fiber, ended on any thread") {
    ensure_init();
    svkt::AsyncZone a, b, filtered;
    SVKT_ASYNC_BEGIN(a, "Commands").name(std::string("LoadRecipe")).arg("id", 7);
    int b_name_calls = 0;
    SVKT_ASYNC_BEGIN(b, "Commands").name([&] {  // an invocable name: called once, the zone is active
        ++b_name_calls;
        return "Commands reset";
    });
    CHECK(b_name_calls == 1);
    const uint64_t main_track = svkt::detail::current_track();  // (attached by the begins at the latest)
    REQUIRE(main_track != 0);
    REQUIRE(a.active());
    REQUIRE(b.active());
    const uint64_t ta = a.fiber()->track_id(), tb = b.fiber()->track_id();
    CHECK(ta != tb);
    {
        // Work on b's fiber from a thread: its zones land on b's track, one level down.
        std::thread w([&] {
            svkt::FiberScope s(*b.fiber());
            CHECK(s.entered());
            SVKT_ZONE("async_handler");
        });
        w.join();
    }
    // While open, a snapshot reports both as open zones named after the group.
    File open = save_and_load("async_open.svkt");
    check_clean(open);
    int open_seen = 0;
    for (const auto& o : open.open_zones)
        if (o.track == ta || o.track == tb) {
            CHECK(o.depth == 0);
            CHECK(open.loc_name(o.loc) == "Commands");
            ++open_seen;
        }
    CHECK(open_seen == 2);
    std::thread([&] { a.end(); }).join();  // a ends on another thread, after b began: they overlap
    CHECK_FALSE(a.active());
    CHECK(a.fiber() == nullptr);
    a.end();  // a second end does nothing
    b.end();
    // Filtered by the runtime level: not active, no fiber. A chained argument is evaluated (the macro is
    // compiled in) but ignored; an invocable name is not called.
    const svkt::Level prev = svkt::min_level();
    svkt::set_min_level(svkt::Level::Important);
    bool named = false;
    int filtered_name_calls = 0;
    SVKT_ASYNC_BEGIN(filtered, "Commands").name((named = true, "x")).arg("k", 1);
    CHECK_FALSE(filtered.active());
    SVKT_ASYNC_BEGIN(filtered, "Commands").name([&] {
        ++filtered_name_calls;
        return std::string("x");
    });
    svkt::set_min_level(prev);
    CHECK_FALSE(filtered.active());
    CHECK(filtered.fiber() == nullptr);
    CHECK(named);
    CHECK(filtered_name_calls == 0);
    // Begun again after it ended: a new fiber; an empty runtime name keeps the group's.
    SVKT_ASYNC_BEGIN(a, "Commands").name("");
    REQUIRE(a.active());
    const uint64_t ta2 = a.fiber()->track_id();
    CHECK(ta2 != ta);
    a.end();

    File f = save_and_load("async.svkt");
    check_clean(f);
    for (uint64_t t : {ta, tb, ta2}) {
        REQUIRE(f.tracks.count(t));
        CHECK(f.tracks.at(t).kind == static_cast<uint8_t>(proto::TrackKind::Async));
        CHECK(f.tracks.at(t).name == "Commands");
        CHECK(f.tracks.at(t).parent == main_track);
        CHECK(f.track_end.count(t) == 1);
    }
    auto za = zones_named(f, "LoadRecipe");
    auto zb = zones_named(f, "Commands reset");
    auto zh = zones_named(f, "async_handler");
    REQUIRE(za.size() == 1);
    REQUIRE(zb.size() == 1);
    REQUIRE(zh.size() == 1);
    CHECK(za[0]->track == ta);
    CHECK(zb[0]->track == tb);
    CHECK(zh[0]->track == tb);
    CHECK(za[0]->depth == 0);
    CHECK(zb[0]->depth == 0);
    CHECK(zh[0]->depth == 1);
    CHECK((za[0]->flags & proto::flags::CrossContext) == 0);
    CHECK(f.arg(za[0]->args, "id")->u == 7);
    CHECK(za[0]->t0 < zb[0]->t0);  // overlapping: b began before a ended
    CHECK(zb[0]->t0 < za[0]->t1);
    CHECK(f.loc_name(za[0]->loc) == "Commands");
    int unnamed = 0;  // the third one had an empty name: it keeps the group's
    for (const auto& z : f.zones)
        if (z.track == ta2 && f.name_of(z) == "Commands") ++unnamed;
    CHECK(unnamed == 1);
    // Chrome JSON (PROTOCOL 9): an async track is a tid "async: <name>" with track_kind "async".
    const std::string json_path = temp_path("async.json");
    REQUIRE(svkt::export_chrome_json(json_path.c_str()));
    std::ifstream in(json_path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    CHECK(ss.str().find("\"async: Commands\"") != std::string::npos);
    CHECK(ss.str().find("\"track_kind\":\"async\"") != std::string::npos);
}

TEST_CASE("fiber_enter/leave: ordinary zones record on the fiber, slices on the thread") {
    ensure_init();
    svkt::Fiber fiber("entered fiber");
    {
        SVKT_ZONE("enter_thread_outer");
        REQUIRE(svkt::detail::fiber_enter(fiber));
        CHECK(svkt::detail::current_track() == fiber.track_id());
        // a second thread cannot enter it concurrently
        bool other = true;
        std::thread t([&] { other = svkt::detail::fiber_enter(fiber); });
        t.join();
        CHECK_FALSE(other);
        {
            SVKT_ZONE("enter_in_fiber");
            SVKT_INSTANT("enter_instant_in_fiber");
        }
        svkt::detail::fiber_leave();
        // re-enter from another thread after leaving: the zone continues there
        bool entered2 = false;
        std::thread t2([&] {
            entered2 = svkt::detail::fiber_enter(fiber);
            if (!entered2) return;
            {
                SVKT_ZONE("enter_in_fiber_t2");
            }
            svkt::detail::fiber_leave();
        });
        t2.join();
        CHECK(entered2);
        SVKT_ZONE("enter_thread_after");
    }
    File f = save_and_load("enter.svkt");
    check_clean(f);
    auto in = zones_named(f, "enter_in_fiber");
    auto in2 = zones_named(f, "enter_in_fiber_t2");
    auto outer = zones_named(f, "enter_thread_outer");
    auto after = zones_named(f, "enter_thread_after");
    REQUIRE(in.size() == 1);
    REQUIRE(in2.size() == 1);
    REQUIRE(outer.size() == 1);
    REQUIRE(after.size() == 1);
    CHECK(in[0]->track == fiber.track_id());
    CHECK(in[0]->depth == 0);
    CHECK(in2[0]->track == fiber.track_id());
    CHECK(in2[0]->depth == 0);
    CHECK(after[0]->depth == 1);  // thread depth restored after leave
    std::vector<const Slice*> slices;
    for (const auto& s : f.slices)
        if (s.fiber == fiber.track_id()) slices.push_back(&s);
    REQUIRE(slices.size() == 2);
    if (slices[0]->track != outer[0]->track) std::swap(slices[0], slices[1]);
    CHECK(slices[0]->track == outer[0]->track);
    CHECK(slices[0]->depth == 1);
    CHECK(slices[0]->t0 <= in[0]->t0);
    CHECK(slices[0]->t1 >= in[0]->t1);
    CHECK(slices[1]->track != outer[0]->track);
    bool inst = false;
    for (const auto& i : f.instants)
        if (f.name_of(i) == "enter_instant_in_fiber") inst = i.track == fiber.track_id();
    CHECK(inst);
}

TEST_CASE("a fiber destroyed while entered on this thread is left (innermost, below others, fallback)") {
    ensure_init();
    svkt::register_thread("dead-fiber-main");
    const uint64_t main_track = svkt::detail::current_track();
    REQUIRE(main_track != 0);
    REQUIRE_FALSE(svkt::detail::is_fiber_track(main_track));
    uint64_t dead_inner = 0, dead_below = 0, live_track = 0;
    {
        SVKT_ZONE("dead_fiber_outer");
        // innermost: an ordinary leave happens in ~Fiber
        auto* f1 = new svkt::Fiber("dead innermost");
        dead_inner = f1->track_id();
        REQUIRE(svkt::detail::fiber_enter(*f1));
        {
            SVKT_ZONE("in_dead_inner");
        }
        delete f1;
        CHECK(svkt::detail::current_track() == main_track);

        // below another entered fiber: the frame above returns to the thread, not to the dead one
        auto* dead = new svkt::Fiber("dead below");
        dead_below = dead->track_id();
        svkt::Fiber live("live above");
        live_track = live.track_id();
        REQUIRE(svkt::detail::fiber_enter(*dead));
        REQUIRE(svkt::detail::fiber_enter(live));
        delete dead;
        CHECK(svkt::detail::current_track() == live_track);
        {
            SVKT_ZONE("in_live_above");
        }
        svkt::detail::fiber_leave();
        CHECK(svkt::detail::current_track() == main_track);
        svkt::Fiber reuse("reuses the table entries");
        CHECK(svkt::detail::current_track() == main_track);
    }
    {
        // Fiber table full: an untracked fiber, its context from the side pool (never freed).
        svkt::detail::Global& g = *svkt::detail::G();
        auto in_table = [&](const svkt::Fiber& f) {
            const auto* c = reinterpret_cast<const unsigned char*>(f.context());
            const auto* lo = reinterpret_cast<const unsigned char*>(g.fibers);
            return c >= lo && c < reinterpret_cast<const unsigned char*>(g.fibers + g.max_fibers);
        };
        std::vector<std::unique_ptr<svkt::Fiber>> fill;
        std::unique_ptr<svkt::Fiber> fb;
        for (int i = 0; i < 4 * static_cast<int>(g.max_fibers) && !fb; ++i) {
            auto f = std::make_unique<svkt::Fiber>("filler");
            if (in_table(*f)) fill.push_back(std::move(f));
            else fb = std::move(f);
        }
        REQUIRE(fb);
        REQUIRE(svkt::detail::fiber_enter(*fb));
        fb.reset();  // its memory is gone (the context it used is free for reuse)
        CHECK(svkt::detail::current_track() == main_track);
    }
    {
        SVKT_ZONE("after_dead_fibers");
    }
    File f = save_and_load("dead_fibers.svkt");
    check_clean(f);
    auto outer = zones_named(f, "dead_fiber_outer");
    auto after = zones_named(f, "after_dead_fibers");
    REQUIRE(outer.size() == 1);
    REQUIRE(after.size() == 1);
    CHECK(after[0]->depth == outer[0]->depth);  // thread depth restored
    auto in1 = zones_named(f, "in_dead_inner");
    auto in2 = zones_named(f, "in_live_above");
    REQUIRE(in1.size() == 1);
    REQUIRE(in2.size() == 1);
    CHECK(in1[0]->track == dead_inner);
    CHECK(in2[0]->track == live_track);
    const Slice* s_below = nullptr;
    const Slice* s_live = nullptr;
    for (const auto& sl : f.slices) {
        if (sl.fiber == dead_below) s_below = &sl;
        if (sl.fiber == live_track) s_live = &sl;
    }
    REQUIRE(s_below);
    REQUIRE(s_live);
    // the dead fiber's slice still encloses the slice entered above it
    CHECK(s_below->track == main_track);
    CHECK(s_live->track == main_track);
    CHECK(s_live->depth == s_below->depth + 1);
    CHECK(s_below->t0 <= s_live->t0);
    CHECK(s_below->t1 >= s_live->t1);
}

TEST_CASE("a FiberScope whose Fiber is destroyed inside it leaves the enclosing fiber entered") {
    // ~Fiber leaves a fiber entered on this thread; the scope's own leave must then not pop the
    // enclosing fiber's frame (its zones would land on the thread track and its ownership be released
    // while its scope still believes it is entered).
    ensure_init();
    svkt::register_thread("scope-dead-fiber-main");
    const uint64_t main_track = svkt::detail::current_track();
    REQUIRE(main_track != 0);
    svkt::Fiber outer("scope outer");
    const uint64_t outer_track = outer.track_id();
    uint64_t inner_track = 0;
    {
        svkt::FiberScope so(outer);
        REQUIRE(so.entered());
        {
            // innermost: ~Fiber does an ordinary leave
            auto inner = std::make_unique<svkt::Fiber>("scope inner, destroyed inside");
            inner_track = inner->track_id();
            svkt::FiberScope s(*inner);
            REQUIRE(s.entered());
            CHECK(svkt::detail::current_track() == inner_track);
            {
                SVKT_ZONE("in_scope_inner");
            }
            inner.reset();
            CHECK(svkt::detail::current_track() == outer_track);
        }
        CHECK(svkt::detail::current_track() == outer_track);
        {
            SVKT_ZONE("after_scope_inner");
        }
        bool other = true;  // still owned by this thread
        std::thread([&] {
            other = svkt::detail::fiber_enter(outer);
            if (other) svkt::detail::fiber_leave();
        }).join();
        CHECK_FALSE(other);
        {
            // below another entered fiber: a zombie frame, popped with the frame above it
            auto below = std::make_unique<svkt::Fiber>("scope below, destroyed inside");
            svkt::FiberScope sb(*below);
            REQUIRE(sb.entered());
            {
                svkt::Fiber above("scope above");
                svkt::FiberScope sa(above);
                REQUIRE(sa.entered());
                below.reset();
                CHECK(svkt::detail::current_track() == above.track_id());
            }
            CHECK(svkt::detail::current_track() == outer_track);
        }
        CHECK(svkt::detail::current_track() == outer_track);
        {
            SVKT_ZONE("after_scope_below");
        }
    }
    CHECK(svkt::detail::current_track() == main_track);
    {
        SVKT_ZONE("after_scope_outer");
    }
    File f = save_and_load("scope_dead_fiber.svkt");
    check_clean(f);
    auto in = zones_named(f, "in_scope_inner");
    auto a1 = zones_named(f, "after_scope_inner");
    auto a2 = zones_named(f, "after_scope_below");
    auto a3 = zones_named(f, "after_scope_outer");
    REQUIRE(in.size() == 1);
    REQUIRE(a1.size() == 1);
    REQUIRE(a2.size() == 1);
    REQUIRE(a3.size() == 1);
    CHECK(in[0]->track == inner_track);
    CHECK(a1[0]->track == outer_track);
    CHECK(a2[0]->track == outer_track);
    CHECK(a3[0]->track == main_track);
    // one slice of the outer fiber, spanning both inner scopes
    std::vector<const Slice*> slices;
    for (const auto& s : f.slices)
        if (s.fiber == outer_track) slices.push_back(&s);
    REQUIRE(slices.size() == 1);
    CHECK(slices[0]->t0 <= a1[0]->t0);
    CHECK(slices[0]->t1 >= a2[0]->t1);
}

#if defined(_WIN32)
namespace {
LPVOID g_wf_primary = nullptr;
LPVOID g_wf_x = nullptr;
LPVOID g_wf_y = nullptr;
VOID CALLBACK wf_attach_in_x(LPVOID) {
    {
        SVKT_ZONE("attached inside fiber X");  // first event: the exit hook is armed on fiber X
    }
    SwitchToFiber(g_wf_primary);
}
VOID CALLBACK wf_delete_x_from_y(LPVOID) {
    DeleteFiber(g_wf_x);  // the owner deletes the fiber holding its own exit hook
    SwitchToFiber(g_wf_primary);
}
svkt::detail::SlotState slot_state(uint64_t track) {
    svkt::detail::Global& g = *svkt::detail::G();
    std::lock_guard<svkt::detail::PoolMutex> lk(g.mu);
    const svkt::detail::ThreadSlot& s = g.slots[track & (svkt::detail::kMaxThreadsLimit - 1)];
    if (s.ctx.track.load() != track) return svkt::detail::SlotState::Unused;  // reused meanwhile
    return s.state.load();
}
}  // namespace

TEST_CASE("Win32 fibers: deleting the fiber that holds a thread's exit hook does not retire the thread") {
    ensure_init();
    svkt::register_thread("winfiber-main");
    for (int same_thread = 0; same_thread < 2; ++same_thread) {
        CAPTURE(same_thread);
        std::atomic<int> phase{0};
        std::atomic<bool> go_on{false};
        std::atomic<uint64_t> a_track{0};
        std::atomic<bool> a_alive_after{false};
        std::thread A([&] {
            g_wf_primary = ConvertThreadToFiber(nullptr);
            g_wf_x = CreateFiber(0, &wf_attach_in_x, nullptr);
            SwitchToFiber(g_wf_x);  // attaches this thread while fiber X runs
            a_track = svkt::detail::current_track();
            if (same_thread) {
                g_wf_y = CreateFiber(0, &wf_delete_x_from_y, nullptr);
                SwitchToFiber(g_wf_y);
                DeleteFiber(g_wf_y);
            } else {
                phase = 1;
                while (!go_on.load()) std::this_thread::yield();
            }
            a_alive_after = svkt::detail::current_track() == a_track.load();
            // enough events for several chunk switches (re-arms the exit hook)
            for (int i = 0; i < 20000; ++i) {
                SVKT_ZONE_NAMED(z, "A after delete");
                z.arg("i", i);
            }
        });
        if (!same_thread) {
            while (phase.load() != 1) std::this_thread::yield();
            DeleteFiber(g_wf_x);  // the FLS callback runs here, on this thread, with A's slot
            CHECK(svkt::detail::current_slot() != nullptr);  // this thread is not marked dead
            CHECK(svkt::detail::current_track() != a_track.load());
            CHECK(slot_state(a_track.load()) == svkt::detail::SlotState::Active);
            go_on = true;
        }
        A.join();
        CHECK(a_alive_after.load());
        // A exited after re-arming its exit hook: its slot was retired normally (or reused since)
        CHECK(slot_state(a_track.load()) != svkt::detail::SlotState::Active);
    }
    {
        SVKT_ZONE("main still records");
    }
    File f = save_and_load("winfiber.svkt");
    check_clean(f);
    CHECK(zones_named(f, "main still records").size() == 1);
    CHECK(zones_named(f, "A after delete").size() == 40000);
}

namespace {
LPVOID g_jf_sched = nullptr;
VOID CALLBACK jf_job(LPVOID) {
    {
        SVKT_ZONE("job fiber first event");  // first event of the thread: exit hook armed on this fiber
    }
    SwitchToFiber(g_jf_sched);
}
}  // namespace

TEST_CASE("Win32 fibers: a thread first traced in a job fiber is retired when it exits on another fiber") {
    ensure_init();
    for (int convert_back = 0; convert_back < 2; ++convert_back) {
        CAPTURE(convert_back);
        std::atomic<uint64_t> track{0};
        std::thread A([&] {
            g_jf_sched = ConvertThreadToFiber(nullptr);
            LPVOID job = CreateFiber(0, &jf_job, nullptr);
            SwitchToFiber(job);  // attaches while the job fiber runs
            track = svkt::detail::current_track();
            if (convert_back) ConvertFiberToThread();
            // exits on the scheduler fiber (or as a plain thread): FLS never fires for the job fiber
            // here, and the job fiber is never deleted
        });
        A.join();
        REQUIRE(track.load() != 0);
        CHECK(slot_state(track.load()) != svkt::detail::SlotState::Active);
    }
}
#endif

#if !defined(_WIN32)
TEST_CASE("fork() while other threads hold library locks: the child never hangs, tracing is off in it") {
    ensure_init();
    std::atomic<bool> stop{false};
    std::vector<std::thread> writers;
    for (int w = 0; w < 4; ++w)
        writers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                for (int i = 0; i < 50; ++i) {
                    SVKT_ZONE("fork writer");
                }
                svkt::detail::flush_current_thread();  // pool lock churn
                svkt::set_thread_name("fork writer");
            }
        });
    int hung = 0, bad = 0;
    for (int k = 0; k < 40 && hung == 0; ++k) {
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        const pid_t pid = fork();
        if (pid == 0) {
            signal(SIGALRM, SIG_DFL);
            alarm(5);  // a hang shows up as SIGALRM
            {
                SVKT_ZONE("in child");
            }
            svkt::set_thread_name("child");
            svkt::detail::flush_current_thread();
            const bool off = !svkt::is_active() && !svkt::init(test_config());
            svkt::shutdown();
            _exit(off ? 0 : 3);
        }
        REQUIRE(pid > 0);
        int status = 0;
        const pid_t r = waitpid(pid, &status, 0);
        REQUIRE(r == pid);
        if (WIFSIGNALED(status)) ++hung;
        else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++bad;
    }
    stop = true;
    for (auto& t : writers) t.join();
    CHECK(hung == 0);
    CHECK(bad == 0);
    CHECK(svkt::is_active());
    {
        SVKT_ZONE("parent after forks");
    }
    File f = save_and_load("fork.svkt");
    check_clean(f);
    CHECK(zones_named(f, "parent after forks").size() == 1);
    CHECK(zones_named(f, "in child").empty());
}

TEST_CASE("fork() while another thread holds the system-info lock: the child's set_system_info never hangs") {
    ensure_init();
    std::atomic<bool> stop{false};
    // Long values: every change allocates under the lock and keeps it a while.
    const std::string a(4096, 'a'), b(4096, 'b');
    REQUIRE(svkt::set_system_info("fork_key", a));
    std::thread setter([&] {
        for (uint64_t i = 0; !stop.load(std::memory_order_relaxed); ++i)
            svkt::set_system_info("fork_key", i & 1 ? a : b);
    });
    std::thread reader([&] {  // what the server thread and saves do: copy the entries under the lock
        while (!stop.load(std::memory_order_relaxed)) (void)svkt::detail::system_info_entries(*svkt::detail::G());
    });
    int hung = 0, bad = 0;
    for (int k = 0; k < 40 && hung == 0; ++k) {
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        const pid_t pid = fork();
        if (pid == 0) {
            signal(SIGALRM, SIG_DFL);
            alarm(5);  // a hang shows up as SIGALRM
            // the two paths that take the lock: an application call, and the copy a save or a
            // consumer's SystemInfo message makes (system_info_entries)
            const bool set = svkt::set_system_info("child_role", "worker");
            bool has_key = false, has_role = false;
            for (const auto& e : svkt::detail::system_info_entries(*svkt::detail::G())) {
                has_key = has_key || e.first == "fork_key";
                has_role = has_role || e.first == "child_role";
            }
            _exit(set && has_key && has_role ? 0 : 3);
        }
        REQUIRE(pid > 0);
        int status = 0;
        const pid_t r = waitpid(pid, &status, 0);
        REQUIRE(r == pid);
        if (WIFSIGNALED(status)) ++hung;
        else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++bad;
    }
    stop = true;
    setter.join();
    reader.join();
    CHECK(hung == 0);
    CHECK(bad == 0);
    svkt::set_system_info("fork_key", "");
}
#endif

TEST_CASE("open zones are visible in snapshots") {
    ensure_init();
    Latch entered, release;
    uint64_t track = 0;
    std::thread t([&] {
        svkt::set_thread_name("open-zone-thread");
        SVKT_ZONE("open_l0");
        SVKT_ZONE("open_l1");
        SVKT_ZONE_NAMED(z, "open_l2");
        z.arg("x", 1);
        track = svkt::detail::current_track();
        entered.open();
        release.wait();
    });
    entered.wait();
    File f = save_and_load("open.svkt");
    std::string json_path = temp_path("open.json");
    REQUIRE(svkt::export_chrome_json(json_path.c_str()));
    release.open();
    t.join();
    check_clean(f);
    std::vector<const OpenZone*> oz;
    for (const auto& o : f.open_zones)
        if (o.track == track) oz.push_back(&o);
    REQUIRE(oz.size() == 3);
    CHECK(f.loc_name(oz[0]->loc) == "open_l0");
    CHECK(f.loc_name(oz[1]->loc) == "open_l1");
    CHECK(f.loc_name(oz[2]->loc) == "open_l2");
    for (int i = 0; i < 3; ++i) CHECK(oz[static_cast<size_t>(i)]->depth == i);
    CHECK(zones_named(f, "open_l0").empty());
    std::ifstream in(json_path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value v;
    std::string err;
    REQUIRE_MESSAGE(json::parse(ss.str(), v, err), err);
    int b_events = 0;
    for (const auto& e : v.get("traceEvents")->arr)
        if (e.s("ph") == "B" && e.s("name").rfind("open_l", 0) == 0) ++b_events;
    CHECK(b_events == 3);
}

TEST_CASE("Chrome JSON export is valid and contains the expected events") {
    ensure_init();
    const uint64_t fid = svkt::new_flow_id();
    std::thread t([&] {
        svkt::set_thread_name("json \"worker\"\n");
        SVKT_ZONE_NAMED(z, "json_consumer");
        z.flow_end(fid).arg("quote", "a\"b\\c\x01").arg("big", uint64_t{1} << 60).arg("neg", -(int64_t{1} << 55));
    });
    {
        SVKT_ZONE_NAMED(z, "json_producer");
        z.flow_begin(fid).arg("pi", 3.14159);
        SVKT_PLOT("json_counter", 7);
        SVKT_MESSAGE(svkt::Level::Normal, "json message \xE2\x82\xAC");
        SVKT_FRAME("json_frame");
    }
    t.join();
    std::string p = temp_path("export.json");
    REQUIRE(svkt::export_chrome_json(p.c_str()));
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    json::Value v;
    std::string err;
    REQUIRE_MESSAGE(json::parse(text, v, err), err);
    REQUIRE(v.type == json::Value::Object);
    const json::Value* evs = v.get("traceEvents");
    REQUIRE(evs);
    REQUIRE(evs->type == json::Value::Array);
    std::map<std::string, int> count;
    std::string flow_s_id, flow_f_id;
    char hexid[32];
    std::snprintf(hexid, sizeof hexid, "0x%016llx", static_cast<unsigned long long>(fid));
    bool producer_args = false, consumer_args = false, worker_named = false, origin = false;
    for (const auto& e : evs->arr) {
        const std::string ph = e.s("ph");
        const std::string name = e.s("name");
        REQUIRE(e.get("pid"));
        if (ph != "M") {
            const json::Value* ts = e.get("ts");
            REQUIRE(ts);
            CHECK(ts->num >= 0);
            auto dot = ts->str.find('.');
            REQUIRE(dot != std::string::npos);
            CHECK(ts->str.size() - dot - 1 == 3);
        }
        count[ph + ":" + name]++;
        if (ph == "X" && name == "json_producer") {
            producer_args = e.get("args")->get("pi")->num == 3.14159;
            CHECK(e.get("dur"));
        }
        if (ph == "X" && name == "json_consumer") {
            const json::Value* a = e.get("args");
            consumer_args = a->s("quote") == "a\"b\\c\x01" && a->s("big") == "1152921504606846976" &&
                            a->s("neg") == "-36028797018963968";
        }
        if (ph == "s" && e.s("cat") == "svkt.flow" && e.s("id") == hexid) flow_s_id = e.s("id");
        if (ph == "f" && e.s("cat") == "svkt.flow" && e.s("id") == hexid) {
            flow_f_id = e.s("id");
            CHECK(e.s("bp") == "e");
        }
        if (ph == "M" && name == "thread_name" && e.get("args")->s("name") == "json \"worker\"\n") worker_named = true;
        if (ph == "M" && name == "process_labels" && e.get("args")->get("svkt_origin_realtime_ns")) {
            origin = true;
            // PROTOCOL 9: the SystemInfo entries as an object of strings
            const json::Value* sys = e.get("args")->get("system");
            REQUIRE(sys);
            CHECK(!sys->s("os").empty());
            CHECK(!sys->s("arch").empty());
            CHECK(!sys->s("ram_bytes").empty());
        }
    }
    CHECK(producer_args);
    CHECK(consumer_args);
    CHECK(worker_named);
    CHECK(origin);
    CHECK(flow_s_id == hexid);
    CHECK(flow_f_id == hexid);
    CHECK(count["C:json_counter"] == 1);
    CHECK(count["i:json_frame"] == 1);
    CHECK(count["M:process_name"] == 1);
}

TEST_CASE("set_system_info: refused keys, limit, order; saves and Chrome JSON carry the entries") {
    ensure_init();
    // Refused: empty key, the machine's keys (PROTOCOL 4).
    CHECK(!svkt::set_system_info("", "x"));
    for (const char* k : {"os", "arch", "cpu", "logical_cpus", "ram_bytes", "page_size"})
        CHECK(!svkt::set_system_info(k, "x"));
    CHECK(svkt::set_system_info("never_set", ""));  // removing an absent key is fine
    // 128 application keys at most; replacing one of them still works at the limit.
    for (int i = 0; i < 128; ++i) REQUIRE(svkt::set_system_info("k" + std::to_string(i), "v"));
    CHECK(!svkt::set_system_info("k128", "v"));
    CHECK(svkt::set_system_info("k5", "changed"));
    for (int i = 0; i < 128; ++i) REQUIRE(svkt::set_system_info("k" + std::to_string(i), ""));
    // The C API: NULL value removes, NULL key is refused.
    CHECK(svkt_set_system_info("config", "fast\nmode=2") == 1);
    CHECK(svkt_set_system_info(nullptr, "x") == 0);
    CHECK(svkt_set_system_info("c_removed", "1") == 1);
    CHECK(svkt_set_system_info("c_removed", nullptr) == 1);
    CHECK(svkt::set_system_info("version", "2.3.1"));

    const std::string native = temp_path("sysinfo.svkt");
    REQUIRE(svkt::save(native.c_str()));
    const File f = load(native);
    check_clean(f);
    REQUIRE(f.system_info.size() >= 3);
    CHECK(f.system_info.front().first == "os");
    CHECK(f.system_info[f.system_info.size() - 2] == std::pair<std::string, std::string>("config", "fast\nmode=2"));
    CHECK(f.system_info.back() == std::pair<std::string, std::string>("version", "2.3.1"));
    for (const auto& e : f.system_info) CHECK(e.first != "c_removed");

    const std::string chrome = temp_path("sysinfo.json");
    REQUIRE(svkt::export_chrome_json(chrome.c_str()));
    std::ifstream in(chrome, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value v;
    std::string err;
    REQUIRE_MESSAGE(json::parse(ss.str(), v, err), err);
    bool found = false;
    for (const auto& e : v.get("traceEvents")->arr) {
        if (e.s("name") != "process_labels") continue;
        const json::Value* sys = e.get("args")->get("system");
        REQUIRE(sys);
        CHECK(sys->s("config") == "fast\nmode=2");
        CHECK(sys->s("version") == "2.3.1");
        CHECK(sys->keys.back() == "version");
        found = true;
    }
    CHECK(found);
    CHECK(svkt::set_system_info("config", ""));
    CHECK(svkt::set_system_info("version", ""));
    std::remove(native.c_str());
    std::remove(chrome.c_str());
}

TEST_CASE("multi-threaded stress with concurrent snapshots and saves") {
    ensure_init();
    constexpr int kThreads = 6;
    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};
    std::vector<uint64_t> tracks(kThreads, 0);
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            char name[32];
            std::snprintf(name, sizeof name, "stress-%d", t);
            svkt::set_thread_name(name);
            tracks[static_cast<size_t>(t)] = svkt::detail::current_slot()->ctx.track.load();
            ready.fetch_add(1);
            int64_t i = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                SVKT_ZONE("stress_outer");
                for (int k = 0; k < 4; ++k) {
                    SVKT_ZONE_NAMED(z, "stress_inner");
                    z.arg("a", i).arg("b", i * 7 + 3);
                    ++i;
                    if ((i & 1023) == 0) {
                        SVKT_ZONE("stress_detail", svkt::Level::Detail);
                    }
                }
                SVKT_PLOT("stress_plot", static_cast<double>(i));
            }
        });
    }
    while (ready.load() < kThreads) std::this_thread::yield();

    int snapshots = 0, saves = 0;
    uint64_t total_records = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < deadline) {
        svkt::detail::Snapshot s;
        REQUIRE(svkt::detail::take_snapshot(s));
        ++snapshots;
        total_records += s.records;
        // per source thread: no duplicate seqs; args never torn; per-chunk seq increasing
        std::map<uint64_t, std::set<uint64_t>> seqs;
        bool torn = false, dup = false, order = false;
        for (const auto& c : s.chunks) {
            std::map<uint64_t, uint64_t> last;
            const uint8_t* p = c.bytes.data();
            svkt::detail::rec::View v;
            for (size_t off = 0; off < c.bytes.size();) {
                REQUIRE(svkt::detail::rec::decode(p + off, c.bytes.size() - off, c.owner_track, v));
                off += v.size;
                if (std::find(tracks.begin(), tracks.end(), v.src) == tracks.end()) continue;
                if (!seqs[v.src].insert(v.seq).second) dup = true;
                // tier-0 chunks hold one thread's records in seq order (demotion chunks may
                // interleave out of order when recyclers race or skip pinned chunks)
                if (c.tier == 0) {
                    auto it = last.find(v.src);
                    if (it != last.end() && v.seq <= it->second) order = true;
                    last[v.src] = v.seq;
                }
                if (v.kind == static_cast<uint8_t>(proto::Rec::Zone) && v.payload_len) {
                    svkt::detail::rec::PayloadReader pr(v.payload, v.payload_len);
                    svkt::detail::rec::Item it2;
                    int64_t a = -1, b = -1;
                    while (pr.next(it2)) {
                        if (it2.str == "a") a = static_cast<int64_t>(it2.u);
                        if (it2.str == "b") b = static_cast<int64_t>(it2.u);
                    }
                    if (pr.malformed() || b != a * 7 + 3) torn = true;
                }
            }
        }
        CHECK_FALSE(dup);
        CHECK_FALSE(torn);
        CHECK_FALSE(order);
        if (snapshots % 3 == 0) {
            File f = save_and_load("stress.svkt");
            ++saves;
            CHECK(f.errors.empty());
            CHECK(f.undefined_refs == 0);
            CHECK(f.max_events_message <= proto::kEventsSplitSize + 65536 + 16);
            // zone nesting: no overlaps at the same depth on a track (CROSS-free workload)
            std::map<std::pair<uint64_t, uint16_t>, std::vector<std::pair<uint64_t, uint64_t>>> lanes;
            for (const auto& z : f.zones)
                if (std::find(tracks.begin(), tracks.end(), z.track) != tracks.end())
                    lanes[{z.track, z.depth}].push_back({z.t0, z.t1});
            bool overlap = false;
            for (auto& kv : lanes) {
                auto& v = kv.second;
                std::sort(v.begin(), v.end());
                for (size_t i = 1; i < v.size(); ++i)
                    if (v[i].first < v[i - 1].second) overlap = true;
            }
            CHECK_FALSE(overlap);
            for (const auto& z : f.zones)
                if (f.name_of(z) == "stress_inner") {
                    const Arg* a = f.arg(z.args, "a");
                    const Arg* b = f.arg(z.args, "b");
                    REQUIRE(a);
                    REQUIRE(b);
                    CHECK(static_cast<int64_t>(b->u) == static_cast<int64_t>(a->u) * 7 + 3);
                    break;
                }
        }
    }
    stop.store(true);
    for (auto& t : ts) t.join();
    MESSAGE("snapshots: " << snapshots << ", saves: " << saves << ", records/snapshot avg: "
                          << (snapshots ? total_records / static_cast<uint64_t>(snapshots) : 0));
    svkt::Stats st = svkt::stats();
    CHECK(st.events_written > 0);
    CHECK(st.events_demoted > 0);  // the pool is small enough that demotion happened
    CHECK(snapshots >= 2);
    MESSAGE("written " << st.events_written << " demoted " << st.events_demoted << " discarded " << st.events_discarded
                       << " dropped_no_chunk " << st.events_dropped_no_chunk);
}

TEST_CASE("stats") {
    ensure_init();
    svkt::register_thread("stats-main");
    svkt::Stats st = svkt::stats();
    CHECK(st.chunks_total > 0);
    CHECK(st.chunks_free <= st.chunks_total);
    CHECK(st.threads >= 1);
    CHECK(st.events_written > 0);
    CHECK(st.events_dropped_reentrant == 0);
    CHECK_FALSE(st.client_connected);
    CHECK(st.port == 0);
    CHECK(svkt::ns_per_tick() > 0);
    uint64_t a = svkt::now_ticks();
    uint64_t b = svkt::now_ticks();
    CHECK(b >= a);
    std::set<uint64_t> ids;
    for (int i = 0; i < 1000; ++i) ids.insert(svkt::new_flow_id());
    CHECK(ids.size() == 1000);
}

TEST_CASE("shutdown and re-init keep data; events while inactive are ignored") {
    ensure_init();
    {
        SVKT_ZONE("before_shutdown");
    }
    svkt::shutdown();
    CHECK_FALSE(svkt::is_active());
    {
        SVKT_ZONE("while_inactive");
    }
    File f = save_and_load("after_shutdown.svkt");
    check_clean(f);
    CHECK(zones_named(f, "before_shutdown").size() == 1);
    CHECK(zones_named(f, "while_inactive").empty());
    REQUIRE(svkt::init(test_config()));
    CHECK(svkt::is_active());
    {
        SVKT_ZONE("after_reinit");
    }
    File g = save_and_load("after_reinit.svkt");
    CHECK(zones_named(g, "after_reinit").size() == 1);
}
