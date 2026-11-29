// Drives the C scenario (test_c_api.c, compiled as C) and decodes the file it saved.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core.hpp"
#include "json_check.hpp"
#include "test_common.hpp"

#include <filesystem>
#include <string>

extern "C" int svkt_c_scenario_init(void);
extern "C" int svkt_c_scenario(const char* save_path, const char* json_path, uint64_t* out_fiber_track,
                               uint64_t* out_flow);

using namespace svkt_test;
namespace proto = svkt::proto;

TEST_CASE("C API: init, locations, zones with args/flows, events, fibers, save/export") {
    REQUIRE(svkt_c_scenario_init() == 1);
    {
        // svkt_c_scenario_init() passed an older, smaller svkt_config with garbage behind it: the fields it
        // declares are taken, the ones appended since get their defaults.
        const svkt::detail::Global* g = svkt::detail::G();
        REQUIRE(g);
        const svkt::Config d;
        CHECK(g->cfg.process_name == "svkt_c_test");
        CHECK(g->max_threads == 16);
        CHECK(g->max_fibers == 64);
        CHECK_FALSE(g->cfg.enable_server);
        CHECK(g->cfg.metrics_interval_ms == d.metrics_interval_ms);
        CHECK(g->cfg.metrics_important_ms == d.metrics_important_ms);
        CHECK(g->cfg.discovery_multicast == d.discovery_multicast);
        CHECK(g->cfg.max_consumers == d.max_consumers);
    }
    const std::string path = temp_path("c_api.svkt");
    const std::string json_path = temp_path("c_api.json");
    uint64_t fiber_track = 0, flow = 0;
    REQUIRE(svkt_c_scenario(path.c_str(), json_path.c_str(), &fiber_track, &flow) == 1);

    File f = load(path);
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(f.undefined_refs == 0);
    CHECK(f.hello.process == "svkt_c_test");
    REQUIRE(!f.system_info.empty());
    CHECK(f.system_info.back() == std::pair<std::string, std::string>("c_version", "1.0"));

    const Zone* z = nullptr;
    size_t inner_thread = 0, inner_fiber = 0;
    const uint64_t main_track = [&] {
        for (const auto& kv : f.tracks)
            if (kv.second.name == "c main") return kv.first;
        return uint64_t(0);
    }();
    REQUIRE(main_track != 0);
    for (const auto& x : f.zones) {
        const std::string n = f.name_of(x);
        if (n == "c_zone") z = &x;
        if (n == "c_inner") {
            if (x.track == main_track) ++inner_thread;
            if (x.track == fiber_track) ++inner_fiber;
        }
    }
    REQUIRE(z);
    CHECK(inner_thread == 1);
    CHECK(inner_fiber == 1);
    CHECK(z->level == 1);
    CHECK(z->depth == 0);
    CHECK(f.locs.at(z->loc).color == 0x112233);
    REQUIRE(f.arg(z->args, "i64"));
    CHECK(static_cast<int64_t>(f.arg(z->args, "i64")->u) == -5);
    CHECK(f.arg(z->args, "u64")->u == ~0ull);
    CHECK(f.arg(z->args, "f64")->f == 2.5);
    CHECK(f.arg(z->args, "flag")->u == 1);
    CHECK(f.arg(z->args, "str")->s == "hello");
    CHECK(f.arg(z->args, "nts")->s == "full");
    REQUIRE(z->flows.size() == 1);
    CHECK(z->flows[0].phase == 1);
    CHECK(z->flows[0].id == flow);

    size_t dyn = 0;
    for (const auto& x : f.zones) dyn += f.name_of(x) == "c_dynamic_name";
    CHECK(dyn == 1);

    size_t inst = 0, inst_args = 0;
    for (const auto& i : f.instants)
        if (f.name_of(i) == "c_instant") {
            ++inst;
            CHECK(i.level == 2);
            if (f.arg(i.args, "count")) {
                ++inst_args;
                CHECK(f.arg(i.args, "count")->u == 3);
                REQUIRE(i.flows.size() == 1);
                CHECK(i.flows[0].phase == 2);
            }
        }
    CHECK(inst == 2);
    CHECK(inst_args == 1);

    size_t plots = 0, named = 0;
    for (const auto& c : f.counters) {
        if (f.name_of(c) == "c_plot") {
            ++plots;
            CHECK(c.value == 1.25);
        }
        if (f.name_of(c) == "c_plot_named") {
            ++named;
            CHECK(c.value == 7.0);
        }
    }
    CHECK(plots == 1);
    CHECK(named == 1);
    bool msg = false;
    for (const auto& m : f.messages)
        if (m.text == "c message text") {
            msg = true;
            CHECK(m.level == 3);
            CHECK(m.color == 0xFF0000);
        }
    CHECK(msg);

    // severities
    int warn = 0, err_inst = 0, err_msg = 0, sev_zone = 0;
    for (const auto& i : f.instants) {
        if (f.name_of(i) != "c_warn") continue;
        CHECK(i.level == 3);
        if (i.severity == 1) {
            ++warn;
            CHECK(i.args.empty());
        }
        if (i.severity == 2) {
            ++err_inst;
            REQUIRE(f.arg(i.args, "code"));
            CHECK(f.arg(i.args, "code")->u == 4);
        }
    }
    for (const auto& m : f.messages) {
        if (m.text == "c error text") err_msg += m.severity == 2 && m.level == 3;
        if (m.text == "c message text") CHECK(m.severity == 0);
    }
    for (const auto& x : f.zones) {
        if (f.name_of(x) == "c_sev_zone") sev_zone += x.severity == 1 && x.level == 1;
        else CHECK(x.severity == 0);
    }
    for (const auto& i : f.instants)
        if (f.name_of(i) == "c_instant") CHECK(i.severity == 0);
    CHECK(warn == 1);
    CHECK(err_inst == 1);
    CHECK(err_msg == 1);
    CHECK(sev_zone == 1);

    size_t frames = 0;
    for (const auto& fr : f.frames) frames += f.loc_name(fr.loc) == "c_camera";
    CHECK(frames == 1);
    bool flow_end = false;
    for (const auto& fl : f.flows) flow_end = flow_end || (fl.id == flow && fl.phase == 3 && fl.track == main_track);
    CHECK(flow_end);

    // fiber: own track, explicit fiber zone, slice on the main thread, renamed, ended
    REQUIRE(f.tracks.count(fiber_track));
    CHECK(f.tracks.at(fiber_track).kind == static_cast<uint8_t>(proto::TrackKind::Fiber));
    CHECK(f.tracks.at(fiber_track).name == "c fiber renamed");
    size_t fz = 0;
    for (const auto& x : f.zones) fz += (x.track == fiber_track && f.name_of(x) == "c_fiber_zone");
    CHECK(fz == 1);
    bool slice = false;
    for (const auto& s : f.slices) slice = slice || (s.fiber == fiber_track && s.track == main_track);
    CHECK(slice);
    CHECK(f.track_end.count(fiber_track) == 1);

    // Chrome JSON parses
    std::vector<uint8_t> jb = read_file(json_path);
    std::string text(jb.begin(), jb.end());
    json::Value v;
    std::string err;
    CHECK_MESSAGE(json::parse(text, v, err), err);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(json_path, ec);
}
