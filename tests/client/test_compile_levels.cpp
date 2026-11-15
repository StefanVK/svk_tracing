// Compile-time checks for SVKT_MIN_COMPILE_LEVEL (this TU is built with SVKT_MIN_COMPILE_LEVEL=2).
#include <svkt/svkt.hpp>

#include <type_traits>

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
