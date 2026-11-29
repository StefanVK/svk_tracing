// Macro usage patterns that must compile without warnings in every mode. Included by
// test_macro_patterns.cpp (enabled), test_compile_levels.cpp (SVKT_MIN_COMPILE_LEVEL=2) and
// test_disabled.cpp (SVKT_ENABLED=0); the warning-clean build of the three TUs is the compile check.
// Every macro here has level Normal or Detail, so the including TU compiles all of them in, strips
// all of them, or disables all of them. Counters record which arguments were evaluated (svkt.hpp,
// "Argument evaluation"):
// - eager: the arguments of the statement macros (instants, also SVKT_WARN / SVKT_ERROR, messages,
//   plots, flows, SVKT_ASYNC_BEGIN) and their chained calls, the fiber of SVKT_FIBER_ZONE*, co_await /
//   co_yield in them: evaluated whenever the macro is compiled in (also when filtered at run time);
// - chain: the chained calls of SVKT_ZONE / SVKT_FUNCTION / SVKT_FIBER_ZONE: function arguments,
//   evaluated whenever SVKT_ENABLED, also when the level is stripped;
// - named: calls on a named zone variable (SVKT_ZONE_NAMED*): ordinary calls, evaluated in every build;
// - lazy: invocable runtime names (.name([&] { ... })): called only for an active zone.
// Stripped: eager and lazy stay 0. Disabled: eager, chain and lazy stay 0.
#include <coroutine>
#include <cstdint>
#include <string>
#include <string_view>

namespace {
namespace patterns {

enum class Build { Enabled, Stripped, Disabled };

struct Counts {
    int eager = 0;
    int chain = 0;
    int named = 0;
    int lazy = 0;
};
Counts g_counts;

// [[maybe_unused]]: with SVKT_ENABLED=0 or stripped levels some of these are referenced only in discarded
// statements, and clang reports such internal functions (-Wunneeded-internal-declaration; -Wunused-function
// if never named).
[[maybe_unused]] std::string lazy_name() {
    ++g_counts.lazy;
    return std::string("lazy");  // a temporary std::string: must live until it is encoded
}
[[maybe_unused]] std::string chain_name() {
    ++g_counts.chain;
    return std::string("chained");
}
[[maybe_unused]] int chain_value() {
    ++g_counts.chain;
    return 1;
}
[[maybe_unused]] int named_value() {
    ++g_counts.named;
    return 3;
}
[[maybe_unused]] svkt::Fiber& eager_fiber(svkt::Fiber& f) {
    ++g_counts.eager;
    return f;
}
[[maybe_unused]] svkt::AsyncZone& eager_async(svkt::AsyncZone& a) {
    ++g_counts.eager;
    return a;
}
[[maybe_unused]] int eager_value() {
    ++g_counts.eager;
    return 2;
}
[[maybe_unused]] std::string eager_name() {
    ++g_counts.eager;
    return std::string("eager");
}
[[maybe_unused]] svkt::Severity eager_severity() {
    ++g_counts.eager;
    return svkt::Severity::Error;
}

// Minimal coroutine that never suspends, and awaitables that count their results.
struct Eager {
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept {
        ++g_counts.eager;
        return 5;
    }
};
struct Chain {
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept {
        ++g_counts.chain;
        return 6;
    }
};
struct Task {
    struct promise_type {
        Task get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        Eager yield_value(int) noexcept { return {}; }  // co_yield evaluates to Eager::await_resume()
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

// co_await / co_yield inside macro arguments and chained calls: evaluated as their counter says;
// where they are skipped they still compile (the arguments are never placed in an unevaluated operand).
Task coro_probe() {
    svkt::AsyncZone az;
    SVKT_PLOT("awaited", co_await Eager{});
    SVKT_MESSAGEF(svkt::Level::Detail, "rows %d", co_await Eager{});
    SVKT_FLOW_BEGIN(static_cast<uint64_t>(co_await Eager{}));
    SVKT_INSTANT("awaited_args").args("v", co_await Eager{});
    SVKT_WARN("awaited_warn", svkt::Level::Detail).arg("v", co_await Eager{});
    SVKT_PLOT("yielded", co_yield 1);
    SVKT_ASYNC_BEGIN(az, "awaited_async").arg("v", co_await Eager{});
    {
        SVKT_ZONE("awaited_zone").args("v", co_await Chain{});
        SVKT_ZONE("awaited_name").name(co_await Chain{} > 0 ? "pos" : "neg");
    }
    co_return;
}
constexpr int kCoroEager = 7;
constexpr int kCoroChain = 2;

int probe(svkt::Fiber& fib, uint64_t fid) {
    const char* buf = "runtime";
    int frame_count = 0;
    int retries = 0;
    int assigned = 0;
    {
        // Calls chained onto the zone macros (API-R1); options in any order.
        SVKT_ZONE("chained_args").args("k", chain_value(), "s", chain_name()).flow_end(fid);
        SVKT_ZONE("chained_name").name(chain_name()).arg("k", 1);
        SVKT_ZONE("chained_detail", svkt::Level::Detail, svkt::Color{0x102030})
            .flow_step(fid)
            .arg("k", chain_value())
            .severity(svkt::Severity::Warning);
        SVKT_ZONE("lazy_zone").name([] { return lazy_name(); }).arg("k", 2);
        SVKT_FUNCTION(svkt::Level::Detail).args("k", chain_value());
        // A named zone: calls come later and are ordinary calls.
        SVKT_ZONE_NAMED(zn, "named_zone", svkt::Level::Detail);
        zn.arg("k", named_value()).severity(svkt::Severity::Warning).flow_begin(fid);
        zn.name([] { return lazy_name(); });
        zn.name(buf);
    }
    // Warnings and errors with an explicit (low) level; severities as options and as a chained call.
    SVKT_WARN("warn_detail", svkt::Level::Detail);
    SVKT_ERROR("error_normal", svkt::Level::Normal);
    SVKT_ERROR("error_args", svkt::Level::Detail).args("v", eager_value(), "s", "text");
    SVKT_INSTANT("inst_sev", svkt::Level::Detail).severity(eager_severity()).name(eager_name());
    SVKT_MESSAGE(svkt::Level::Normal | svkt::Severity::Warning, "warning text");
    SVKT_MESSAGEF(svkt::Level::Detail | svkt::Severity::Error, "%s %d", "error", eager_value());
    // Statement macros are single statements in an unbraced if / else.
    if (fid == 0) SVKT_WARN("unbraced_if", svkt::Level::Normal);
    else SVKT_ERROR("unbraced_else", svkt::Level::Detail).arg("v", eager_value());
    if (fid == 0) SVKT_FLOW_STEP(fid, "never");
    else SVKT_PLOT("unbraced_plot", eager_value()).name(eager_name());
    if (fid != 0) SVKT_FLOW_END(static_cast<uint64_t>(eager_value()), "run");
    else SVKT_MESSAGE(svkt::Level::Normal, "never");
    // A zone macro is a declaration: it needs braces in an if / loop (unbraced, it does not compile with
    // SVKT_ENABLED; svkt.hpp "A zone macro is a declaration").
    if (fid != 0) {
        SVKT_ZONE("braced_if").arg("k", chain_value());
    }
    for (int i = 0; i < 1; ++i) {
        SVKT_ZONE_NAMED(zl, "braced_loop", svkt::Level::Detail);
        zl.arg("i", i);
    }
    // Side effects in arguments (API-R4: no clang -Wunevaluated-expression with SVKT_ENABLED=0).
    SVKT_PLOT("frames", ++frame_count);
    SVKT_MESSAGEF(svkt::Level::Normal, "%d", retries++);
    SVKT_INSTANT("assigned").arg("v", assigned = 3);
    {
        // The fiber argument is evaluated only when the zone is compiled in (API-R2), the chain whenever
        // SVKT_ENABLED.
        SVKT_FIBER_ZONE(eager_fiber(fib), "fiber_zone").arg("k", chain_value());
        SVKT_FIBER_ZONE_NAMED(fzn, eager_fiber(fib), "fiber_zone_named", svkt::Level::Detail);
        fzn.arg("k", named_value());
    }
    {
        // SVKT_ASYNC_BEGIN: the AsyncZone and the chained calls are evaluated when compiled in, an invocable
        // name only for an active zone; the AsyncZone stays functional (end() is always callable).
        svkt::AsyncZone az;
        SVKT_ASYNC_BEGIN(eager_async(az), "async_group").name(eager_name()).arg("k", 1).flow_step(fid);
        az.end();
        SVKT_ASYNC_BEGIN(eager_async(az), "async_group", svkt::Level::Detail)
            .name([] { return lazy_name(); })
            .args("k", eager_value());
        az.end();
    }
    return frame_count + retries + assigned;  // 5 when compiled in, else 0
}
constexpr int kProbeEager = 14;
constexpr int kProbeChain = 7;
constexpr int kProbeNamed = 2;
constexpr int kProbeLazy = 3;
constexpr int kProbeSideEffects = 5;

// Runs both probes. zones_active (Build::Enabled only): the zones are active (library initialized, min
// level Detail), so every invocable name is called once.
void run_and_check(Build build, bool zones_active) {
    g_counts = {};
    svkt::Fiber fib("patterns");
    const int side_effects = probe(fib, 9);
    coro_probe();
    const bool compiled_in = build == Build::Enabled;
    EXPECT_EQ(side_effects, (compiled_in ? kProbeSideEffects : 0));
    EXPECT_EQ(g_counts.eager, (compiled_in ? kProbeEager + kCoroEager : 0));
    EXPECT_EQ(g_counts.chain, (build == Build::Disabled ? 0 : kProbeChain + kCoroChain));
    EXPECT_EQ(g_counts.named, kProbeNamed);
    EXPECT_EQ(g_counts.lazy, (compiled_in && zones_active ? kProbeLazy : 0));
}

}  // namespace patterns
}  // namespace
