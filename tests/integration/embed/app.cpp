// Built (not run) by the embedding check: a C++ program linking svkt::svkt with the application's own compile
// options (no /Zc:__cplusplus, no warning flags of SVKT's).
#include <svkt/svkt.hpp>

int main(int argc, char**) {
    if (argc > 99) {  // never taken by the check: only the link matters
        if (!svkt::init()) return 1;
        {
            SVKT_ZONE("embed");
        }
        svkt::shutdown();
    }
    return 0;
}
