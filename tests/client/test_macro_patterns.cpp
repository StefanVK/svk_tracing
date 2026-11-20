// Macro usage patterns (macro_patterns.inc) in the enabled build, with no level stripped. The same
// patterns are compiled stripped in test_compile_levels.cpp and disabled in test_disabled.cpp.
#include <doctest/doctest.h>

#include <svkt/svkt.hpp>

#include "macro_patterns.inc"

static_assert(SVKT_ENABLED && SVKT_MIN_COMPILE_LEVEL == 0, "test TU must compile every macro in");

TEST_CASE("macro patterns: enabled (chaining, braced names, co_await, side effects, fiber)") {
    const svkt::Level prev = svkt::min_level();
    svkt::set_min_level(svkt::Level::Detail);
    patterns::run_and_check(true, svkt::is_active());
    svkt::set_min_level(prev);
}
