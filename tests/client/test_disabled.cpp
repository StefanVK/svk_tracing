// With SVKT_ENABLED=0 every macro compiles to nothing (this TU is built with SVKT_ENABLED=0):
// - svkt_disabled_probe: every macro, option and chained call still compiles;
// - "unused locals": locals used only in tracing macros (also only in chained calls and invocable names)
//   must not trigger unused-variable warnings (C4189 / -Wunused-variable). The warning-clean build is the
//   check.
// - "evaluate nothing": no macro evaluates an argument or a chained call (side-effect counter); calls on a
//   named zone variable are ordinary calls on a NullZone.
// - macro_patterns.inc: chaining, co_await / co_yield and side effects in arguments, fiber zones;
//   constexpr functions may use the macros.
#include "svkt_gtest.hpp"

#include <svkt/svkt.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

#include "macro_patterns.inc"

static_assert(!SVKT_ENABLED, "test TU must be compiled with SVKT_ENABLED=0");

int svkt_disabled_probe() {
    svkt::Fiber f("x");
    svkt::AsyncZone az;
    std::string dyn = "d";
    SVKT_ZONE("a");
    SVKT_ZONE("b", svkt::Level::Detail);
    SVKT_ZONE("c", svkt::Level::Normal, svkt::Color{0xFF0000});
    SVKT_ZONE("c2", svkt::Color{0xFF0000} | svkt::Level::Important);
    SVKT_FUNCTION();
    SVKT_FUNCTION(svkt::Level::Detail).arg("k", 1);
    SVKT_ZONE("").name(dyn);
    SVKT_ZONE("args").args("k", 1, "s", dyn).name([&] { return dyn; }).flow_begin(2).flow_step(2).flow_end(2);
    SVKT_ZONE("big").args<1024>("k", dyn).name<64>(dyn).severity(svkt::Severity::Error);
    SVKT_ZONE_NAMED(z, "n");
    static_assert(std::is_same_v<decltype(z), svkt::detail::NullZone>);
    z.arg("k", 1).name("q").flow_begin(2).flow_step(2).flow_end(2).severity(svkt::Severity::Warning);
    SVKT_ZONE_NAMED(z2, "n2", svkt::Level::Detail);
    z2.name(dyn).args("k", "v");
    SVKT_INSTANT("i");
    SVKT_INSTANT("il", svkt::Level::Detail | svkt::Severity::Warning).args("k", 2).name(dyn).flow_end(3);
    SVKT_WARN("w");
    SVKT_WARN("wl", svkt::Level::Detail).args("k", 3);
    SVKT_ERROR("e");
    SVKT_ERROR("el", svkt::Level::Detail).arg("k", 4).severity(svkt::Severity::Warning);
    SVKT_PLOT("p", 1.0);
    SVKT_PLOT("", 2, svkt::Level::Detail).name(dyn);
    SVKT_MESSAGE(svkt::Level::Normal, "m");
    SVKT_MESSAGEF(svkt::Level::Normal, "m %d", 1);
    SVKT_MESSAGE(svkt::Level::Normal | svkt::Severity::Warning, "m");
    SVKT_MESSAGEF(svkt::Level::Normal | svkt::Severity::Error, "m %d", 1);
    SVKT_MESSAGE(svkt::Severity::Warning, dyn);
    SVKT_MESSAGEF(svkt::Severity::Error, "m %d", 1);
    SVKT_FRAME("f");
    SVKT_FLOW_BEGIN(1);
    SVKT_FLOW_STEP(1);
    SVKT_FLOW_END(1);
    SVKT_FLOW_BEGIN(1, "post");
    SVKT_FLOW_STEP(1, "hop");
    SVKT_FLOW_END(1, "run");
    SVKT_FIBER_ZONE(f, "fz");
    SVKT_FIBER_ZONE(f, "fz2", svkt::Level::Detail).arg("k", 1);
    SVKT_FIBER_ZONE_NAMED(fz, f, "fzn");
    fz.arg("k", 1);
    SVKT_ASYNC_BEGIN(az, "group").name(dyn).arg("k", 1);
    SVKT_ASYNC_BEGIN(az, "group", svkt::Level::Detail).name([&] { return dyn; });
    svkt::set_thread_name("t");  // a plain function: not compiled out
    return (z.active() || az.active()) ? 1 : 0;
}

namespace {

int g_disabled_evals = 0;
// [[maybe_unused]]: referenced only in the discarded macro arguments (clang
// -Wunneeded-internal-declaration otherwise).
[[maybe_unused]] std::string_view disabled_counted_name() {
    ++g_disabled_evals;
    return "counted";
}
int disabled_counted_value() {
    ++g_disabled_evals;
    return 7;
}
[[maybe_unused]] svkt::Fiber& disabled_counted_fiber(svkt::Fiber& f) {
    ++g_disabled_evals;
    return f;
}
[[maybe_unused]] svkt::AsyncZone& disabled_counted_async(svkt::AsyncZone& a) {
    ++g_disabled_evals;
    return a;
}

}  // namespace

// SVKT_ENABLED=0: locals used only in tracing macros are used (warning-clean build)
TEST(Disabled, SVKTENABLED0LocalsUsedOnlyInTracingMacrosAreUsedWarningCleanBuild) {
    // Scalars and pointers (no non-trivial constructor that would hide C4189 / -Wunused-variable).
    volatile int seed = 3;
    const double fps = seed * 0.5;
    const uint64_t fid = static_cast<uint64_t>(seed) + 1;
    const char* nm = seed ? "a" : "b";  // runtime names
    const std::string_view nm_sv = seed ? "c" : "d";
    const char* lazy_nm = seed ? "g" : "h";  // used only in an invocable name
    const int frame = seed;
    const int chained = seed + 1;              // used only in a chained call of a zone
    static constexpr char kName[] = "static";  // static names and options must be constant expressions
    constexpr svkt::Level lvl = svkt::Level::Detail;
    constexpr uint32_t color = 0x00FF00;
    const bool flag = seed > 1;
    const svkt::Severity sev = seed ? svkt::Severity::Warning : svkt::Severity::Error;  // run-time severity
    svkt::Fiber fib("fib");
    svkt::Fiber& fib_ref = fib;
    svkt::AsyncZone az_storage;
    svkt::AsyncZone* az = &az_storage;
    SVKT_ZONE(kName);
    SVKT_ZONE(kName, lvl);
    SVKT_ZONE(kName, lvl, svkt::Color{color});
    SVKT_FUNCTION(lvl);
    SVKT_ZONE("").name(nm);
    SVKT_ZONE("", lvl).name(nm_sv).severity(sev);
    SVKT_ZONE(kName).name([&] { return lazy_nm; });
    SVKT_ZONE(kName).args("frame", frame, "flag", flag).arg("chained", chained);
    SVKT_ZONE_NAMED(z, kName);
    SVKT_ZONE_NAMED(zl, kName, lvl);
    SVKT_INSTANT(kName);
    SVKT_INSTANT(kName, lvl);
    SVKT_INSTANT(kName).args("fps", fps);
    SVKT_WARN(kName).args("fps", fps);
    SVKT_ERROR(kName, lvl).args("frame", frame);
    SVKT_INSTANT(kName).severity(sev);
    SVKT_MESSAGE(lvl | svkt::Severity::Warning, nm_sv);
    SVKT_MESSAGEF(svkt::Severity::Error, "%d", frame);
    SVKT_PLOT(kName, fps);
    SVKT_PLOT(kName, frame).name(nm_sv);
    SVKT_MESSAGE(lvl, nm_sv);
    SVKT_MESSAGEF(lvl, "%d", frame);
    SVKT_FRAME(kName);
    SVKT_FLOW_BEGIN(fid);
    SVKT_FLOW_STEP(fid, "hop");
    SVKT_FLOW_END(fid);
    SVKT_FIBER_ZONE(fib_ref, kName);
    SVKT_FIBER_ZONE_NAMED(fz, fib_ref, kName);
    SVKT_ASYNC_BEGIN(*az, kName);
    EXPECT_FALSE(z.active());
    EXPECT_FALSE(zl.active());
    EXPECT_FALSE(fz.active());
}

// SVKT_ENABLED=0: macros and their chained calls evaluate none of their arguments
TEST(Disabled, SVKTENABLED0MacrosAndTheirChainedCallsEvaluateNoneOfTheirArguments) {
    g_disabled_evals = 0;
    svkt::Fiber fib("fib");
    svkt::AsyncZone az;
    for (int i = 0; i < 3; ++i) {
        SVKT_ZONE("").name(disabled_counted_name());
        SVKT_ZONE("", svkt::Level::Critical).name(disabled_counted_name()).arg("k", disabled_counted_value());
        SVKT_ZONE("lazy").name([] { return disabled_counted_name(); });
        SVKT_ZONE("args").args("k", disabled_counted_value(), "s", disabled_counted_name());
        SVKT_ZONE("flows").flow_begin(static_cast<uint64_t>(disabled_counted_value()));
        SVKT_FUNCTION(svkt::Level::Critical).arg("k", disabled_counted_value());
        SVKT_INSTANT("ia").args("k", disabled_counted_value()).name(disabled_counted_name());
        SVKT_WARN("wa").args("k", disabled_counted_value());
        SVKT_ERROR("ea", svkt::Level::Critical).args("k", disabled_counted_value());
        SVKT_MESSAGE(svkt::Severity::Warning, disabled_counted_name());
        SVKT_MESSAGEF(svkt::Severity::Error, "%d", disabled_counted_value());
        SVKT_MESSAGE(svkt::Level::Critical | svkt::Severity::Error, disabled_counted_name());
        SVKT_PLOT("p", disabled_counted_value());
        SVKT_PLOT("", disabled_counted_value()).name(disabled_counted_name());
        SVKT_MESSAGE(svkt::Level::Critical, disabled_counted_name());
        SVKT_MESSAGEF(svkt::Level::Critical, "%d", disabled_counted_value());
        SVKT_FLOW_BEGIN(static_cast<uint64_t>(disabled_counted_value()));
        SVKT_FLOW_STEP(static_cast<uint64_t>(disabled_counted_value()));
        SVKT_FLOW_END(static_cast<uint64_t>(disabled_counted_value()));
        SVKT_FLOW_BEGIN(static_cast<uint64_t>(disabled_counted_value()), "post");
        SVKT_FLOW_STEP(static_cast<uint64_t>(disabled_counted_value()), "hop");
        SVKT_FLOW_END(static_cast<uint64_t>(disabled_counted_value()), "run");
        SVKT_FIBER_ZONE(disabled_counted_fiber(fib), "fz").arg("k", disabled_counted_value());
        SVKT_FIBER_ZONE_NAMED(fzn, disabled_counted_fiber(fib), "fzn");
        SVKT_ASYNC_BEGIN(disabled_counted_async(az), "group")
            .name(disabled_counted_name())
            .arg("k", disabled_counted_value());
        // statement macros stay single statements in an unbraced if / else
        if (i == 1) SVKT_PLOT("p_if", disabled_counted_value());
        else SVKT_MESSAGEF(svkt::Level::Normal, "%d", disabled_counted_value());
        if (i == 1) SVKT_INSTANT("i_if").arg("k", disabled_counted_value());
        else SVKT_ASYNC_BEGIN(az, "else_group").name(disabled_counted_name());
    }
    EXPECT_EQ(g_disabled_evals, 0);
    EXPECT_FALSE(az.active());
    EXPECT_EQ(disabled_counted_value(), 7);  // the counter itself works
    EXPECT_EQ(g_disabled_evals, 1);
}

// SVKT_ENABLED=0: calls on a named zone are ordinary calls on a NullZone
TEST(Disabled, SVKTENABLED0CallsOnANamedZoneAreOrdinaryCallsOnANullZone) {
    g_disabled_evals = 0;
    {
        SVKT_ZONE_NAMED(z, "named");
        z.arg("k", disabled_counted_value());            // an ordinary call: its argument is evaluated
        z.name([] { return disabled_counted_name(); });  // an invocable name is never called
        EXPECT_FALSE(z.active());
    }
    EXPECT_EQ(g_disabled_evals, 1);
}

// The disabled macros are usable in a constexpr function (nothing is evaluated).
constexpr int disabled_constexpr(int v) {
    SVKT_ZONE("constexpr");
    SVKT_ZONE("constexpr_chain").name("dyn").arg("v", v);
    SVKT_ZONE_NAMED(z, "constexpr_named");
    z.arg("v", v);
    SVKT_INSTANT("constexpr_instant").arg("v", v);
    SVKT_PLOT("constexpr_plot", v + 1);
    SVKT_MESSAGEF(svkt::Level::Normal, "%d", v);
    SVKT_FLOW_STEP(static_cast<uint64_t>(v), "hop");
    return v;
}
static_assert(disabled_constexpr(2) == 2);

// SVKT_ENABLED=0: macro patterns compile and evaluate nothing
TEST(Disabled, SVKTENABLED0MacroPatternsCompileAndEvaluateNothing) {
    patterns::run_and_check(patterns::Build::Disabled, false);
}
