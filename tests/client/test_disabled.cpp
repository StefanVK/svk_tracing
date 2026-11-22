// With SVKT_ENABLED=0 every macro compiles to nothing (this TU is built with SVKT_ENABLED=0):
// - svkt_disabled_probe: every macro still compiles;
// - "unused locals": locals used only in tracing macros must not trigger unused-variable warnings
//   (C4189 / -Wunused-variable). The warning-clean build is the check.
// - "evaluate nothing": no macro evaluates an argument (side-effect counter).
// - macro_patterns.inc: chaining, braced names, co_await / co_yield and side effects in arguments,
//   fiber zones; constexpr functions may use the macros.
#include <doctest/doctest.h>

#include <svkt/svkt.hpp>

#include <cstdint>
#include <string>
#include <string_view>

#include "macro_patterns.inc"

int svkt_disabled_probe() {
    svkt::Fiber f("x");
    std::string dyn = "d";
    SVKT_ZONE("a");
    SVKT_ZONE_L("b", svkt::Level::Detail);
    SVKT_ZONE_C("c", svkt::Level::Normal, 0xFF0000);
    SVKT_FUNCTION();
    SVKT_ZONE_DYN(dyn);
    SVKT_ZONE_NAMED(z, "n");
    z.arg("k", 1).name("q").flow_begin(2).flow_step(2).flow_end(2);
    SVKT_ZONE_NAMED_DYN(z2, dyn);
    z2.arg("k", "v");
    SVKT_ZONE_ARGS("args", "k", 1);
    SVKT_INSTANT("i");
    SVKT_INSTANT_ARGS("ia", "k", 2);
    SVKT_WARN("w");
    SVKT_WARN_L("wl", svkt::Level::Detail);
    SVKT_WARN_ARGS("wa", "k", 3);
    SVKT_WARN_ARGS_L("wal", svkt::Level::Normal, "k", 4);
    SVKT_ERROR("e");
    SVKT_ERROR_L("el", svkt::Level::Detail);
    SVKT_ERROR_ARGS("ea", "k", 5);
    SVKT_ERROR_ARGS_L("eal", svkt::Level::Normal, "k", 6);
    SVKT_PLOT("p", 1.0);
    SVKT_PLOT_DYN(dyn, 2);
    SVKT_MESSAGE(svkt::Level::Normal, "m");
    SVKT_MESSAGEF(svkt::Level::Normal, "m %d", 1);
    SVKT_MESSAGE_SEV(svkt::Level::Normal, svkt::Severity::Warning, "m");
    SVKT_MESSAGEF_SEV(svkt::Level::Normal, svkt::Severity::Error, "m %d", 1);
    SVKT_WARN_MESSAGE("m");
    SVKT_WARN_MESSAGEF("m %d", 1);
    SVKT_ERROR_MESSAGE("m");
    SVKT_ERROR_MESSAGEF("m %d", 1);
    SVKT_FRAME("f");
    SVKT_FLOW_BEGIN(1);
    SVKT_FLOW_STEP(1);
    SVKT_FLOW_END(1);
    SVKT_THREAD_NAME("t");
    SVKT_FIBER_ZONE(f, "fz");
    SVKT_FIBER_ZONE_NAMED(fz, f, "fzn");
    fz.arg("k", 1);
    return z.active() ? 1 : 0;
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

}  // namespace

TEST_CASE("SVKT_ENABLED=0: locals used only in tracing macros are used (warning-clean build)") {
    // Scalars and pointers (no non-trivial constructor that would hide C4189 / -Wunused-variable).
    volatile int seed = 3;
    const double fps = seed * 0.5;
    const uint64_t fid = static_cast<uint64_t>(seed) + 1;
    const char* nm = seed ? "a" : "b";  // runtime names
    const std::string_view nm_sv = seed ? "c" : "d";
    const char* thread_nm = seed ? "e" : "f";
    const int frame = seed;
    constexpr const char* kName = "static";  // static names and levels must be constant expressions
    constexpr svkt::Level lvl = svkt::Level::Detail;
    constexpr uint32_t color = 0x00FF00;
    const bool flag = seed > 1;
    svkt::Fiber fib("fib");
    svkt::Fiber& fib_ref = fib;
    SVKT_ZONE(kName);
    SVKT_ZONE_L(kName, lvl);
    SVKT_ZONE_C(kName, lvl, color);
    SVKT_FUNCTION_L(lvl);
    SVKT_ZONE_DYN(nm);
    SVKT_ZONE_DYN_L(nm_sv, lvl);
    SVKT_ZONE_NAMED(z, kName);
    SVKT_ZONE_NAMED_L(zl, kName, lvl);
    SVKT_ZONE_NAMED_DYN(zd, nm_sv);
    SVKT_ZONE_ARGS(kName, "frame", frame, "flag", flag);
    SVKT_INSTANT(kName);
    SVKT_INSTANT_L(kName, lvl);
    SVKT_INSTANT_ARGS(kName, "fps", fps);
    const svkt::Severity sev = seed ? svkt::Severity::Warning : svkt::Severity::Error;
    SVKT_WARN_ARGS(kName, "fps", fps);
    SVKT_ERROR_ARGS_L(kName, lvl, "frame", frame);
    SVKT_MESSAGE_SEV(lvl, sev, nm_sv);
    SVKT_ERROR_MESSAGEF("%d", frame);
    SVKT_PLOT(kName, fps);
    SVKT_PLOT_DYN(nm_sv, frame);
    SVKT_MESSAGE(lvl, nm_sv);
    SVKT_MESSAGEF(lvl, "%d", frame);
    SVKT_FRAME(kName);
    SVKT_FLOW_BEGIN(fid);
    SVKT_FLOW_STEP(fid);
    SVKT_FLOW_END(fid);
    SVKT_THREAD_NAME(thread_nm);
    SVKT_FIBER_ZONE(fib_ref, kName);
    SVKT_FIBER_ZONE_NAMED(fz, fib_ref, kName);
    CHECK(!z.active());
    CHECK(!zl.active());
    CHECK(!zd.active());
    CHECK(!fz.active());
}

TEST_CASE("SVKT_ENABLED=0: macros evaluate none of their arguments") {
    g_disabled_evals = 0;
    svkt::Fiber fib("fib");
    for (int i = 0; i < 3; ++i) {
        SVKT_ZONE_DYN(disabled_counted_name());
        SVKT_ZONE_DYN_L(disabled_counted_name(), svkt::Level::Critical);
        SVKT_ZONE_NAMED_DYN(zd, disabled_counted_name());
        SVKT_ZONE_ARGS("args", "k", disabled_counted_value(), "s", disabled_counted_name());
        SVKT_INSTANT_ARGS("ia", "k", disabled_counted_value());
        SVKT_WARN_ARGS("wa", "k", disabled_counted_value());
        SVKT_ERROR_ARGS_L("ea", svkt::Level::Critical, "k", disabled_counted_value());
        SVKT_WARN_MESSAGE(disabled_counted_name());
        SVKT_ERROR_MESSAGEF("%d", disabled_counted_value());
        SVKT_MESSAGE_SEV(svkt::Level::Critical, svkt::Severity::Error, disabled_counted_name());
        SVKT_PLOT("p", disabled_counted_value());
        SVKT_PLOT_DYN(disabled_counted_name(), disabled_counted_value());
        SVKT_MESSAGE(svkt::Level::Critical, disabled_counted_name());
        SVKT_MESSAGEF(svkt::Level::Critical, "%d", disabled_counted_value());
        SVKT_FLOW_BEGIN(disabled_counted_value());
        SVKT_FLOW_STEP(disabled_counted_value());
        SVKT_FLOW_END(disabled_counted_value());
        SVKT_FLOW_BEGIN_N("post", disabled_counted_value());
        SVKT_FLOW_STEP_N("hop", disabled_counted_value());
        SVKT_FLOW_END_N("run", disabled_counted_value());
        SVKT_THREAD_NAME(disabled_counted_name().data());
        SVKT_FIBER_ZONE(fib, disabled_counted_name());
        // statement macros stay single statements in an unbraced if / else
        if (i == 1) SVKT_PLOT("p_if", disabled_counted_value());
        else SVKT_MESSAGEF(svkt::Level::Normal, "%d", disabled_counted_value());
    }
    CHECK(g_disabled_evals == 0);
    CHECK(disabled_counted_value() == 7);  // the counter itself works
    CHECK(g_disabled_evals == 1);
}

// The disabled macros are usable in a constexpr function (nothing is evaluated).
constexpr int disabled_constexpr(int v) {
    SVKT_ZONE("constexpr");
    SVKT_ZONE_NAMED_DYN(z, "constexpr_dyn").arg("v", v);
    SVKT_PLOT("constexpr_plot", v + 1);
    SVKT_MESSAGEF(svkt::Level::Normal, "%d", v);
    return v;
}
static_assert(disabled_constexpr(2) == 2);

TEST_CASE("SVKT_ENABLED=0: macro patterns compile and evaluate nothing") { patterns::run_and_check(false, false); }
