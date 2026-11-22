// Compiled with SVKT_MIN_COMPILE_LEVEL=2 (tests/client/CMakeLists.txt): Detail and Normal sites are stripped.
#include <svkt/svkt.hpp>

#include <string>
#include <type_traits>

void chain_levels_tu(int (*eval)(int)) {
    svkt::AsyncZone az;
    svkt::Fiber fib("levels_fiber");
    {
        SVKT_ZONE("nx_lv_normal").args("k", eval(1));  // stripped zone: the chained args ARE evaluated (1)
        SVKT_ZONE("nx_lv_important", svkt::Level::Important).args("k", 2);
        SVKT_INSTANT("nx_lv_inst_normal").arg("k", eval(3));  // stripped instant: not evaluated
        SVKT_WARN("nx_lv_warn").arg("k", 4);                  // Critical by default: never stripped
        SVKT_MESSAGE(svkt::Level::Normal, std::to_string(eval(5)));
        SVKT_MESSAGEF(svkt::Level::Detail | svkt::Severity::Error, "%d", eval(6));
        SVKT_PLOT("nx_lv_plot", eval(7)).name(std::to_string(eval(8)));
        SVKT_FLOW_STEP(static_cast<uint64_t>(eval(9)), "hop");
        SVKT_ASYNC_BEGIN(az, "nx_lv_group").name(std::to_string(eval(10))).arg("k", eval(11));
        SVKT_FIBER_ZONE(eval(12) ? fib : fib, "nx_lv_fz");  // the fiber of a stripped zone is not evaluated
        if (!az.active()) SVKT_INSTANT("nx_lv_unbraced").arg("k", eval(13));  // stripped, no warning
        SVKT_ZONE_NAMED(v, "nx_lv_var");
        static_assert(std::is_same_v<decltype(v), svkt::detail::NullZone>);
        v.arg("k", 5);
    }
}
