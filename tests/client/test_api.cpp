// End-to-end tests of the public API: record -> save() -> decode, export, threads, fibers,
// cross-context zones, open zones, levels, stats.
#include "svkt_gtest.hpp"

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
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(svkt::is_active()));
}

std::vector<const Zone*> zones_named(const File& f, const std::string& name) {
    std::vector<const Zone*> v;
    for (const auto& z : f.zones)
        if (f.name_of(z) == name) v.push_back(&z);
    return v;
}

void check_clean(const File& f) {
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_TRUE(f.errors.empty());
    EXPECT_TRUE(f.has_hello);
    EXPECT_TRUE(f.has_system_info);  // right after Hello in saves too (PROTOCOL 8)
    EXPECT_TRUE(f.history_begin);
    EXPECT_TRUE(f.history_end);
    EXPECT_EQ(f.undefined_refs, 0);
}

enum class Mode : int8_t { A = -3 };

void named_function_for_test() { SVKT_FUNCTION(); }

// The zone types behind the macros, for zones that are not the scope of a macro (begun on one thread and
// ended on another, kept on the heap): no payload / the 256-byte buffer of a named zone.
using PlainZone = svkt::detail::ZoneN<0>;
using ArgZone = svkt::detail::ZoneN<svkt::detail::kNamedBytes>;

}  // namespace

// hello, clocks and basic zones round trip
TEST(Api, HelloClocksAndBasicZonesRoundTrip) {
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
    EXPECT_EQ(f.hello.version, 1);
    EXPECT_EQ(f.hello.process, "svkt_api_test");
    EXPECT_EQ(f.hello.instance, svkt::instance_id());
    EXPECT_NE((f.hello.caps & proto::caps::PingPong), 0);
    EXPECT_EQ(f.hello.lib.rfind("svkt-cpp", 0), 0);
    EXPECT_GT(f.hello.ns_per_tick, 0);
    EXPECT_EQ(f.history_reason, 1);
    ASSERT_GE(f.clocks.size(), 2);
    for (size_t i = 1; i < f.clocks.size(); ++i) {
        EXPECT_GE(f.clocks[i].ticks, f.clocks[i - 1].ticks);
        EXPECT_GE(f.clocks[i].mono, f.clocks[i - 1].mono);
    }
    auto outer = zones_named(f, "rt_outer");
    auto inner = zones_named(f, "rt_inner_detail");
    auto colored = zones_named(f, "rt_colored");
    std::vector<const Zone*> fn;
    for (const auto& z : f.zones) {
        const std::string n = f.name_of(z);
        if (n.size() >= 23 && n.compare(n.size() - 23, 23, "named_function_for_test") == 0) fn.push_back(&z);
    }
    ASSERT_EQ(outer.size(), 1);
    ASSERT_EQ(inner.size(), 1);
    ASSERT_EQ(colored.size(), 1);
    ASSERT_EQ(fn.size(), 1);
    EXPECT_EQ(outer[0]->depth, 0);
    EXPECT_EQ(inner[0]->depth, 1);
    EXPECT_EQ(colored[0]->depth, 2);
    EXPECT_EQ(fn[0]->depth, 1);
    EXPECT_EQ(outer[0]->level, 1);
    EXPECT_EQ(inner[0]->level, 0);
    EXPECT_EQ(colored[0]->level, 3);
    EXPECT_EQ(f.locs.at(colored[0]->loc).color, 0x123456);
    EXPECT_EQ(f.locs.at(colored[0]->loc).level, 3);
    EXPECT_NE(f.str(f.locs.at(colored[0]->loc).file).find("test_api.cpp"), std::string::npos);
    EXPECT_GT(f.locs.at(colored[0]->loc).line, 0);
    EXPECT_LE(outer[0]->t0, inner[0]->t0);
    EXPECT_LE(inner[0]->t1, outer[0]->t1);
    EXPECT_EQ(inner[0]->track, outer[0]->track);
    EXPECT_EQ(f.tracks.at(outer[0]->track).kind, 0);
}

// zone args, runtime names and zone-bound flows
TEST(Api, ZoneArgsRuntimeNamesAndZoneBoundFlows) {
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
    ASSERT_EQ(zn.size(), 1);
    const Zone& z = *zn[0];
    EXPECT_NE((z.flags & proto::flags::HasArgs), 0);
    EXPECT_NE((z.flags & proto::flags::HasFlows), 0);
    EXPECT_EQ((z.flags & proto::flags::Truncated), 0);
    ASSERT_EQ(z.flows.size(), 1);
    EXPECT_EQ(z.flows[0].phase, 1);
    EXPECT_EQ(z.flows[0].id, fid);
    ASSERT_TRUE(f.arg(z.args, "i"));
    EXPECT_EQ(f.arg(z.args, "i")->type, 1);
    EXPECT_EQ(static_cast<int64_t>(f.arg(z.args, "i")->u), -5);
    EXPECT_EQ(f.arg(z.args, "u")->type, 2);
    EXPECT_EQ(f.arg(z.args, "u")->u, (uint64_t{1} << 60));
    EXPECT_EQ(f.arg(z.args, "d")->f, 2.5);
    EXPECT_EQ(f.arg(z.args, "b")->type, 4);
    EXPECT_EQ(f.arg(z.args, "b")->u, 0);
    EXPECT_EQ(f.arg(z.args, "cs")->s, "c-string");
    EXPECT_EQ(f.arg(z.args, "str")->s, "std::string");
    EXPECT_EQ(f.arg(z.args, "sv")->s, "view");
    EXPECT_EQ(static_cast<int64_t>(f.arg(z.args, "enum")->u), -3);
    EXPECT_EQ(f.arg(z.args, "small_u")->u, 7);

    auto zd = zones_named(f, "dynamic_name_42");
    ASSERT_EQ(zd.size(), 1);
    EXPECT_EQ(f.loc_name(zd[0]->loc), "zx_dyn_site");  // the site's name stays the fallback
    EXPECT_TRUE(zones_named(f, "OVERWRITTEN").empty());
    EXPECT_TRUE(zones_named(f, "zx_dyn_site").empty());
    auto za = zones_named(f, "zx_args");
    ASSERT_EQ(za.size(), 1);
    EXPECT_EQ(f.arg(za[0]->args, "k1")->u, 1);
    EXPECT_EQ(f.arg(za[0]->args, "k2")->s, "two");
    auto zr = zones_named(f, "zx_renamed");
    ASSERT_EQ(zr.size(), 1);  // last name wins
    EXPECT_TRUE(zones_named(f, "zx_named_dyn").empty());
    ASSERT_EQ(zr[0]->flows.size(), 2);
    EXPECT_EQ(zr[0]->flows[0].phase, 2);
    EXPECT_EQ(zr[0]->flows[1].phase, 3);
    EXPECT_EQ(zr[0]->flows[1].id, fid);
}

// truncation of names and args through the full pipeline
TEST(Api, TruncationOfNamesAndArgsThroughTheFullPipeline) {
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
    ASSERT_EQ(zs.size(), 1);
    EXPECT_NE((zs[0]->flags & proto::flags::Truncated), 0);
    const Arg* a = f.arg(zs[0]->args, "long");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->s.size() % 2, 0);
    EXPECT_LT(a->s.size(), longval.size());
    EXPECT_EQ(longval.compare(0, a->s.size(), a->s), 0);
}

// instants, counters, messages, frames and standalone flows
TEST(Api, InstantsCountersMessagesFramesAndStandaloneFlows) {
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
    ASSERT_EQ(parent.size(), 1);
    int found = 0;
    for (const auto& i : f.instants) {
        std::string n = f.name_of(i);
        if (n == "ev_instant") {
            ++found;
            EXPECT_EQ(i.level, 1);
        }
        if (n == "ev_instant_crit") {
            ++found;
            EXPECT_EQ(i.level, 3);
        }
        if (n == "ev_instant_args") {
            ++found;
            EXPECT_EQ(f.arg(i.args, "n")->u, 3);
            EXPECT_EQ(f.arg(i.args, "s")->s, "abc");
        }
        if (n.rfind("ev_", 0) == 0) {
            EXPECT_GE(i.t, parent[0]->t0);
            EXPECT_LE(i.t, parent[0]->t1);
        }
    }
    EXPECT_EQ(found, 3);
    int counters = 0;
    for (const auto& c : f.counters) {
        if (f.name_of(c) == "ev_plot") {
            ++counters;
            EXPECT_EQ(c.value, 1.5);
        }
        if (f.name_of(c) == "ev_plot_dyn") {
            ++counters;
            EXPECT_EQ(c.value, 42);
        }
        EXPECT_NE(f.name_of(c), "ev_plot_site");  // the runtime name replaces the site's
    }
    EXPECT_EQ(counters, 2);
    int msgs = 0;
    for (const auto& m : f.messages) {
        if (m.text == "ev hello message") {
            ++msgs;
            EXPECT_EQ(m.level, 2);
        }
        if (m.text == "ev formatted 17 ok") {
            ++msgs;
            EXPECT_EQ(m.level, 1);
        }
        if (m.text.size() == 1024 && m.text[0] == 'x') {
            ++msgs;
            EXPECT_NE((m.flags & proto::flags::Truncated), 0);
        }
    }
    EXPECT_EQ(msgs, 3);
    int frames = 0;
    for (const auto& fr : f.frames)
        if (f.name_of(fr) == "ev_camera0") {
            ++frames;
            EXPECT_EQ(fr.level, 2);
        }
    EXPECT_EQ(frames, 1);
    std::vector<const FlowRec*> fl;
    for (const auto& x : f.flows)
        if (x.id == fid) fl.push_back(&x);
    ASSERT_EQ(fl.size(), 3);
    EXPECT_EQ(fl[0]->phase, 1);
    EXPECT_EQ(fl[0]->depth, parent[0]->depth);  // bound to the innermost open zone
    EXPECT_EQ(fl[1]->phase, 3);
    EXPECT_EQ(fl[2]->phase, 2);
    for (const FlowRec* x : fl) EXPECT_EQ(x->name_id, 0);  // SVKT_FLOW_*: a location without a name, so no name
    std::vector<std::string> named;
    for (const auto& x : f.flows)
        if (x.id == fid_named) named.push_back(std::to_string(x.phase) + ":" + f.str(x.name_id));
    EXPECT_EQ(named, (std::vector<std::string>{"1:post", "2:hop", "3:run"}));
    EXPECT_EQ(fl[2]->depth, proto::kFlowDepthInnermost);
}

// severity: warn / error instants, messages and zones; default level Critical, explicit level wins
TEST(Api, SeverityWarnErrorInstantsMessagesAndZonesDefaultLevelCriticalExplicitLevelWins) {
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
        ASSERT_NE(it, want_instants.end()) << n;
        SCOPED_TRACE(n);
        EXPECT_EQ(i.level, it->second.level);
        EXPECT_EQ(i.severity, it->second.severity);
        EXPECT_EQ(severity_of(i.flags), i.severity);
        EXPECT_EQ(f.locs.at(i.loc).level, it->second.level);  // the location carries the level, not the severity
    }
    for (const auto& kv : want_instants) EXPECT_EQ(seen[kv.first], 1) << kv.first;
    for (const auto& i : f.instants) {
        const std::string n = f.name_of(i);
        if (n == "sev_error_args") {
            EXPECT_EQ(f.arg(i.args, "code")->u, 7);
            EXPECT_EQ(f.arg(i.args, "what")->s, "grab");
            EXPECT_EQ(i.args.size(), 2);  // the severity is not an arg
            EXPECT_NE((i.flags & proto::flags::HasArgs), 0);
        }
        if (n == "sev_warn") {
            EXPECT_EQ((i.flags & ~proto::flags::SeverityMask), 0);
        }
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
            EXPECT_NE((m.flags & proto::flags::Truncated), 0);
            EXPECT_EQ(m.severity, 1);
            EXPECT_EQ(m.level, 3);
            continue;
        }
        if (m.text.rfind("sev ", 0) != 0) continue;
        ++seen_msgs[m.text];
        auto it = want_msgs.find(m.text);
        ASSERT_NE(it, want_msgs.end()) << m.text;
        SCOPED_TRACE(m.text);
        EXPECT_EQ(m.level, it->second.level);
        EXPECT_EQ(m.severity, it->second.severity);
        EXPECT_EQ((m.flags & proto::flags::Truncated), 0);
    }
    EXPECT_TRUE(long_seen);
    for (const auto& kv : want_msgs) EXPECT_EQ(seen_msgs[kv.first], 1) << kv.first;

    const std::map<std::string, int> want_zones = {
        {"sev_parent", 0},     {"sev_zone_error", 2}, {"sev_zone_warn_args", 1}, {"sev_zone_back_to_info", 0},
        {"sev_zone_plain", 0},
    };
    for (const auto& kv : want_zones) {
        auto zs = zones_named(f, kv.first);
        ASSERT_EQ(zs.size(), 1) << kv.first;
        SCOPED_TRACE(kv.first);
        EXPECT_EQ(zs[0]->severity, kv.second);
        EXPECT_EQ(zs[0]->level, 1);  // a zone's severity does not change its level
    }
    EXPECT_EQ(f.arg(zones_named(f, "sev_zone_warn_args")[0]->args, "k")->u, 1);
    // Every other record of this test is Info (no stray severity bits).
    for (const auto& c : f.counters) EXPECT_EQ(c.severity, 0);
    for (const auto& fr : f.frames) EXPECT_EQ(fr.severity, 0);
    for (const auto& fl : f.flows) EXPECT_EQ(fl.severity, 0);
}

// severity in the Chrome JSON export: ",warning" / ",error" appended to cat, never an arg
TEST(Api, SeverityInTheChromeJSONExportWarningErrorAppendedToCatNeverAnArg) {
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
    ASSERT_TRUE(svkt::export_chrome_json(p.c_str()));
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    in.close();
    std::error_code ec;
    std::filesystem::remove(p, ec);
    json::Value v;
    std::string err;
    ASSERT_TRUE(json::parse(ss.str(), v, err)) << err;
    const json::Value* evs = v.get("traceEvents");
    ASSERT_TRUE(evs);
    std::map<std::string, std::string> cat;  // ph:name -> cat
    std::map<std::string, std::vector<std::string>> arg_keys;
    for (const auto& e : evs->arr) {
        const std::string name = e.s("name");
        if (name.rfind("jsev", 0) != 0) continue;
        const std::string key = e.s("ph") + ":" + name;
        EXPECT_EQ(cat.count(key), 0) << key;
        cat[key] = e.s("cat");
        if (const json::Value* a = e.get("args")) arg_keys[key] = a->keys;
    }
    EXPECT_EQ(cat["X:jsev_parent"], "normal");
    EXPECT_EQ(cat["i:jsev_info"], "normal");
    EXPECT_EQ(cat["i:jsev_warn"], "critical,warning");
    EXPECT_EQ(cat["i:jsev_error"], "critical,error");
    EXPECT_EQ(cat["i:jsev_warn_detail"], "detail,warning");
    EXPECT_EQ(cat["i:jsev warn message"], "message,warning");
    EXPECT_EQ(cat["i:jsev error 5"], "message,error");
    EXPECT_EQ(cat["i:jsev info message"], "message");
    EXPECT_EQ(cat["X:jsev_zone_error"], "normal,error");
    // args are exactly the record's args (Message: exactly {text, level})
    EXPECT_EQ(arg_keys["i:jsev_error"], std::vector<std::string>{"code"});
    EXPECT_TRUE(arg_keys["i:jsev_warn"].empty());
    EXPECT_TRUE(arg_keys["X:jsev_zone_error"].empty());
    EXPECT_EQ(arg_keys["i:jsev warn message"], (std::vector<std::string>{"text", "level"}));
}

// levels: runtime min_level filter
TEST(Api, LevelsRuntimeMinLevelFilter) {
    ensure_init();
    svkt::set_min_level(svkt::Level::Important);
    EXPECT_EQ(svkt::min_level(), svkt::Level::Important);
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
    EXPECT_TRUE(zones_named(f, "lvl_normal_filtered").empty());
    ASSERT_EQ(zones_named(f, "lvl_important_kept").size(), 1);
    EXPECT_EQ(zones_named(f, "lvl_important_kept")[0]->depth, 0);
    EXPECT_EQ(zones_named(f, "lvl_detail_kept").size(), 1);
}

// min_level() may be read while another thread changes it
TEST(Api, MinLevelMayBeReadWhileAnotherThreadChangesIt) {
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
    EXPECT_EQ(bad.load(), 0);
    EXPECT_EQ(svkt::min_level(), svkt::Level::Detail);
}

// the OS thread name is picked up when a thread attaches
TEST(Api, TheOSThreadNameIsPickedUpWhenAThreadAttaches) {
    ensure_init();
    std::string got;
    std::thread([&] {
        svkt::detail::os::set_current_thread_name("native-\xC3\xA4-name");  // "native-a-umlaut-name" (UTF-8)
        got = svkt::detail::current_slot()->name;
    }).join();
    EXPECT_EQ(got, "native-\xC3\xA4-name");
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
    EXPECT_EQ(got, long_name.substr(0, 62));
#endif
}

// open-zone reads never pair a reused fiber entry's new track with the previous fiber's zones
TEST(Api, OpenZoneReadsNeverPairAReusedFiberEntrysNewTrackWithThePreviousFibersZones) {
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
    SVKT_NOTE("open zones seen " << zones_seen.load() << ", mismatched " << mismatches.load());
    EXPECT_GT(zones_seen.load(), 0);
    EXPECT_EQ(mismatches.load(), 0);
}

// thread exit: records survive and names resolve
TEST(Api, ThreadExitRecordsSurviveAndNamesResolve) {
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
    ASSERT_EQ(zs.size(), 100);
    const uint64_t track = zs[0]->track;
    for (auto* z : zs) EXPECT_EQ(z->track, track);
    EXPECT_EQ(f.track_name(track), "exiting-worker");
    EXPECT_EQ(f.tracks.at(track).os_tid, os_tid);
    EXPECT_EQ(f.track_end.count(track), 1);
    EXPECT_GE(f.track_end.at(track), zs.back()->t1);
}

// many short-lived threads (slot reuse, graveyard names)
TEST(Api, ManyShortLivedThreadsSlotReuseGraveyardNames) {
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
    EXPECT_EQ(zs.size(), static_cast<size_t>(kThreads * 10));
    std::map<int64_t, std::set<uint64_t>> tracks_per_id;
    for (auto* z : zs) tracks_per_id[static_cast<int64_t>(f.arg(z->args, "id")->u)].insert(z->track);
    EXPECT_EQ(tracks_per_id.size(), static_cast<size_t>(kThreads));
    std::set<uint64_t> all_tracks;
    int named_ok = 0;
    for (auto& kv : tracks_per_id) {
        EXPECT_EQ(kv.second.size(), 1);  // one track per thread
        all_tracks.insert(*kv.second.begin());
        if (f.track_name(*kv.second.begin()) == "short-" + std::to_string(kv.first)) ++named_ok;
    }
    EXPECT_EQ(all_tracks.size(), static_cast<size_t>(kThreads));  // track ids never reused
    EXPECT_EQ(named_ok, kThreads);                                // graveyard keeps names of reused slots
}

namespace {
constinit svkt::SourceLoc g_loc_cross{"cross_zone", "test", "test_api.cpp", 1, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_fiber_outer{"fiber_outer", "test", "test_api.cpp", 2, 0, svkt::Level::Normal};
}  // namespace

// CROSS_CONTEXT: thread-context zone ending on another thread
TEST(Api, CROSSCONTEXTThreadContextZoneEndingOnAnotherThread) {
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
    ASSERT_EQ(cz.size(), 1);
    EXPECT_EQ(cz[0]->track, track_a);
    EXPECT_NE((cz[0]->flags & proto::flags::CrossContext), 0);
    auto bz = zones_named(f, "cross_b_zone");
    ASSERT_EQ(bz.size(), 1);
    EXPECT_NE(bz[0]->track, track_a);
    EXPECT_EQ(bz[0]->depth, 0);
    EXPECT_EQ((bz[0]->flags & proto::flags::CrossContext), 0);
}

namespace {
constinit svkt::SourceLoc g_loc_xtask{"xctx_task", "test", "test_api.cpp", 3, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_xnext{"xctx_next", "test", "test_api.cpp", 4, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_loc_xflow{"xctx_flow", "test", "test_api.cpp", 5, 0, svkt::Level::Normal};

// Open zones currently reported for a context, restricted to one source location.
size_t open_count(const svkt::detail::Context* c, const svkt::SourceLoc& loc) {
    std::vector<svkt::detail::OpenZoneInfo> out;
    EXPECT_TRUE(svkt::detail::read_open_zones(c, out));  // (on a worker thread: no throwing check)
    return static_cast<size_t>(std::count_if(
        out.begin(), out.end(), [&](const svkt::detail::OpenZoneInfo& z) { return z.loc == loc.id.load(); }));
}
}  // namespace

// CROSS_CONTEXT: a zone ended on another thread leaves no phantom open zone and no extra depth
TEST(Api, CROSSCONTEXTAZoneEndedOnAnotherThreadLeavesNoPhantomOpenZoneAndNoExtraDepth) {
    // w0 begins 'task', w1 ends it (CROSS_CONTEXT), w0 then begins and ends 'next' (with a flow);
    // twice. The origin's later zones and flows keep their depth, and the ended zone is no longer
    // reported as open (live OpenZone sets, saves).
    ensure_init();
    std::unique_ptr<PlainZone> task;
    svkt::detail::Context* w0_ctx = nullptr;
    uint64_t w0_track = 0, w1_track = 0;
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
        w1_track = svkt::detail::current_track();  // (0 if ending the zones did not attach w1)
    });
    w1.join();
    w0.join();
    EXPECT_EQ(open_after_end[0], 0);
    EXPECT_EQ(open_after_end[1], 0);
    File f = save_and_load("xctx_depth.svkt");
    check_clean(f);
    // This test's zones: on w0 or w1 (the CROSS_CONTEXT test case below records zones at the same locations).
    auto mine = [&](const char* name) {
        std::vector<const Zone*> v;
        for (const Zone* z : zones_named(f, name))
            if (z->track == w0_track || (w1_track != 0 && z->track == w1_track)) v.push_back(z);
        return v;
    };
    auto nz = mine("xctx_next");
    ASSERT_EQ(nz.size(), 2);
    for (auto* z : nz) {
        EXPECT_EQ(z->track, w0_track);
        EXPECT_EQ(z->depth, 0);
        EXPECT_EQ((z->flags & proto::flags::CrossContext), 0);
    }
    auto tz = mine("xctx_task");
    ASSERT_EQ(tz.size(), 2);
    for (auto* z : tz) {
        EXPECT_EQ(z->depth, 0);
        EXPECT_NE((z->flags & proto::flags::CrossContext), 0);
    }
    int flows = 0;
    for (const auto& fl : f.flows) {
        if (fl.track != w0_track) continue;
        ++flows;
        EXPECT_EQ(fl.depth, 0);  // bound to 'next' at depth 0, not to a phantom
    }
    EXPECT_EQ(flows, 2);
    for (const auto& o : f.open_zones) EXPECT_NE(o.track, w0_track);
}

// CROSS_CONTEXT: fiber slices and standalone flows after a zone ended elsewhere are not one level deeper
TEST(Api, CROSSCONTEXTFiberSlicesAndStandaloneFlowsAfterAZoneEndedElsewhereAreNotOneLevelDeeper) {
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
            EXPECT_TRUE(fs.entered());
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
        EXPECT_EQ(fl.depth, proto::kFlowDepthInnermost);
    }
    EXPECT_EQ(flows, 1);
    int slices = 0;
    for (const auto& s : f.slices) {
        if (s.track != w0_track) continue;
        ++slices;
        EXPECT_EQ(s.fiber, fib.track_id());
        EXPECT_EQ(s.depth, 0);
    }
    EXPECT_EQ(slices, 1);
    int nexts = 0;
    for (auto* z : zones_named(f, "xctx_next")) {
        if (z->track != w0_track) continue;
        ++nexts;
        EXPECT_EQ(z->depth, 0);
    }
    EXPECT_EQ(nexts, 1);
}

// open zones of a busy deep stack are always read (outer zones survive inner churn)
TEST(Api, OpenZonesOfABusyDeepStackAreAlwaysReadOuterZonesSurviveInnerChurn) {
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
    SVKT_NOTE("reads " << reads << ", failed " << failed << ", outer missing " << missing_outer << ", short "
                       << short_reads);
    EXPECT_EQ(failed, 0);
    EXPECT_EQ(missing_outer, 0);
    EXPECT_EQ(short_reads, 0);
}

// concurrent fiber zones on one fiber from several threads never make its open zones unreadable
TEST(Api, ConcurrentFiberZonesOnOneFiberFromSeveralThreadsNeverMakeItsOpenZonesUnreadable) {
    // SVKT_FIBER_ZONE on one Fiber from two threads at once (e.g. an IO-completion thread and a
    // worker): depth is undefined then, but the open-stack seqlock must never stay odd, so the
    // fiber's (and a later fiber reusing the entry's) open zones stay readable.
    ensure_init();
    static constinit svkt::SourceLoc fz{"two_writer_zone", "f", "test_api.cpp", 9, 0, svkt::Level::Normal};
    static constinit svkt::SourceLoc after{"two_writer_after", "f", "test_api.cpp", 10, 0, svkt::Level::Normal};
    auto fiber = std::make_unique<svkt::Fiber>("two writers");
    svkt::detail::Context* c = fiber->context();
    ASSERT_NE(c, nullptr);
    ASSERT_GT(c->open_cap, 0);  // a table entry (not the fallback context)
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
    EXPECT_EQ((c->seq.load() & 1u), 0);
    for (uint32_t i = 0; i < c->open_cap; ++i)
        EXPECT_EQ(((c->open[i].loc_level.load() >> svkt::detail::kOpenVerShift) & 1u), 0);
    // Correct use afterwards: one zone opened on the fiber is reported.
    c->depth.store(0);  // (depth itself is undefined after concurrent use)
    svkt::detail::ZoneState z;
    svkt::detail::zone_begin_fiber(z, after, *fiber);
    EXPECT_EQ(open_count(c, after), 1);
    svkt::detail::zone_end(z);
}

// a thread that found the thread table full counts every lost event and attaches once a slot is free
TEST(Api, AThreadThatFoundTheThreadTableFullCountsEveryLostEventAndAttachesOnceASlotIsFree) {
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
    EXPECT_EQ(s1.events_dropped_no_chunk - s0.events_dropped_no_chunk, 1000);
    EXPECT_EQ(s1.events_written, s0.events_written);
    EXPECT_EQ(s2.events_dropped_no_chunk, s1.events_dropped_no_chunk);
    EXPECT_EQ(s2.events_written - s1.events_written, 1000);
    File f = save_and_load("late_attach.svkt");
    EXPECT_EQ(zones_named(f, "late_zone").size(), 1000);
    EXPECT_TRUE(zones_named(f, "late_zone_full").empty());
}

// fibers: zones across threads keep the fiber track and depth
TEST(Api, FibersZonesAcrossThreadsKeepTheFiberTrackAndDepth) {
    ensure_init();
    auto* fiber = new svkt::Fiber("conn 17");
    ASSERT_NE(fiber->track_id(), 0);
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
    ASSERT_TRUE(f.tracks.count(ftrack));
    EXPECT_EQ(f.tracks.at(ftrack).kind, 1);
    EXPECT_EQ(f.tracks.at(ftrack).name, "conn 17");
    EXPECT_EQ(f.tracks.at(ftrack).parent, main_track);
    auto o = zones_named(f, "fiber_outer");
    auto sa = zones_named(f, "fiber_step_a");
    auto sb = zones_named(f, "fiber_step_b");
    ASSERT_EQ(o.size(), 1);
    ASSERT_EQ(sa.size(), 1);
    ASSERT_EQ(sb.size(), 1);
    EXPECT_EQ(o[0]->track, ftrack);
    EXPECT_EQ(sa[0]->track, ftrack);
    EXPECT_EQ(sb[0]->track, ftrack);
    EXPECT_EQ(o[0]->depth, 0);
    EXPECT_EQ(sa[0]->depth, 1);
    EXPECT_EQ(sb[0]->depth, 1);
    EXPECT_EQ((o[0]->flags & proto::flags::CrossContext), 0);
    EXPECT_EQ(f.arg(o[0]->args, "started_on")->s, "A");
    delete fiber;
    File f2 = save_and_load("fibers2.svkt");
    check_clean(f2);
    EXPECT_EQ(f2.track_end.count(ftrack), 1);
}

// AsyncZone: overlapping zones of one group, each on its own fiber, ended on any thread
TEST(Api, AsyncZoneOverlappingZonesOfOneGroupEachOnItsOwnFiberEndedOnAnyThread) {
    ensure_init();
    svkt::AsyncZone a, b, filtered;
    SVKT_ASYNC_BEGIN(a, "Commands").name(std::string("LoadRecipe")).arg("id", 7);
    int b_name_calls = 0;
    SVKT_ASYNC_BEGIN(b, "Commands").name([&] {  // an invocable name: called once, the zone is active
        ++b_name_calls;
        return "Commands reset";
    });
    EXPECT_EQ(b_name_calls, 1);
    const uint64_t main_track = svkt::detail::current_track();  // (attached by the begins at the latest)
    ASSERT_NE(main_track, 0);
    ASSERT_TRUE(a.active());
    ASSERT_TRUE(b.active());
    const uint64_t ta = a.fiber()->track_id(), tb = b.fiber()->track_id();
    EXPECT_NE(ta, tb);
    {
        // Work on b's fiber from a thread: its zones land on b's track, one level down.
        std::thread w([&] {
            svkt::FiberScope s(*b.fiber());
            EXPECT_TRUE(s.entered());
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
            EXPECT_EQ(o.depth, 0);
            EXPECT_EQ(open.loc_name(o.loc), "Commands");
            ++open_seen;
        }
    EXPECT_EQ(open_seen, 2);
    std::thread([&] { a.end(); }).join();  // a ends on another thread, after b began: they overlap
    EXPECT_FALSE(a.active());
    EXPECT_EQ(a.fiber(), nullptr);
    a.end();  // a second end does nothing
    b.end();
    // Filtered by the runtime level: not active, no fiber. A chained argument is evaluated (the macro is
    // compiled in) but ignored; an invocable name is not called.
    const svkt::Level prev = svkt::min_level();
    svkt::set_min_level(svkt::Level::Important);
    bool named = false;
    int filtered_name_calls = 0;
    SVKT_ASYNC_BEGIN(filtered, "Commands").name((named = true, "x")).arg("k", 1);
    EXPECT_FALSE(filtered.active());
    SVKT_ASYNC_BEGIN(filtered, "Commands").name([&] {
        ++filtered_name_calls;
        return std::string("x");
    });
    svkt::set_min_level(prev);
    EXPECT_FALSE(filtered.active());
    EXPECT_EQ(filtered.fiber(), nullptr);
    EXPECT_TRUE(named);
    EXPECT_EQ(filtered_name_calls, 0);
    // Begun again after it ended: a new fiber; an empty runtime name keeps the group's.
    SVKT_ASYNC_BEGIN(a, "Commands").name("");
    ASSERT_TRUE(a.active());
    const uint64_t ta2 = a.fiber()->track_id();
    EXPECT_NE(ta2, ta);
    a.end();

    File f = save_and_load("async.svkt");
    check_clean(f);
    for (uint64_t t : {ta, tb, ta2}) {
        ASSERT_TRUE(f.tracks.count(t));
        EXPECT_EQ(f.tracks.at(t).kind, static_cast<uint8_t>(proto::TrackKind::Async));
        EXPECT_EQ(f.tracks.at(t).name, "Commands");
        EXPECT_EQ(f.tracks.at(t).parent, main_track);
        EXPECT_EQ(f.track_end.count(t), 1);
    }
    auto za = zones_named(f, "LoadRecipe");
    auto zb = zones_named(f, "Commands reset");
    auto zh = zones_named(f, "async_handler");
    ASSERT_EQ(za.size(), 1);
    ASSERT_EQ(zb.size(), 1);
    ASSERT_EQ(zh.size(), 1);
    EXPECT_EQ(za[0]->track, ta);
    EXPECT_EQ(zb[0]->track, tb);
    EXPECT_EQ(zh[0]->track, tb);
    EXPECT_EQ(za[0]->depth, 0);
    EXPECT_EQ(zb[0]->depth, 0);
    EXPECT_EQ(zh[0]->depth, 1);
    EXPECT_EQ((za[0]->flags & proto::flags::CrossContext), 0);
    EXPECT_EQ(f.arg(za[0]->args, "id")->u, 7);
    EXPECT_LT(za[0]->t0, zb[0]->t0);  // overlapping: b began before a ended
    EXPECT_LT(zb[0]->t0, za[0]->t1);
    EXPECT_EQ(f.loc_name(za[0]->loc), "Commands");
    int unnamed = 0;  // the third one had an empty name: it keeps the group's
    for (const auto& z : f.zones)
        if (z.track == ta2 && f.name_of(z) == "Commands") ++unnamed;
    EXPECT_EQ(unnamed, 1);
    // Chrome JSON (PROTOCOL 9): an async track is a tid "async: <name>" with track_kind "async".
    const std::string json_path = temp_path("async.json");
    ASSERT_TRUE(svkt::export_chrome_json(json_path.c_str()));
    std::ifstream in(json_path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    EXPECT_NE(ss.str().find("\"async: Commands\""), std::string::npos);
    EXPECT_NE(ss.str().find("\"track_kind\":\"async\""), std::string::npos);
}

// fiber_enter/leave: ordinary zones record on the fiber, slices on the thread
TEST(Api, FiberEnterLeaveOrdinaryZonesRecordOnTheFiberSlicesOnTheThread) {
    ensure_init();
    svkt::Fiber fiber("entered fiber");
    {
        SVKT_ZONE("enter_thread_outer");
        ASSERT_TRUE(svkt::detail::fiber_enter(fiber));
        EXPECT_EQ(svkt::detail::current_track(), fiber.track_id());
        // a second thread cannot enter it concurrently
        bool other = true;
        std::thread t([&] { other = svkt::detail::fiber_enter(fiber); });
        t.join();
        EXPECT_FALSE(other);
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
        EXPECT_TRUE(entered2);
        SVKT_ZONE("enter_thread_after");
    }
    File f = save_and_load("enter.svkt");
    check_clean(f);
    auto in = zones_named(f, "enter_in_fiber");
    auto in2 = zones_named(f, "enter_in_fiber_t2");
    auto outer = zones_named(f, "enter_thread_outer");
    auto after = zones_named(f, "enter_thread_after");
    ASSERT_EQ(in.size(), 1);
    ASSERT_EQ(in2.size(), 1);
    ASSERT_EQ(outer.size(), 1);
    ASSERT_EQ(after.size(), 1);
    EXPECT_EQ(in[0]->track, fiber.track_id());
    EXPECT_EQ(in[0]->depth, 0);
    EXPECT_EQ(in2[0]->track, fiber.track_id());
    EXPECT_EQ(in2[0]->depth, 0);
    EXPECT_EQ(after[0]->depth, 1);  // thread depth restored after leave
    std::vector<const Slice*> slices;
    for (const auto& s : f.slices)
        if (s.fiber == fiber.track_id()) slices.push_back(&s);
    ASSERT_EQ(slices.size(), 2);
    if (slices[0]->track != outer[0]->track) std::swap(slices[0], slices[1]);
    EXPECT_EQ(slices[0]->track, outer[0]->track);
    EXPECT_EQ(slices[0]->depth, 1);
    EXPECT_LE(slices[0]->t0, in[0]->t0);
    EXPECT_GE(slices[0]->t1, in[0]->t1);
    EXPECT_NE(slices[1]->track, outer[0]->track);
    bool inst = false;
    for (const auto& i : f.instants)
        if (f.name_of(i) == "enter_instant_in_fiber") inst = i.track == fiber.track_id();
    EXPECT_TRUE(inst);
}

// a fiber destroyed while entered on this thread is left (innermost, below others, fallback)
TEST(Api, AFiberDestroyedWhileEnteredOnThisThreadIsLeftInnermostBelowOthersFallback) {
    ensure_init();
    svkt::register_thread("dead-fiber-main");
    const uint64_t main_track = svkt::detail::current_track();
    ASSERT_NE(main_track, 0);
    ASSERT_FALSE(svkt::detail::is_fiber_track(main_track));
    uint64_t dead_inner = 0, dead_below = 0, live_track = 0;
    {
        SVKT_ZONE("dead_fiber_outer");
        // innermost: an ordinary leave happens in ~Fiber
        auto* f1 = new svkt::Fiber("dead innermost");
        dead_inner = f1->track_id();
        ASSERT_TRUE(svkt::detail::fiber_enter(*f1));
        {
            SVKT_ZONE("in_dead_inner");
        }
        delete f1;
        EXPECT_EQ(svkt::detail::current_track(), main_track);

        // below another entered fiber: the frame above returns to the thread, not to the dead one
        auto* dead = new svkt::Fiber("dead below");
        dead_below = dead->track_id();
        svkt::Fiber live("live above");
        live_track = live.track_id();
        ASSERT_TRUE(svkt::detail::fiber_enter(*dead));
        ASSERT_TRUE(svkt::detail::fiber_enter(live));
        delete dead;
        EXPECT_EQ(svkt::detail::current_track(), live_track);
        {
            SVKT_ZONE("in_live_above");
        }
        svkt::detail::fiber_leave();
        EXPECT_EQ(svkt::detail::current_track(), main_track);
        svkt::Fiber reuse("reuses the table entries");
        EXPECT_EQ(svkt::detail::current_track(), main_track);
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
        ASSERT_TRUE(fb);
        ASSERT_TRUE(svkt::detail::fiber_enter(*fb));
        fb.reset();  // its memory is gone (the context it used is free for reuse)
        EXPECT_EQ(svkt::detail::current_track(), main_track);
    }
    {
        SVKT_ZONE("after_dead_fibers");
    }
    File f = save_and_load("dead_fibers.svkt");
    check_clean(f);
    auto outer = zones_named(f, "dead_fiber_outer");
    auto after = zones_named(f, "after_dead_fibers");
    ASSERT_EQ(outer.size(), 1);
    ASSERT_EQ(after.size(), 1);
    EXPECT_EQ(after[0]->depth, outer[0]->depth);  // thread depth restored
    auto in1 = zones_named(f, "in_dead_inner");
    auto in2 = zones_named(f, "in_live_above");
    ASSERT_EQ(in1.size(), 1);
    ASSERT_EQ(in2.size(), 1);
    EXPECT_EQ(in1[0]->track, dead_inner);
    EXPECT_EQ(in2[0]->track, live_track);
    const Slice* s_below = nullptr;
    const Slice* s_live = nullptr;
    for (const auto& sl : f.slices) {
        if (sl.fiber == dead_below) s_below = &sl;
        if (sl.fiber == live_track) s_live = &sl;
    }
    ASSERT_TRUE(s_below);
    ASSERT_TRUE(s_live);
    // the dead fiber's slice still encloses the slice entered above it
    EXPECT_EQ(s_below->track, main_track);
    EXPECT_EQ(s_live->track, main_track);
    EXPECT_EQ(s_live->depth, s_below->depth + 1);
    EXPECT_LE(s_below->t0, s_live->t0);
    EXPECT_GE(s_below->t1, s_live->t1);
}

// a FiberScope whose Fiber is destroyed inside it leaves the enclosing fiber entered
TEST(Api, AFiberScopeWhoseFiberIsDestroyedInsideItLeavesTheEnclosingFiberEntered) {
    // ~Fiber leaves a fiber entered on this thread; the scope's own leave must then not pop the
    // enclosing fiber's frame (its zones would land on the thread track and its ownership be released
    // while its scope still believes it is entered).
    ensure_init();
    svkt::register_thread("scope-dead-fiber-main");
    const uint64_t main_track = svkt::detail::current_track();
    ASSERT_NE(main_track, 0);
    svkt::Fiber outer("scope outer");
    const uint64_t outer_track = outer.track_id();
    uint64_t inner_track = 0;
    {
        svkt::FiberScope so(outer);
        ASSERT_TRUE(so.entered());
        {
            // innermost: ~Fiber does an ordinary leave
            auto inner = std::make_unique<svkt::Fiber>("scope inner, destroyed inside");
            inner_track = inner->track_id();
            svkt::FiberScope s(*inner);
            ASSERT_TRUE(s.entered());
            EXPECT_EQ(svkt::detail::current_track(), inner_track);
            {
                SVKT_ZONE("in_scope_inner");
            }
            inner.reset();
            EXPECT_EQ(svkt::detail::current_track(), outer_track);
        }
        EXPECT_EQ(svkt::detail::current_track(), outer_track);
        {
            SVKT_ZONE("after_scope_inner");
        }
        bool other = true;  // still owned by this thread
        std::thread([&] {
            other = svkt::detail::fiber_enter(outer);
            if (other) svkt::detail::fiber_leave();
        }).join();
        EXPECT_FALSE(other);
        {
            // below another entered fiber: a zombie frame, popped with the frame above it
            auto below = std::make_unique<svkt::Fiber>("scope below, destroyed inside");
            svkt::FiberScope sb(*below);
            ASSERT_TRUE(sb.entered());
            {
                svkt::Fiber above("scope above");
                svkt::FiberScope sa(above);
                ASSERT_TRUE(sa.entered());
                below.reset();
                EXPECT_EQ(svkt::detail::current_track(), above.track_id());
            }
            EXPECT_EQ(svkt::detail::current_track(), outer_track);
        }
        EXPECT_EQ(svkt::detail::current_track(), outer_track);
        {
            SVKT_ZONE("after_scope_below");
        }
    }
    EXPECT_EQ(svkt::detail::current_track(), main_track);
    {
        SVKT_ZONE("after_scope_outer");
    }
    File f = save_and_load("scope_dead_fiber.svkt");
    check_clean(f);
    auto in = zones_named(f, "in_scope_inner");
    auto a1 = zones_named(f, "after_scope_inner");
    auto a2 = zones_named(f, "after_scope_below");
    auto a3 = zones_named(f, "after_scope_outer");
    ASSERT_EQ(in.size(), 1);
    ASSERT_EQ(a1.size(), 1);
    ASSERT_EQ(a2.size(), 1);
    ASSERT_EQ(a3.size(), 1);
    EXPECT_EQ(in[0]->track, inner_track);
    EXPECT_EQ(a1[0]->track, outer_track);
    EXPECT_EQ(a2[0]->track, outer_track);
    EXPECT_EQ(a3[0]->track, main_track);
    // one slice of the outer fiber, spanning both inner scopes
    std::vector<const Slice*> slices;
    for (const auto& s : f.slices)
        if (s.fiber == outer_track) slices.push_back(&s);
    ASSERT_EQ(slices.size(), 1);
    EXPECT_LE(slices[0]->t0, a1[0]->t0);
    EXPECT_GE(slices[0]->t1, a2[0]->t1);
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

// Win32 fibers: deleting the fiber that holds a thread's exit hook does not retire the thread
TEST(Api, Win32FibersDeletingTheFiberThatHoldsAThreadsExitHookDoesNotRetireTheThread) {
    ensure_init();
    svkt::register_thread("winfiber-main");
    for (int same_thread = 0; same_thread < 2; ++same_thread) {
        SCOPED_TRACE(::testing::Message() << "same_thread = " << same_thread);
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
            EXPECT_NE(svkt::detail::current_slot(), nullptr);  // this thread is not marked dead
            EXPECT_NE(svkt::detail::current_track(), a_track.load());
            EXPECT_EQ(slot_state(a_track.load()), svkt::detail::SlotState::Active);
            go_on = true;
        }
        A.join();
        EXPECT_TRUE(a_alive_after.load());
        // A exited after re-arming its exit hook: its slot was retired normally (or reused since)
        EXPECT_NE(slot_state(a_track.load()), svkt::detail::SlotState::Active);
    }
    {
        SVKT_ZONE("main still records");
    }
    File f = save_and_load("winfiber.svkt");
    check_clean(f);
    EXPECT_EQ(zones_named(f, "main still records").size(), 1);
    EXPECT_EQ(zones_named(f, "A after delete").size(), 40000);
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

// Win32 fibers: a thread first traced in a job fiber is retired when it exits on another fiber
TEST(Api, Win32FibersAThreadFirstTracedInAJobFiberIsRetiredWhenItExitsOnAnotherFiber) {
    ensure_init();
    for (int convert_back = 0; convert_back < 2; ++convert_back) {
        SCOPED_TRACE(::testing::Message() << "convert_back = " << convert_back);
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
        ASSERT_NE(track.load(), 0);
        EXPECT_NE(slot_state(track.load()), svkt::detail::SlotState::Active);
    }
}
#endif

#if !defined(_WIN32)
// fork() while other threads hold library locks: the child never hangs, tracing is off in it
TEST(Api, ForkWhileOtherThreadsHoldLibraryLocksTheChildNeverHangsTracingIsOffInIt) {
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
        ASSERT_GT(pid, 0);
        int status = 0;
        const pid_t r = waitpid(pid, &status, 0);
        ASSERT_EQ(r, pid);
        if (WIFSIGNALED(status)) ++hung;
        else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++bad;
    }
    stop = true;
    for (auto& t : writers) t.join();
    EXPECT_EQ(hung, 0);
    EXPECT_EQ(bad, 0);
    EXPECT_TRUE(svkt::is_active());
    {
        SVKT_ZONE("parent after forks");
    }
    File f = save_and_load("fork.svkt");
    check_clean(f);
    EXPECT_EQ(zones_named(f, "parent after forks").size(), 1);
    EXPECT_TRUE(zones_named(f, "in child").empty());
}

// fork() while another thread holds the system-info lock: the child's set_system_info never hangs
TEST(Api, ForkWhileAnotherThreadHoldsTheSystemInfoLockTheChildsSetSystemInfoNeverHangs) {
    ensure_init();
    std::atomic<bool> stop{false};
    // Long values: every change allocates under the lock and keeps it a while.
    const std::string a(4096, 'a'), b(4096, 'b');
    ASSERT_TRUE(svkt::set_system_info("fork_key", a));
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
        ASSERT_GT(pid, 0);
        int status = 0;
        const pid_t r = waitpid(pid, &status, 0);
        ASSERT_EQ(r, pid);
        if (WIFSIGNALED(status)) ++hung;
        else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++bad;
    }
    stop = true;
    setter.join();
    reader.join();
    EXPECT_EQ(hung, 0);
    EXPECT_EQ(bad, 0);
    svkt::set_system_info("fork_key", "");
}
#endif

// open zones are visible in snapshots
TEST(Api, OpenZonesAreVisibleInSnapshots) {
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
    ASSERT_TRUE(svkt::export_chrome_json(json_path.c_str()));
    release.open();
    t.join();
    check_clean(f);
    std::vector<const OpenZone*> oz;
    for (const auto& o : f.open_zones)
        if (o.track == track) oz.push_back(&o);
    ASSERT_EQ(oz.size(), 3);
    EXPECT_EQ(f.loc_name(oz[0]->loc), "open_l0");
    EXPECT_EQ(f.loc_name(oz[1]->loc), "open_l1");
    EXPECT_EQ(f.loc_name(oz[2]->loc), "open_l2");
    for (int i = 0; i < 3; ++i) EXPECT_EQ(oz[static_cast<size_t>(i)]->depth, i);
    EXPECT_TRUE(zones_named(f, "open_l0").empty());
    std::ifstream in(json_path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value v;
    std::string err;
    ASSERT_TRUE(json::parse(ss.str(), v, err)) << err;
    int b_events = 0;
    for (const auto& e : v.get("traceEvents")->arr)
        if (e.s("ph") == "B" && e.s("name").rfind("open_l", 0) == 0) ++b_events;
    EXPECT_EQ(b_events, 3);
}

// Chrome JSON export is valid and contains the expected events
TEST(Api, ChromeJSONExportIsValidAndContainsTheExpectedEvents) {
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
    ASSERT_TRUE(svkt::export_chrome_json(p.c_str()));
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    json::Value v;
    std::string err;
    ASSERT_TRUE(json::parse(text, v, err)) << err;
    ASSERT_EQ(v.type, json::Value::Object);
    const json::Value* evs = v.get("traceEvents");
    ASSERT_TRUE(evs);
    ASSERT_EQ(evs->type, json::Value::Array);
    std::map<std::string, int> count;
    std::string flow_s_id, flow_f_id;
    char hexid[32];
    std::snprintf(hexid, sizeof hexid, "0x%016llx", static_cast<unsigned long long>(fid));
    bool producer_args = false, consumer_args = false, worker_named = false, origin = false;
    for (const auto& e : evs->arr) {
        const std::string ph = e.s("ph");
        const std::string name = e.s("name");
        ASSERT_TRUE(e.get("pid"));
        if (ph != "M") {
            const json::Value* ts = e.get("ts");
            ASSERT_TRUE(ts);
            EXPECT_GE(ts->num, 0);
            auto dot = ts->str.find('.');
            ASSERT_NE(dot, std::string::npos);
            EXPECT_EQ(ts->str.size() - dot - 1, 3);
        }
        count[ph + ":" + name]++;
        if (ph == "X" && name == "json_producer") {
            producer_args = e.get("args")->get("pi")->num == 3.14159;
            EXPECT_TRUE(e.get("dur"));
        }
        if (ph == "X" && name == "json_consumer") {
            const json::Value* a = e.get("args");
            consumer_args = a->s("quote") == "a\"b\\c\x01" && a->s("big") == "1152921504606846976" &&
                            a->s("neg") == "-36028797018963968";
        }
        if (ph == "s" && e.s("cat") == "svkt.flow" && e.s("id") == hexid) flow_s_id = e.s("id");
        if (ph == "f" && e.s("cat") == "svkt.flow" && e.s("id") == hexid) {
            flow_f_id = e.s("id");
            EXPECT_EQ(e.s("bp"), "e");
        }
        if (ph == "M" && name == "thread_name" && e.get("args")->s("name") == "json \"worker\"\n") worker_named = true;
        if (ph == "M" && name == "process_labels" && e.get("args")->get("svkt_origin_realtime_ns")) {
            origin = true;
            // PROTOCOL 9: the SystemInfo entries as an object of strings
            const json::Value* sys = e.get("args")->get("system");
            ASSERT_TRUE(sys);
            EXPECT_FALSE(sys->s("os").empty());
            EXPECT_FALSE(sys->s("arch").empty());
            EXPECT_FALSE(sys->s("ram_bytes").empty());
        }
    }
    EXPECT_TRUE(producer_args);
    EXPECT_TRUE(consumer_args);
    EXPECT_TRUE(worker_named);
    EXPECT_TRUE(origin);
    EXPECT_EQ(flow_s_id, hexid);
    EXPECT_EQ(flow_f_id, hexid);
    EXPECT_EQ(count["C:json_counter"], 1);
    EXPECT_EQ(count["i:json_frame"], 1);
    EXPECT_EQ(count["M:process_name"], 1);
}

// set_system_info: refused keys, limit, order; saves and Chrome JSON carry the entries
TEST(Api, SetSystemInfoRefusedKeysLimitOrderSavesAndChromeJSONCarryTheEntries) {
    ensure_init();
    // Refused: empty key, the machine's keys (PROTOCOL 4).
    EXPECT_FALSE(svkt::set_system_info("", "x"));
    for (const char* k : {"os", "arch", "cpu", "logical_cpus", "ram_bytes", "page_size"})
        EXPECT_FALSE(svkt::set_system_info(k, "x"));
    EXPECT_TRUE(svkt::set_system_info("never_set", ""));  // removing an absent key is fine
    // 128 application keys at most; replacing one of them still works at the limit.
    for (int i = 0; i < 128; ++i) ASSERT_TRUE(svkt::set_system_info("k" + std::to_string(i), "v"));
    EXPECT_FALSE(svkt::set_system_info("k128", "v"));
    EXPECT_TRUE(svkt::set_system_info("k5", "changed"));
    for (int i = 0; i < 128; ++i) ASSERT_TRUE(svkt::set_system_info("k" + std::to_string(i), ""));
    // The C API: NULL value removes, NULL key is refused.
    EXPECT_EQ(svkt_set_system_info("config", "fast\nmode=2"), 1);
    EXPECT_EQ(svkt_set_system_info(nullptr, "x"), 0);
    EXPECT_EQ(svkt_set_system_info("c_removed", "1"), 1);
    EXPECT_EQ(svkt_set_system_info("c_removed", nullptr), 1);
    EXPECT_TRUE(svkt::set_system_info("version", "2.3.1"));

    const std::string native = temp_path("sysinfo.svkt");
    ASSERT_TRUE(svkt::save(native.c_str()));
    const File f = load(native);
    check_clean(f);
    ASSERT_GE(f.system_info.size(), 3);
    EXPECT_EQ(f.system_info.front().first, "os");
    EXPECT_EQ(f.system_info[f.system_info.size() - 2], (std::pair<std::string, std::string>("config", "fast\nmode=2")));
    EXPECT_EQ(f.system_info.back(), (std::pair<std::string, std::string>("version", "2.3.1")));
    for (const auto& e : f.system_info) EXPECT_NE(e.first, "c_removed");

    const std::string chrome = temp_path("sysinfo.json");
    ASSERT_TRUE(svkt::export_chrome_json(chrome.c_str()));
    std::ifstream in(chrome, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    json::Value v;
    std::string err;
    ASSERT_TRUE(json::parse(ss.str(), v, err)) << err;
    bool found = false;
    for (const auto& e : v.get("traceEvents")->arr) {
        if (e.s("name") != "process_labels") continue;
        const json::Value* sys = e.get("args")->get("system");
        ASSERT_TRUE(sys);
        EXPECT_EQ(sys->s("config"), "fast\nmode=2");
        EXPECT_EQ(sys->s("version"), "2.3.1");
        EXPECT_EQ(sys->keys.back(), "version");
        found = true;
    }
    EXPECT_TRUE(found);
    EXPECT_TRUE(svkt::set_system_info("config", ""));
    EXPECT_TRUE(svkt::set_system_info("version", ""));
    std::remove(native.c_str());
    std::remove(chrome.c_str());
}

// multi-threaded stress with concurrent snapshots and saves
TEST(Api, MultiThreadedStressWithConcurrentSnapshotsAndSaves) {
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
        ASSERT_TRUE(svkt::detail::take_snapshot(s));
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
                ASSERT_TRUE(svkt::detail::rec::decode(p + off, c.bytes.size() - off, c.owner_track, v));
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
        EXPECT_FALSE(dup);
        EXPECT_FALSE(torn);
        EXPECT_FALSE(order);
        if (snapshots % 3 == 0) {
            File f = save_and_load("stress.svkt");
            ++saves;
            EXPECT_TRUE(f.errors.empty());
            EXPECT_EQ(f.undefined_refs, 0);
            EXPECT_LE(f.max_events_message, proto::kEventsSplitSize + 65536 + 16);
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
            EXPECT_FALSE(overlap);
            for (const auto& z : f.zones)
                if (f.name_of(z) == "stress_inner") {
                    const Arg* a = f.arg(z.args, "a");
                    const Arg* b = f.arg(z.args, "b");
                    ASSERT_TRUE(a);
                    ASSERT_TRUE(b);
                    EXPECT_EQ(static_cast<int64_t>(b->u), static_cast<int64_t>(a->u) * 7 + 3);
                    break;
                }
        }
    }
    stop.store(true);
    for (auto& t : ts) t.join();
    SVKT_NOTE("snapshots: " << snapshots << ", saves: " << saves << ", records/snapshot avg: "
                            << (snapshots ? total_records / static_cast<uint64_t>(snapshots) : 0));
    svkt::Stats st = svkt::stats();
    EXPECT_GT(st.events_written, 0);
    EXPECT_GT(st.events_demoted, 0);  // the pool is small enough that demotion happened
    EXPECT_GE(snapshots, 2);
    SVKT_NOTE("written " << st.events_written << " demoted " << st.events_demoted << " discarded "
                         << st.events_discarded << " dropped_no_chunk " << st.events_dropped_no_chunk);
}

TEST(Api, Stats) {
    ensure_init();
    svkt::register_thread("stats-main");
    {
        SVKT_ZONE("stats_zone");  // (events_written > 0 below, also as the first test case in a process)
    }
    svkt::Stats st = svkt::stats();
    EXPECT_GT(st.chunks_total, 0);
    EXPECT_LE(st.chunks_free, st.chunks_total);
    EXPECT_GE(st.threads, 1);
    EXPECT_GT(st.events_written, 0);
    EXPECT_EQ(st.events_dropped_reentrant, 0);
    EXPECT_FALSE(st.client_connected);
    EXPECT_EQ(st.port, 0);
    EXPECT_GT(svkt::ns_per_tick(), 0);
    uint64_t a = svkt::now_ticks();
    uint64_t b = svkt::now_ticks();
    EXPECT_GE(b, a);
    std::set<uint64_t> ids;
    for (int i = 0; i < 1000; ++i) ids.insert(svkt::new_flow_id());
    EXPECT_EQ(ids.size(), 1000);
}

// shutdown and re-init keep data; events while inactive are ignored
TEST(Api, ShutdownAndReInitKeepDataEventsWhileInactiveAreIgnored) {
    ensure_init();
    {
        SVKT_ZONE("before_shutdown");
    }
    svkt::shutdown();
    EXPECT_FALSE(svkt::is_active());
    {
        SVKT_ZONE("while_inactive");
    }
    File f = save_and_load("after_shutdown.svkt");
    check_clean(f);
    EXPECT_EQ(zones_named(f, "before_shutdown").size(), 1);
    EXPECT_TRUE(zones_named(f, "while_inactive").empty());
    ASSERT_TRUE(svkt::init(test_config()));
    EXPECT_TRUE(svkt::is_active());
    {
        SVKT_ZONE("after_reinit");
    }
    File g = save_and_load("after_reinit.svkt");
    EXPECT_EQ(zones_named(g, "after_reinit").size(), 1);
}
