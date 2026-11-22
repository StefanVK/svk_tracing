// Compiled with SVKT_MIN_COMPILE_LEVEL=2 (tests/client/CMakeLists.txt): Detail and Normal sites are stripped.
#include <svkt/next.hpp>

#include <type_traits>

void next_levels_tu(int (*eval)(int)) {
    {
        SVKTX_ZONE("nx_lv_normal").args("k", eval(1));  // stripped zone: the chained args ARE evaluated
        SVKTX_ZONE("nx_lv_important", svkt::Level::Important).args("k", 2);
        SVKTX_INSTANT("nx_lv_inst_normal").arg("k", eval(3));  // stripped instant: not evaluated
        SVKTX_INSTANT("nx_lv_warn", svkt::Severity::Warning).arg("k", 4);
        SVKTX_ZONE_VAR(v, "nx_lv_var");
        static_assert(std::is_same_v<decltype(v), svkt::x::NullZoneX>);
        v.arg("k", 5);
    }
}
