// Macro usage patterns that must compile without warnings in every mode. Included by
// test_macro_patterns.cpp (enabled), test_compile_levels.cpp (SVKT_MIN_COMPILE_LEVEL=2) and
// test_disabled.cpp (SVKT_ENABLED=0); the warning-clean build of the three TUs is the compile check.
// Every macro here has level Normal or Detail, so the including TU compiles all of them in, strips
// all of them, or disables all of them. Counters record which arguments were evaluated:
// - eager: arguments evaluated whenever the macro is compiled in (fiber, plot value, message args and
//   severity, instant args (also of SVKT_WARN* / SVKT_ERROR*), flow id, co_await / co_yield in them);
// - lazy: runtime names / args of SVKT_ZONE_DYN* / SVKT_ZONE_NAMED_DYN / SVKT_ZONE_ARGS, evaluated
//   only for an active zone.
// Stripped and disabled: both stay 0.
#include <coroutine>
#include <cstdint>
#include <string>
#include <string_view>

namespace {
namespace patterns {

struct Counts {
    int eager = 0;
    int lazy = 0;
};
Counts g_counts;

// [[maybe_unused]]: with SVKT_ENABLED=0 these are referenced only in discarded statements, and clang
// reports such internal functions (-Wunneeded-internal-declaration; -Wunused-function if never named).
[[maybe_unused]] std::string lazy_name() {
    ++g_counts.lazy;
    return std::string("lazy");  // a temporary std::string: must live until name() has copied it
}
[[maybe_unused]] int lazy_value() {
    ++g_counts.lazy;
    return 1;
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
struct Lazy {
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept {
        ++g_counts.lazy;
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

// co_await / co_yield inside macro arguments: compiled in, they run; stripped or disabled, they are
// skipped (not a compile error: the arguments are never placed in an unevaluated operand).
Task coro_probe() {
    SVKT_PLOT("awaited", co_await Eager{});
    SVKT_MESSAGEF(svkt::Level::Detail, "rows %d", co_await Eager{});
    SVKT_FLOW_BEGIN(static_cast<uint64_t>(co_await Eager{}));
    SVKT_INSTANT_ARGS("awaited_args", "v", co_await Eager{});
    SVKT_WARN_ARGS_L("awaited_warn", svkt::Level::Detail, "v", co_await Eager{});
    SVKT_PLOT("yielded", co_yield 1);
    {
        SVKT_ZONE_ARGS("awaited_zone", "v", co_await Lazy{});
        SVKT_ZONE_NAMED_DYN(z, co_await Lazy{} > 0 ? "pos" : "neg");
    }
    co_return;
}
constexpr int kCoroEager = 6;
constexpr int kCoroLazy = 2;

int probe(svkt::Fiber& fib, uint64_t fid) {
    const char* buf = "braced";
    int frame_count = 0;
    int retries = 0;
    int assigned = 0;
    {
        // A member call chained onto the zone macros that end in the zone (API-R1).
        SVKT_ZONE_NAMED_DYN(zn, lazy_name()).flow_begin(fid);
        SVKT_ZONE_ARGS("chained_args", "k", lazy_value()).flow_end(fid);
        SVKT_ZONE_DYN(lazy_name()).arg("k", 1);
        SVKT_ZONE_DYN_L(lazy_name(), svkt::Level::Detail).flow_step(fid).arg("k", 2);
        SVKT_ZONE_NAMED(zs, "severity_zone");
        zs.severity(svkt::Severity::Warning).arg("k", 3);
    }
    // Warnings and errors with an explicit (low) level; the message severity is evaluated eagerly.
    SVKT_WARN_L("warn_detail", svkt::Level::Detail);
    SVKT_ERROR_L("error_normal", svkt::Level::Normal);
    SVKT_ERROR_ARGS_L("error_args", svkt::Level::Detail, "v", eager_value(), "s", "text");
    SVKT_MESSAGE_SEV(svkt::Level::Normal, svkt::Severity::Warning, "warning text");
    SVKT_MESSAGEF_SEV(svkt::Level::Detail, eager_severity(), "%s %d", "error", 1);
    if (fid == 0) SVKT_WARN_L("unbraced_if", svkt::Level::Normal);
    else SVKT_ERROR_L("unbraced_else", svkt::Level::Detail);
    {
        // Braced-list runtime names (API-R5).
        SVKT_ZONE_DYN({buf});
        SVKT_ZONE_NAMED_DYN(ze, {});
        ze.name({buf});
    }
    // Side effects in arguments (API-R4: no clang -Wunevaluated-expression with SVKT_ENABLED=0).
    SVKT_PLOT("frames", ++frame_count);
    SVKT_MESSAGEF(svkt::Level::Normal, "%d", retries++);
    SVKT_INSTANT_ARGS("assigned", "v", assigned = 3);
    {
        // The fiber argument is evaluated only when the zone is compiled in (API-R2).
        SVKT_FIBER_ZONE(eager_fiber(fib), "fiber_zone");
        SVKT_FIBER_ZONE_NAMED(fzn, eager_fiber(fib), "fiber_zone_named");
        fzn.arg("k", 1);
    }
    {
        // SVKT_ASYNC_BEGIN*: the AsyncZone is evaluated when compiled in, the name only for an active
        // zone; members can be chained; the AsyncZone stays functional (end() is always callable).
        svkt::AsyncZone az;
        SVKT_ASYNC_BEGIN(eager_async(az), "async_group", lazy_name()).arg("k", 1).flow_step(fid);
        az.end();
        SVKT_ASYNC_BEGIN_L(eager_async(az), "async_group", lazy_name(), svkt::Level::Detail).args("k", 2);
    }
    return frame_count + retries + assigned;  // 5 when compiled in, else 0
}
constexpr int kProbeEager = 6;
constexpr int kProbeLazy = 6;
constexpr int kProbeSideEffects = 5;

// Runs both probes. compiled_in: the including TU compiles the macros in (enabled build, levels
// not stripped). zones_active: the zones are active (library initialized, min level Detail), so
// every lazy argument runs once.
void run_and_check(bool compiled_in, bool zones_active) {
    g_counts = {};
    svkt::Fiber fib("patterns");
    const int side_effects = probe(fib, 9);
    coro_probe();
    if (compiled_in) {
        CHECK(side_effects == kProbeSideEffects);
        CHECK(g_counts.eager == kProbeEager + kCoroEager);
        CHECK(g_counts.lazy == (zones_active ? kProbeLazy + kCoroLazy : 0));
    } else {
        CHECK(side_effects == 0);
        CHECK(g_counts.eager == 0);
        CHECK(g_counts.lazy == 0);
    }
}

}  // namespace patterns
}  // namespace
