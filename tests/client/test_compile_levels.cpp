// Checks for SVKT_MIN_COMPILE_LEVEL (this TU is built with SVKT_MIN_COMPILE_LEVEL=2): stripped
// macros compile to NullZone / nothing; stripped statement macros (instants, messages, plots, flows,
// SVKT_ASYNC_BEGIN) evaluate none of their arguments or chained calls, a stripped SVKT_FIBER_ZONE* not its
// fiber, while the chained calls of a stripped zone ARE evaluated (function arguments); no unused-variable
// warning (the warning-clean build is the check). Zones filtered at run time evaluate their chained calls
// but do not call an invocable name. macro_patterns.inc: chaining, co_await / co_yield and side effects in
// arguments, fiber zones, all stripped here.
#include "svkt_gtest.hpp"

#include <svkt/svkt.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

#include "macro_patterns.inc"

static_assert(SVKT_MIN_COMPILE_LEVEL == 2, "test TU must be compiled with SVKT_MIN_COMPILE_LEVEL=2");

int svkt_compile_levels_probe() {
    int n = 0;
    ::svkt::Fiber fib("probe");
    {
        SVKT_ZONE_NAMED(stripped, "stripped");  // Normal < 2: compiled out
        static_assert(std::is_same_v<decltype(stripped), ::svkt::detail::NullZone>);
        stripped.arg("k", 1).flow_begin(1).name("x");
        SVKT_ZONE_NAMED(kept, "kept", ::svkt::Level::Important);
        static_assert(std::is_same_v<decltype(kept), ::svkt::detail::ZoneN<::svkt::detail::kNamedBytes>>);
        SVKT_FIBER_ZONE_NAMED(fstripped, fib, "fstripped", ::svkt::Level::Detail);
        static_assert(std::is_same_v<decltype(fstripped), ::svkt::detail::NullZone>);
        // (the zone's local is named after the line, so the checks must be on the same line)
        // clang-format off
        SVKT_ZONE("stripped_static"); static_assert(std::is_same_v<std::remove_cvref_t<decltype(SVKT_UNIQ_(svkt_zone_))>, ::svkt::detail::NullZone>);
        SVKT_ZONE("stripped_chain").args("k", 1); static_assert(std::is_same_v<std::remove_cvref_t<decltype(SVKT_UNIQ_(svkt_zone_))>, ::svkt::detail::NullZone>);
        SVKT_ZONE("kept_static", ::svkt::Level::Critical); static_assert(std::is_same_v<std::remove_cvref_t<decltype(SVKT_UNIQ_(svkt_zone_))>, ::svkt::detail::ZoneN<0>>);
        SVKT_FUNCTION(::svkt::Level::Important).arg("k", 1); static_assert(!std::is_same_v<std::remove_cvref_t<decltype(SVKT_UNIQ_(svkt_zone_))>, ::svkt::detail::NullZone>);
        // clang-format on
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
[[maybe_unused]] ::svkt::Fiber& level_counted_fiber(::svkt::Fiber& f) {
    ++g_level_evals;
    return f;
}
[[maybe_unused]] ::svkt::AsyncZone& level_counted_async(::svkt::AsyncZone& a) {
    ++g_level_evals;
    return a;
}

}  // namespace

// SVKT_MIN_COMPILE_LEVEL: stripped statement macros evaluate none of their arguments or chained calls
TEST(CompileLevels, SVKTMINCOMPILELEVELStrippedStatementMacrosEvaluateNoneOfTheirArgumentsOrChainedCalls) {
    g_level_evals = 0;
    ::svkt::Fiber fib("fib");
    ::svkt::AsyncZone az;
    for (int i = 0; i < 3; ++i) {
        SVKT_INSTANT("ia").args("k", level_counted_value()).name(level_counted_name());
        SVKT_INSTANT("id", ::svkt::Level::Detail).severity(::svkt::Severity::Error).arg("k", level_counted_value());
        SVKT_PLOT("p", level_counted_value());
        SVKT_PLOT("", level_counted_value()).name(level_counted_name());
        SVKT_MESSAGE(::svkt::Level::Normal, level_counted_name());
        SVKT_MESSAGEF(::svkt::Level::Detail, "%d", level_counted_value());
        SVKT_FLOW_BEGIN(static_cast<uint64_t>(level_counted_value()));
        SVKT_FLOW_STEP(static_cast<uint64_t>(level_counted_value()));
        SVKT_FLOW_END(static_cast<uint64_t>(level_counted_value()));
        SVKT_FLOW_BEGIN(static_cast<uint64_t>(level_counted_value()), "post");
        SVKT_FLOW_STEP(static_cast<uint64_t>(level_counted_value()), "hop");
        SVKT_FLOW_END(static_cast<uint64_t>(level_counted_value()), "run");
        SVKT_ASYNC_BEGIN(level_counted_async(az), "group").name(level_counted_name()).arg("k", level_counted_value());
        SVKT_ASYNC_BEGIN(az, "group", ::svkt::Level::Detail).name([] { return level_counted_name(); });
        // the fiber of a stripped fiber zone is not evaluated
        SVKT_FIBER_ZONE(level_counted_fiber(fib), "fz");
        SVKT_FIBER_ZONE_NAMED(fzn, level_counted_fiber(fib), "fzn", ::svkt::Level::Detail);
        // an invocable name of a stripped zone is never called
        SVKT_ZONE("lazy").name([] { return level_counted_name(); });
        // statement macros stay single statements in an unbraced if / else
        if (i == 1) SVKT_PLOT("p_if", level_counted_value());
        else SVKT_MESSAGEF(::svkt::Level::Normal, "%d", level_counted_value());
        if (i == 1) SVKT_INSTANT("i_if").arg("k", level_counted_value());
        else SVKT_ASYNC_BEGIN(az, "else_group").arg("k", level_counted_value());
    }
    EXPECT_EQ(g_level_evals, 0);
    EXPECT_FALSE(az.active());
    EXPECT_EQ(level_counted_value(), 7);  // the counter itself works
    EXPECT_EQ(g_level_evals, 1);
}

// SVKT_MIN_COMPILE_LEVEL: the chained calls of a stripped zone are evaluated, nothing is recorded
TEST(CompileLevels, SVKTMINCOMPILELEVELTheChainedCallsOfAStrippedZoneAreEvaluatedNothingIsRecorded) {
    g_level_evals = 0;
    ::svkt::Fiber fib("fib");
    {
        SVKT_ZONE("args").args("k", level_counted_value(), "s", level_counted_name());  // 2
        SVKT_ZONE("", ::svkt::Level::Detail).name(level_counted_name());                // 1
        SVKT_FUNCTION().flow_begin(static_cast<uint64_t>(level_counted_value()));       // 1
        SVKT_FIBER_ZONE(fib, "fz").arg("k", level_counted_value());                     // 1 (the fiber is not)
        SVKT_ZONE_NAMED(z, "named");
        z.arg("k", level_counted_value());  // calls on a named zone: ordinary calls (on a NullZone here), 1
        EXPECT_FALSE(z.active());
    }
    EXPECT_EQ(g_level_evals, 6);
}

// SVKT_MIN_COMPILE_LEVEL: warn / error macros are Critical by default (kept), an explicit level is stripped
TEST(CompileLevels, SVKTMINCOMPILELEVELWarnErrorMacrosAreCriticalByDefaultKeptAnExplicitLevelIsStripped) {
    g_level_evals = 0;
    SVKT_WARN("w_stripped", ::svkt::Level::Normal).args("k", level_counted_value());
    SVKT_ERROR("e_stripped", ::svkt::Level::Detail).args("k", level_counted_value());
    SVKT_INSTANT("i_stripped", ::svkt::Severity::Error | ::svkt::Level::Detail).arg("k", level_counted_value());
    SVKT_MESSAGE(::svkt::Level::Normal | ::svkt::Severity::Error, level_counted_name());
    SVKT_MESSAGEF(::svkt::Severity::Warning | ::svkt::Level::Detail, "%d", level_counted_value());
    SVKT_WARN("w_stripped_static", ::svkt::Level::Normal);
    EXPECT_EQ(g_level_evals, 0);
    SVKT_WARN("w_kept");
    SVKT_ERROR("e_kept");
    SVKT_WARN("w_kept_args").args("k", level_counted_value());                               // Critical: kept
    SVKT_ERROR("e_kept_args", ::svkt::Level::Important).args("k", level_counted_value());    // 2 >= 2: kept
    SVKT_INSTANT("i_kept_args", ::svkt::Severity::Warning).arg("k", level_counted_value());  // Critical: kept
    SVKT_MESSAGE(::svkt::Severity::Warning, level_counted_name());
    SVKT_MESSAGEF(::svkt::Severity::Error, "%d", level_counted_value());
    EXPECT_EQ(g_level_evals, 5);  // compiled-in arguments are evaluated (the runtime filter is applied inside)
}

// SVKT_MIN_COMPILE_LEVEL: locals used only in stripped macros are used (warning-clean build)
TEST(CompileLevels, SVKTMINCOMPILELEVELLocalsUsedOnlyInStrippedMacrosAreUsedWarningCleanBuild) {
    volatile int seed = 3;
    const double fps = seed * 0.5;
    const uint64_t fid = static_cast<uint64_t>(seed) + 1;
    const char* nm = seed ? "a" : "b";
    const std::string_view nm_sv = seed ? "c" : "d";
    const char* lazy_nm = seed ? "e" : "f";
    const int frame = seed;
    const bool flag = seed > 1;
    const ::svkt::Severity sev = seed ? ::svkt::Severity::Warning : ::svkt::Severity::Error;
    constexpr ::svkt::Level lvl = ::svkt::Level::Detail;
    ::svkt::Fiber fib("fib");
    ::svkt::Fiber& fib_ref = fib;
    ::svkt::AsyncZone az_storage;
    ::svkt::AsyncZone* az = &az_storage;
    SVKT_ZONE("").name(nm);
    SVKT_ZONE("", lvl).name(nm_sv);
    SVKT_ZONE("lazy").name([&] { return lazy_nm; });
    SVKT_ZONE("args").args("frame", frame, "flag", flag);
    SVKT_INSTANT("ia").args("fps", fps).severity(sev);
    SVKT_PLOT("p", fps);
    SVKT_FLOW_BEGIN(fid);
    SVKT_FLOW_END(fid, "run");
    SVKT_MESSAGEF(lvl, "%d", frame);
    SVKT_FIBER_ZONE(fib_ref, "fz");
    SVKT_ASYNC_BEGIN(*az, "group");
    EXPECT_EQ(seed, 3);
}

// zones filtered at run time evaluate their chained calls but do not call an invocable name
TEST(CompileLevels, ZonesFilteredAtRunTimeEvaluateTheirChainedCallsButDoNotCallAnInvocableName) {
    // Important / Critical survive SVKT_MIN_COMPILE_LEVEL=2; the runtime filter decides. Whether the library
    // was initialized by an earlier test does not matter: a zone that is not active (filtered, or before
    // init()) must not call the invocable, an active one calls it exactly once.
    const ::svkt::Level prev = ::svkt::min_level();
    ::svkt::set_min_level(::svkt::Level::Critical);
    g_level_evals = 0;
    {
        // (the zone's local is named after the line, so the checks must be on the same line)
        // clang-format off
        SVKT_ZONE("filtered", ::svkt::Level::Important).name([] { return level_counted_name(); }); const bool act = SVKT_UNIQ_(svkt_zone_).active();
        // clang-format on
        EXPECT_FALSE(act);
        EXPECT_EQ(g_level_evals, 0);
        SVKT_ZONE("filtered_args", ::svkt::Level::Important).arg("k", level_counted_value());
        EXPECT_EQ(g_level_evals, 1);  // a plain chained argument is evaluated anyway
        SVKT_ZONE_NAMED(z, "filtered_named", ::svkt::Level::Important);
        z.name([] { return level_counted_name(); });
        EXPECT_EQ(g_level_evals, 1);
    }
    ::svkt::set_min_level(::svkt::Level::Detail);
    g_level_evals = 0;
    {
        // clang-format off
        SVKT_ZONE("kept", ::svkt::Level::Critical).name([] { return level_counted_name(); }); const bool act = SVKT_UNIQ_(svkt_zone_).active();
        // clang-format on
        EXPECT_EQ(g_level_evals, (act ? 1 : 0));
        EXPECT_EQ(act, ::svkt::is_active());
    }
    ::svkt::set_min_level(prev);
}

// SVKT_MIN_COMPILE_LEVEL: macro patterns compile stripped and evaluate nothing but zone chains
TEST(CompileLevels, SVKTMINCOMPILELEVELMacroPatternsCompileStrippedAndEvaluateNothingButZoneChains) {
    patterns::run_and_check(patterns::Build::Stripped, false);
}
