// Compiled with SVKT_ENABLED=0 (tests/client/CMakeLists.txt): no macro evaluates anything.
#include <svkt/next.hpp>

#include <string>

void next_disabled_tu(int (*eval)(int)) {
    int only_traced = 7;  // used only in macro arguments: must not warn as unused
    {
        SVKTX_ZONE("nx_off").args("k", eval(1), "t", only_traced).name([&] { return std::to_string(eval(2)); });
        SVKTX_ZONE("nx_off_detail", svkt::Level::Detail).flow_end(static_cast<uint64_t>(eval(3)));
        SVKTX_FUNCTION().arg("k", eval(4));
        SVKTX_INSTANT("nx_off_inst", svkt::Severity::Error).args("k", eval(5));
        if (only_traced > 1000) SVKTX_INSTANT("nx_off_if").arg("k", eval(6));
        else SVKTX_INSTANT("nx_off_else");
    }
}
