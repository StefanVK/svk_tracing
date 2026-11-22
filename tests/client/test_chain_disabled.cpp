// Compiled with SVKT_ENABLED=0 (tests/client/CMakeLists.txt): no macro evaluates anything.
#include <svkt/svkt.hpp>

#include <string>

void chain_disabled_tu(int (*eval)(int)) {
    int only_traced = 7;  // used only in macro arguments: must not warn as unused
    svkt::AsyncZone az;
    svkt::Fiber fib("off_fiber");
    {
        SVKT_ZONE("nx_off").args("k", eval(1), "t", only_traced).name([&] { return std::to_string(eval(2)); });
        SVKT_ZONE("nx_off_detail", svkt::Level::Detail).flow_end(static_cast<uint64_t>(eval(3)));
        SVKT_FUNCTION().arg("k", eval(4));
        SVKT_INSTANT("nx_off_inst", svkt::Severity::Error).args("k", eval(5));
        if (only_traced > 1000) SVKT_INSTANT("nx_off_if").arg("k", eval(6));
        else SVKT_WARN("nx_off_else");
        SVKT_ERROR("nx_off_err").arg("k", eval(7));
        SVKT_MESSAGE(svkt::Level::Critical, std::to_string(eval(8)));
        SVKT_MESSAGEF(svkt::Severity::Warning, "%d", eval(9));
        SVKT_PLOT("nx_off_plot", eval(10)).name(std::to_string(eval(11)));
        SVKT_FLOW_BEGIN(static_cast<uint64_t>(eval(12)));
        SVKT_FLOW_END(static_cast<uint64_t>(eval(13)), "run");
        SVKT_ASYNC_BEGIN(az, "nx_off_group").name(std::to_string(eval(14))).arg("k", eval(15));
        SVKT_FIBER_ZONE(fib, "nx_off_fz").arg("k", eval(16));
        SVKT_ZONE_NAMED(z, "nx_off_named", svkt::Level::Important);
        z.arg("k", only_traced);  // calls on a named zone are ordinary calls (a NullZone here)
        SVKT_FRAME("nx_off_frame");
        if (only_traced > 0) SVKT_INSTANT("nx_off_unbraced").arg("k", eval(17));  // no -Wdangling-else
        if (only_traced > 0) SVKT_PLOT("nx_off_unbraced_plot", eval(18));
        const char* buf = "x";
        SVKT_ZONE("nx_off_braced").name({buf});
    }
}
