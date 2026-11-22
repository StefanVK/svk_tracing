// Checks for SVKT_MIN_COMPILE_LEVEL (this TU is built with SVKT_MIN_COMPILE_LEVEL=2): stripped
// macros compile to NullZone / nothing, evaluate none of their arguments (side-effect counter),
// and leave no unused-variable warning (the warning-clean build is the check); runtime-filtered
// dyn zones do not evaluate their name or args either. macro_patterns.inc: chaining, braced names,
// co_await / co_yield and side effects in arguments, fiber zones, all stripped here.
#include <doctest/doctest.h>

#include <svkt/svkt.hpp>

#include <cstdint>
#include <string_view>
#include <type_traits>

#include "macro_patterns.inc"

static_assert(SVKT_MIN_COMPILE_LEVEL == 2, "test TU must be compiled with SVKT_MIN_COMPILE_LEVEL=2");

int svkt_compile_levels_probe() {
    int n = 0;
    {
        SVKT_ZONE_NAMED(stripped, "stripped");  // Normal < 2: compiled out
        static_assert(std::is_same_v<decltype(stripped), ::svkt::detail::NullZone>);
        stripped.arg("k", 1).flow_begin(1).name("x");
        SVKT_ZONE_NAMED_L(kept, "kept", ::svkt::Level::Important);
        static_assert(std::is_same_v<decltype(kept), ::svkt::ZoneEx>);
        SVKT_ZONE("stripped_static");
        SVKT_ZONE_L("kept_static", ::svkt::Level::Critical);
        SVKT_INSTANT("stripped_instant");
        SVKT_MESSAGE(::svkt::Level::Detail, "stripped");
        SVKT_MESSAGEF(::svkt::Level::Critical, "kept %d", 1);
        ++n;
    }
    return n;
}

namespace {

int g_level_evals = 0;
std::string_view level_counted_name() {
    ++g_level_evals;
    return "counted";
}
int level_counted_value() {
    ++g_level_evals;
    return 7;
}

}  // namespace

TEST_CASE("SVKT_MIN_COMPILE_LEVEL: stripped macros evaluate none of their arguments") {
    g_level_evals = 0;
    for (int i = 0; i < 3; ++i) {
        SVKT_ZONE_DYN(level_counted_name());  // Normal < 2: stripped
        SVKT_ZONE_DYN_L(level_counted_name(), ::svkt::Level::Detail);
        SVKT_ZONE_NAMED_DYN(zd, level_counted_name());
        static_assert(std::is_same_v<decltype(zd), ::svkt::detail::NullZone>);
        SVKT_ZONE_ARGS("args", "k", level_counted_value(), "s", level_counted_name());
        SVKT_INSTANT_ARGS("ia", "k", level_counted_value());
        SVKT_PLOT("p", level_counted_value());
        SVKT_PLOT_DYN(level_counted_name(), level_counted_value());
        SVKT_MESSAGE(::svkt::Level::Normal, level_counted_name());
        SVKT_MESSAGEF(::svkt::Level::Detail, "%d", level_counted_value());
        SVKT_FLOW_BEGIN(level_counted_value());
        SVKT_FLOW_STEP(level_counted_value());
        SVKT_FLOW_END(level_counted_value());
        SVKT_FLOW_BEGIN_N("post", level_counted_value());
        SVKT_FLOW_STEP_N("hop", level_counted_value());
        SVKT_FLOW_END_N("run", level_counted_value());
        // statement macros stay single statements in an unbraced if / else
        if (i == 1) SVKT_PLOT("p_if", level_counted_value());
        else SVKT_MESSAGEF(::svkt::Level::Normal, "%d", level_counted_value());
    }
    CHECK(g_level_evals == 0);
    CHECK(level_counted_value() == 7);  // the counter itself works
    CHECK(g_level_evals == 1);
}

TEST_CASE("SVKT_MIN_COMPILE_LEVEL: warn / error macros are Critical by default (kept), an explicit level is stripped") {
    g_level_evals = 0;
    SVKT_WARN_ARGS_L("w_stripped", ::svkt::Level::Normal, "k", level_counted_value());
    SVKT_ERROR_ARGS_L("e_stripped", ::svkt::Level::Detail, "k", level_counted_value());
    SVKT_MESSAGE_SEV(::svkt::Level::Normal, ::svkt::Severity::Error, level_counted_name());
    SVKT_MESSAGEF_SEV(::svkt::Level::Detail, ::svkt::Severity::Warning, "%d", level_counted_value());
    SVKT_WARN_L("w_stripped_static", ::svkt::Level::Normal);
    CHECK(g_level_evals == 0);
    SVKT_WARN("w_kept");
    SVKT_ERROR("e_kept");
    SVKT_WARN_ARGS("w_kept_args", "k", level_counted_value());                     // Critical: kept
    SVKT_ERROR_ARGS_L("e_kept_args", ::svkt::Level::Important, "k", level_counted_value());  // 2 >= 2: kept
    SVKT_WARN_MESSAGE(level_counted_name());
    SVKT_ERROR_MESSAGEF("%d", level_counted_value());
    CHECK(g_level_evals == 4);  // compiled-in arguments are evaluated (the runtime filter is applied inside)
}

TEST_CASE("SVKT_MIN_COMPILE_LEVEL: locals used only in stripped macros are used (warning-clean build)") {
    volatile int seed = 3;
    const double fps = seed * 0.5;
    const uint64_t fid = static_cast<uint64_t>(seed) + 1;
    const char* nm = seed ? "a" : "b";
    const std::string_view nm_sv = seed ? "c" : "d";
    const int frame = seed;
    const bool flag = seed > 1;
    constexpr ::svkt::Level lvl = ::svkt::Level::Detail;
    SVKT_ZONE_DYN(nm);
    SVKT_ZONE_DYN_L(nm_sv, lvl);
    SVKT_ZONE_ARGS("args", "frame", frame, "flag", flag);
    SVKT_INSTANT_ARGS("ia", "fps", fps);
    SVKT_PLOT("p", fps);
    SVKT_FLOW_BEGIN(fid);
    SVKT_FLOW_END_N("run", fid);
    SVKT_MESSAGEF(lvl, "%d", frame);
    CHECK(seed == 3);
}

TEST_CASE("dyn zones filtered at run time do not evaluate their name") {
    // Important / Critical survive SVKT_MIN_COMPILE_LEVEL=2; the runtime filter decides. Whether the library
    // was initialized by an earlier test does not matter: a zone that is not active (filtered, or before
    // init()) must not evaluate the name, an active one evaluates it exactly once.
    const ::svkt::Level prev = ::svkt::min_level();
    ::svkt::set_min_level(::svkt::Level::Critical);
    g_level_evals = 0;
    {
        // (the zone's local is named after the line, so the checks must be on the same line)
        // clang-format off
        SVKT_ZONE_DYN_L(level_counted_name(), ::svkt::Level::Important); const bool act = SVKT_UNIQ_(svkt_zone_).active(); static_assert(std::is_same_v<decltype(SVKT_UNIQ_(svkt_zone_)), ::svkt::ZoneEx>);
        // clang-format on
        CHECK_FALSE(act);
        CHECK(g_level_evals == 0);
    }
    ::svkt::set_min_level(::svkt::Level::Detail);
    {
        // clang-format off
        SVKT_ZONE_DYN_L(level_counted_name(), ::svkt::Level::Critical); const bool act = SVKT_UNIQ_(svkt_zone_).active();
        // clang-format on
        CHECK(g_level_evals == (act ? 1 : 0));
        CHECK(act == ::svkt::is_active());
    }
    ::svkt::set_min_level(prev);
}

TEST_CASE("SVKT_MIN_COMPILE_LEVEL: macro patterns compile stripped and evaluate nothing") {
    patterns::run_and_check(false, false);
}
