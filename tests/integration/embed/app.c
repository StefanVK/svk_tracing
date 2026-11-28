/* Built (not run) by the embedding check: a C program linking svkt::svkt through the C API. */
#include <svkt/svkt_c.h>

int main(int argc, char** argv) {
    (void)argv;
    if (argc > 99) { /* never taken by the check: only the link matters */
        svkt_config cfg;
        svkt_config_init(&cfg);
        if (!svkt_init(&cfg)) return 1;
        svkt_shutdown();
    }
    return 0;
}
