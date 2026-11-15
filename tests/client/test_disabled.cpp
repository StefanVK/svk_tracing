// Compile-time check: with SVKT_ENABLED=0 every macro compiles to nothing (this TU is built
// with SVKT_ENABLED=0).
#include <svkt/svkt.hpp>

#include <string>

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
    SVKT_PLOT("p", 1.0);
    SVKT_PLOT_DYN(dyn, 2);
    SVKT_MESSAGE(svkt::Level::Normal, "m");
    SVKT_MESSAGEF(svkt::Level::Normal, "m %d", 1);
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
