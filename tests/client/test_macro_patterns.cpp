// Macro usage patterns (macro_patterns.inc) in the enabled build, with no level stripped. The same
// patterns are compiled stripped in test_compile_levels.cpp and disabled in test_disabled.cpp.
#include "svkt_gtest.hpp"

#include <svkt/svkt.hpp>

#include "macro_patterns.inc"

static_assert(SVKT_ENABLED && SVKT_MIN_COMPILE_LEVEL == 0, "test TU must compile every macro in");

// macro patterns: enabled (chaining, co_await, side effects, fiber, evaluation rules)
TEST(MacroPatterns, EnabledChainingCoAwaitSideEffectsFiberEvaluationRules) {
    const svkt::Level prev = svkt::min_level();
    svkt::set_min_level(svkt::Level::Detail);
    patterns::run_and_check(patterns::Build::Enabled, svkt::is_active());
    svkt::set_min_level(prev);
}

// macro patterns: enabled, filtered at run time (arguments evaluated, invocable names not called)
TEST(MacroPatterns, EnabledFilteredAtRunTimeArgumentsEvaluatedInvocableNamesNotCalled) {
    const svkt::Level prev = svkt::min_level();
    svkt::set_min_level(svkt::Level::Critical);
    patterns::run_and_check(patterns::Build::Enabled, false);
    svkt::set_min_level(prev);
}
