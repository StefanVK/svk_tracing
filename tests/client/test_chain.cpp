// Tests of the chainable macros (options, chained calls, payload sizes): record -> save() -> decode.
// test_chain_disabled.cpp (SVKT_ENABLED=0) and test_chain_levels.cpp (SVKT_MIN_COMPILE_LEVEL=2) are linked in.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_common.hpp"

#include <svkt/svkt.hpp>

#include <string>
#include <string_view>
#include <vector>

using namespace svkt_test;
namespace proto = svkt::proto;

namespace {

void ensure_init() {
    static bool done = [] {
        svkt::Config c = test_config();
        c.process_name = "svkt_chain_test";
        c.tiers = {{16ull << 20, svkt::Level::Detail}};
        c.max_threads = 16;
        c.max_fibers = 16;
        return svkt::init(c);
    }();
    REQUIRE(done);
}

std::vector<const Zone*> zones_named(const File& f, const std::string& name) {
    std::vector<const Zone*> v;
    for (const auto& z : f.zones)
        if (f.name_of(z) == name) v.push_back(&z);
    return v;
}
std::vector<const Instant*> instants_named(const File& f, const std::string& name) {
    std::vector<const Instant*> v;
    for (const auto& i : f.instants)
        if (f.name_of(i) == name) v.push_back(&i);
    return v;
}
const Zone& one_zone(const File& f, const char* name) {
    auto v = zones_named(f, name);
    REQUIRE(v.size() == 1);
    return *v[0];
}

void check_clean(const File& f) {
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(f.undefined_refs == 0);
}

enum class Mode : int8_t { A = -3 };

void next_named_function() { SVKT_FUNCTION(); }
void next_detail_function() { SVKT_FUNCTION(svkt::Level::Detail); }

int g_evaluated = 0;
int count_eval(int v) {
    ++g_evaluated;
    return v;
}

}  // namespace

// Sizes: a zone without payload is the bare ZoneState; a chained zone has room for exactly its items.
using svkt::detail::ZoneN;
using Head = svkt::detail::ZoneHead<true>;
using Chain0 = svkt::detail::Builder<svkt::detail::chain::Root>;
static_assert(sizeof(ZoneN<0, false>) == sizeof(svkt::detail::ZoneState));
static_assert(sizeof(ZoneN<0, false>) == 32);
static_assert(std::is_same_v<decltype(Head{}->*Chain0{}), ZoneN<0, false>>);
// ("camera", int) = 3 + 6 + 8, ("image_id", uint64) = 3 + 8 + 8: 36 bytes + 4 (len, flags) + 32
static_assert(std::is_same_v<decltype(Head{}->*Chain0{}.args("camera", 1, "image_id", uint64_t{2})), ZoneN<36>>);
static_assert(sizeof(ZoneN<36>) == 72);
// a runtime string draws the call's budget (256): 3 + 5 + 2 + 256
static_assert(
    std::is_same_v<decltype(Head{}->*Chain0{}.args("model", std::declval<const std::string&>())), ZoneN<266>>);
// a string literal value is exact: 3 + 7 + 2 + 2
static_assert(std::is_same_v<decltype(Head{}->*Chain0{}.args("verdict", "ok")), ZoneN<14>>);
// flows are 10 bytes each, a literal runtime name 3 + length; .severity() adds no bytes but needs the flags
static_assert(std::is_same_v<decltype(Head{}->*Chain0{}.flow_end(1).name("abc")), ZoneN<16>>);
static_assert(std::is_same_v<decltype(Head{}->*Chain0{}.severity(svkt::Severity::Error)), ZoneN<0, true>>);
static_assert(sizeof(ZoneN<0, true>) == 40);
// A chain may use the whole kMaxPayloadBytes (one byte more is a compile error: static_assert in Builder)
static_assert(std::is_same_v<
              decltype(Head{}->*Chain0{}.name<svkt::detail::kMaxPayloadBytes - 3>(std::declval<const std::string&>())),
              ZoneN<svkt::detail::kMaxPayloadBytes>>);

TEST_CASE("chain: plain zones, options, function zones, depth") {
    ensure_init();
    {
        SVKT_ZONE("nx_outer");
        {
            SVKT_ZONE("nx_detail", svkt::Level::Detail);
            SVKT_ZONE("nx_colored", svkt::Color{0x123456}, svkt::Level::Critical);  // any order
        }
        next_named_function();
        next_detail_function();
    }
    File f = save_and_load("next_basic.svkt");
    check_clean(f);
    const Zone& outer = one_zone(f, "nx_outer");
    const Zone& detail = one_zone(f, "nx_detail");
    const Zone& colored = one_zone(f, "nx_colored");
    CHECK(outer.depth == 0);
    CHECK(detail.depth == 1);
    CHECK(colored.depth == 2);
    CHECK(outer.level == 1);
    CHECK(detail.level == 0);
    CHECK(colored.level == 3);
    CHECK(f.locs.at(colored.loc).color == 0x123456);
    CHECK(outer.args.empty());
    CHECK((outer.flags & (proto::flags::HasArgs | proto::flags::Truncated)) == 0);
    int fn = 0;
    for (const auto& z : f.zones) {
        const std::string n = f.name_of(z);
        if (n.find("next_named_function") != std::string::npos) {
            ++fn;
            CHECK(z.level == 1);
        }
        if (n.find("next_detail_function") != std::string::npos) {
            ++fn;
            CHECK(z.level == 0);
        }
    }
    CHECK(fn == 2);
}

TEST_CASE("chain: chained args, runtime names, flows and severity") {
    ensure_init();
    const uint64_t fid = svkt::new_flow_id();
    std::string dyn = "nx_dynamic_";
    dyn += "42";
    const std::string s = "std::string";
    char buf[16] = "char buffer";
    {
        SVKT_ZONE("nx_args").args("i", -5, "u", uint64_t{1} << 60, "d", 2.5, "b", false, "enum", Mode::A);
    }
    {
        SVKT_ZONE("nx_strings")
            .args("lit", "literal", "str", s, "sv", std::string_view("view"), "cs",
                  static_cast<const char*>("c-string"), "buf", buf);
    }
    {
        SVKT_ZONE("nx_static").name(dyn).arg("k", 1).flow_begin(fid);
        dyn.assign("OVERWRITTEN");  // the name was copied at begin
    }
    {
        SVKT_ZONE("nx_flows").flow_step(fid).flow_end(fid).severity(svkt::Severity::Warning);
    }
    {
        int calls = 0;
        SVKT_ZONE("nx_lazy").name([&] {
            ++calls;
            return std::string("nx_lazy_name");
        });
        CHECK(calls == 1);
    }
    File f = save_and_load("next_args.svkt");
    check_clean(f);
    const Zone& a = one_zone(f, "nx_args");
    CHECK((a.flags & proto::flags::Truncated) == 0);
    CHECK(static_cast<int64_t>(f.arg(a.args, "i")->u) == -5);
    CHECK(f.arg(a.args, "u")->u == (uint64_t{1} << 60));
    CHECK(f.arg(a.args, "d")->f == 2.5);
    CHECK(f.arg(a.args, "b")->type == 4);
    CHECK(static_cast<int64_t>(f.arg(a.args, "enum")->u) == -3);
    const Zone& st = one_zone(f, "nx_strings");
    CHECK((st.flags & proto::flags::Truncated) == 0);
    CHECK(f.arg(st.args, "lit")->s == "literal");
    CHECK(f.arg(st.args, "str")->s == "std::string");
    CHECK(f.arg(st.args, "sv")->s == "view");
    CHECK(f.arg(st.args, "cs")->s == "c-string");
    CHECK(f.arg(st.args, "buf")->s == "char buffer");
    const Zone& dz = one_zone(f, "nx_dynamic_42");
    CHECK(f.arg(dz.args, "k")->u == 1);
    REQUIRE(dz.flows.size() == 1);
    CHECK(dz.flows[0].phase == 1);
    CHECK(dz.flows[0].id == fid);
    CHECK(zones_named(f, "OVERWRITTEN").empty());
    const Zone& fl = one_zone(f, "nx_flows");
    REQUIRE(fl.flows.size() == 2);
    CHECK(fl.flows[1].phase == 3);
    CHECK(fl.severity == 1);
    CHECK(fl.level == 1);  // severity does not change the level
    CHECK(zones_named(f, "nx_lazy_name").size() == 1);
}

TEST_CASE("chain: a long runtime string is cut at the call's budget and never pushes out later items") {
    ensure_init();
    std::string longval;
    for (int i = 0; i < 300; ++i) longval += "\xC3\xA9";  // 600 bytes
    const uint64_t fid = svkt::new_flow_id();
    {
        SVKT_ZONE("nx_long").args("path", longval, "n", 5).flow_end(fid);
    }
    {
        SVKT_ZONE("nx_long_big").args<1024>("path", longval, "n", 6);
    }
    {
        SVKT_ZONE("nx_two_runtime").args("a", longval, "b", std::string("second"), "n", 7);
    }
    File f = save_and_load("next_long.svkt");
    check_clean(f);
    const Zone& z = one_zone(f, "nx_long");
    CHECK((z.flags & proto::flags::Truncated) != 0);
    const Arg* p = f.arg(z.args, "path");
    REQUIRE(p);
    CHECK(p->s.size() % 2 == 0);  // cut on a code-point boundary
    CHECK(p->s.size() == 256);    // the budget is for the string's bytes (key and length are exact-size)
    REQUIRE(f.arg(z.args, "n"));
    CHECK(f.arg(z.args, "n")->u == 5);  // the number after the string is kept
    REQUIRE(z.flows.size() == 1);       // and so is the flow of the next call
    CHECK(z.flows[0].id == fid);

    const Zone& big = one_zone(f, "nx_long_big");
    CHECK((big.flags & proto::flags::Truncated) == 0);
    CHECK(f.arg(big.args, "path")->s == longval);
    CHECK(f.arg(big.args, "n")->u == 6);

    // Two runtime strings of one call share its budget in order: the first takes it all.
    const Zone& two = one_zone(f, "nx_two_runtime");
    CHECK((two.flags & proto::flags::Truncated) != 0);
    CHECK(f.arg(two.args, "n")->u == 7);
    CHECK(f.arg(two.args, "a")->s.size() == 256);
    const Arg* b = f.arg(two.args, "b");
    CHECK((b == nullptr || b->s.empty()));  // its key may fit, its bytes do not
}

TEST_CASE("chain: SVKT_ZONE_NAMED takes args later and truncates at its fixed buffer") {
    ensure_init();
    std::string longval(300, 'x');
    {
        SVKT_ZONE_NAMED(z, "nx_var");
        uint64_t bytes = 0;
        for (int i = 0; i < 10; ++i) bytes += static_cast<uint64_t>(i);
        z.arg("bytes", bytes);
        z.args("s", std::string("late")).flow_end(svkt::new_flow_id());
    }
    {
        SVKT_ZONE_NAMED(z, "nx_var_full", svkt::Level::Important);
        z.arg("long", longval).arg("n", 1);  // the string takes everything; n is dropped
    }
    File f = save_and_load("next_var.svkt");
    check_clean(f);
    const Zone& z = one_zone(f, "nx_var");
    CHECK(f.arg(z.args, "bytes")->u == 45);
    CHECK(f.arg(z.args, "s")->s == "late");
    CHECK(z.flows.size() == 1);
    const Zone& full = one_zone(f, "nx_var_full");
    CHECK(full.level == 2);
    CHECK((full.flags & proto::flags::Truncated) != 0);
    CHECK(f.arg(full.args, "long")->s.size() < longval.size());
}

TEST_CASE("chain: instants, severity default level, chained args, if / else binding") {
    ensure_init();
    SVKT_INSTANT("nx_inst");
    SVKT_INSTANT("nx_inst_args").args("camera", 3, "model", std::string("m7"));
    SVKT_INSTANT("nx_warn", svkt::Severity::Warning);
    SVKT_INSTANT("nx_err_detail", svkt::Severity::Error, svkt::Level::Detail).arg("rc", -2);
    SVKT_INSTANT("nx_static_name").name(std::string("nx_inst_dyn"));
    SVKT_INSTANT("nx_sev_chained").severity(svkt::Severity::Error);  // a runtime severity keeps the level
    SVKT_INSTANT("nx_long_key").arg("a_key_that_is_much_longer_than_usual_but_still_a_literal", 1);
    static const char padded_key[32] = "padded";  // an array longer than its text
    SVKT_INSTANT("nx_padded").arg(padded_key, 2).arg("lit", "value");
    int branch = 0;
    for (int c = 0; c < 2; ++c) {
        if (c) SVKT_INSTANT("nx_if").arg("c", c);
        else SVKT_INSTANT("nx_else").arg("c", c);
        if (c) SVKT_INSTANT("nx_if2");
        else ++branch;
    }
    CHECK(branch == 1);
    File f = save_and_load("next_inst.svkt");
    check_clean(f);
    REQUIRE(instants_named(f, "nx_inst").size() == 1);
    const Instant ia = *instants_named(f, "nx_inst_args").at(0);
    CHECK(f.arg(ia.args, "camera")->u == 3);
    CHECK(f.arg(ia.args, "model")->s == "m7");
    const Instant w = *instants_named(f, "nx_warn").at(0);
    CHECK(w.severity == 1);
    CHECK(w.level == 3);  // warning: Critical by default
    const Instant e = *instants_named(f, "nx_err_detail").at(0);
    CHECK(e.severity == 2);
    CHECK(e.level == 0);  // an explicit level wins
    CHECK(static_cast<int64_t>(f.arg(e.args, "rc")->u) == -2);
    CHECK(instants_named(f, "nx_inst_dyn").size() == 1);
    const Instant sc = *instants_named(f, "nx_sev_chained").at(0);
    CHECK(sc.severity == 2);
    CHECK(sc.level == 1);
    CHECK(
        f.arg(instants_named(f, "nx_long_key").at(0)->args, "a_key_that_is_much_longer_than_usual_but_still_a_literal")
            ->u == 1);
    const Instant pk = *instants_named(f, "nx_padded").at(0);
    REQUIRE(f.arg(pk.args, "padded"));
    CHECK(f.arg(pk.args, "padded")->u == 2);
    CHECK(f.arg(pk.args, "lit")->s == "value");
    CHECK((pk.flags & proto::flags::Truncated) == 0);
    CHECK(instants_named(f, "nx_if").size() == 1);
    CHECK(instants_named(f, "nx_else").size() == 1);
    CHECK(instants_named(f, "nx_if2").size() == 1);
    // __FUNCTION__ in the if-init-statement is the enclosing function (doctest's test function)
    CHECK(f.str(f.locs.at(w.loc).function).find("DOCTEST_ANON_FUNC") != std::string::npos);
}

TEST_CASE("chain: a zone filtered at run time records nothing and does not call an invocable name") {
    ensure_init();
    svkt::set_min_level(svkt::Level::Important);
    int calls = 0;
    {
        SVKT_ZONE("nx_filtered").name([&] {
            ++calls;
            return std::string("x");
        });
        SVKT_ZONE("nx_filtered_args").args("k", 1);
        SVKT_INSTANT("nx_filtered_inst").arg("k", 1);
    }
    svkt::set_min_level(svkt::Level::Detail);
    CHECK(calls == 0);
    File f = save_and_load("next_filtered.svkt");
    check_clean(f);
    CHECK(zones_named(f, "nx_filtered").empty());
    CHECK(zones_named(f, "nx_filtered_args").empty());
    CHECK(instants_named(f, "nx_filtered_inst").empty());
}

TEST_CASE("chain: options with |, warn / error, messages, plots, named flow points, async zones") {
    ensure_init();
    const uint64_t fid = svkt::new_flow_id();
    {
        SVKT_ZONE("nx_or", svkt::Level::Important | svkt::Color{0x00AB12});
    }
    SVKT_WARN("nx_warn2").arg("camera", 2);
    SVKT_ERROR("nx_err2", svkt::Level::Normal).args("rc", -1, "what", std::string("timeout"));
    SVKT_MESSAGE(svkt::Level::Important, "nx_msg plain 100%");  // one text argument: no format parsing
    SVKT_MESSAGE(svkt::Severity::Warning, std::string("nx_msg warning"));
    SVKT_MESSAGEF(svkt::Level::Detail | svkt::Severity::Error, "nx_msg %s %d", "error", 7);
    SVKT_MESSAGEF(svkt::Level::Normal, "nx_msg f %d", 3);
    SVKT_PLOT("nx_plot", 1.5);
    SVKT_PLOT("nx_plot_group", 2).name(std::string("nx_plot_dyn"));
    SVKT_PLOT("nx_plot_detail", 3, svkt::Level::Detail);
    SVKT_FLOW_BEGIN(fid);
    SVKT_FLOW_STEP(fid, "nx_hop");
    if (fid != 0) SVKT_FLOW_END(fid, "nx_run");  // a single statement in an unbraced if
    svkt::AsyncZone az;
    SVKT_ASYNC_BEGIN(az, "nx_Commands").name(std::string("nx_LoadRecipe")).arg("id", 7).flow_end(fid);
    CHECK(az.active());
    az.arg("late", 1);
    az.end();
    File f = save_and_load("chain_more.svkt");
    check_clean(f);
    const Zone& orz = one_zone(f, "nx_or");
    CHECK(orz.level == 2);
    CHECK(f.locs.at(orz.loc).color == 0x00AB12);
    const Instant w = *instants_named(f, "nx_warn2").at(0);
    CHECK(w.severity == 1);
    CHECK(w.level == 3);
    CHECK(f.arg(w.args, "camera")->u == 2);
    const Instant e = *instants_named(f, "nx_err2").at(0);
    CHECK(e.severity == 2);
    CHECK(e.level == 1);
    CHECK(f.arg(e.args, "what")->s == "timeout");
    int msgs = 0;
    for (const auto& m : f.messages) {
        if (m.text == "nx_msg plain 100%") {
            ++msgs;
            CHECK(m.level == 2);
            CHECK(m.severity == 0);
        } else if (m.text == "nx_msg warning") {
            ++msgs;
            CHECK(m.level == 3);
            CHECK(m.severity == 1);
        } else if (m.text == "nx_msg error 7") {
            ++msgs;
            CHECK(m.level == 0);
            CHECK(m.severity == 2);
        } else if (m.text == "nx_msg f 3") {
            ++msgs;
            CHECK(m.level == 1);
        }
    }
    CHECK(msgs == 4);
    int plots = 0;
    for (const auto& c : f.counters) {
        const std::string n = f.name_of(c);
        if (n == "nx_plot") plots += (c.value == 1.5);
        if (n == "nx_plot_dyn") plots += (c.value == 2.0);
        if (n == "nx_plot_detail") plots += (c.value == 3.0 && c.level == 0);
    }
    CHECK(plots == 3);
    int named_points = 0;
    for (const auto& fl : f.flows) {
        if (fl.id != fid) continue;
        if (fl.phase == 1) CHECK(fl.name_id == 0);
        if (fl.phase == 2) named_points += (f.str(fl.name_id) == "nx_hop");
        if (fl.phase == 3) named_points += (f.str(fl.name_id) == "nx_run");
    }
    CHECK(named_points == 2);
    const Zone& a = one_zone(f, "nx_LoadRecipe");
    CHECK(f.tracks.at(a.track).kind == 3);  // async
    CHECK(f.arg(a.args, "id")->u == 7);
    CHECK(f.arg(a.args, "late")->u == 1);
    REQUIRE(a.flows.size() == 1);
    CHECK(a.flows[0].phase == 3);
}

TEST_CASE("chain: braced runtime names; statement macros as the body of an unbraced if without else") {
    ensure_init();
    const char* zone_name = "nx_braced_zone";
    const std::string inst_name = "nx_braced_instant_xyz";
    {
        SVKT_ZONE("nx_braced_site").name({zone_name});  // a braced list: the non-template name(std::string_view)
        SVKT_ZONE_NAMED(z, "nx_braced_named_site");
        z.name({"nx_braced_named"});
    }
    SVKT_INSTANT("nx_braced_inst_site").name({inst_name.data(), inst_name.size() - 4});
    svkt::AsyncZone az;
    SVKT_ASYNC_BEGIN(az, "nx_braced_group").name({zone_name, 9});  // "nx_braced"
    az.end();
    // No -Wdangling-else (g++ / clang) here: the macros are range-for statements, not if / else.
    const bool yes = !inst_name.empty();
    if (yes) SVKT_INSTANT("nx_unbraced_inst").arg("k", 1);
    if (yes) SVKT_WARN("nx_unbraced_warn");
    if (yes) SVKT_PLOT("nx_unbraced_plot", 4);
    if (yes) SVKT_ASYNC_BEGIN(az, "nx_unbraced_group");
    az.end();
    File f = save_and_load("chain_braced.svkt");
    check_clean(f);
    CHECK(zones_named(f, "nx_braced_zone").size() == 1);
    CHECK(zones_named(f, "nx_braced_named").size() == 1);
    CHECK(instants_named(f, "nx_braced_instant").size() == 1);
    CHECK(zones_named(f, "nx_braced").size() == 1);
    CHECK(instants_named(f, "nx_unbraced_inst").size() == 1);
    CHECK(instants_named(f, "nx_unbraced_warn").size() == 1);
    CHECK(zones_named(f, "nx_unbraced_group").size() == 1);
    int plots = 0;
    for (const auto& c : f.counters) plots += (f.name_of(c) == "nx_unbraced_plot");
    CHECK(plots == 1);
}

// test_chain_levels.cpp / test_chain_disabled.cpp
void chain_levels_tu(int (*eval)(int));
void chain_disabled_tu(int (*eval)(int));

TEST_CASE("chain: stripped levels and SVKT_ENABLED=0") {
    ensure_init();
    g_evaluated = 0;
    // SVKT_MIN_COMPILE_LEVEL=2: a stripped instant does not evaluate its chained args, a stripped zone does
    chain_levels_tu(&count_eval);
    CHECK(g_evaluated == 1);
    g_evaluated = 0;
    chain_disabled_tu(&count_eval);
    CHECK(g_evaluated == 0);  // SVKT_ENABLED=0: nothing is evaluated
    File f = save_and_load("next_levels.svkt");
    check_clean(f);
    CHECK(zones_named(f, "nx_lv_normal").empty());
    CHECK(zones_named(f, "nx_lv_important").size() == 1);
    CHECK(instants_named(f, "nx_lv_inst_normal").empty());
    CHECK(instants_named(f, "nx_lv_warn").size() == 1);  // Critical by default: never stripped
    CHECK(zones_named(f, "nx_off").empty());
}
