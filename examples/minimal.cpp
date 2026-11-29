// minimal: the smallest program that records a trace (the README's first example, verbatim).
#include <svkt/svkt.hpp>
#include <chrono>
#include <thread>

int main() {
    svkt::init();  // start recording; a viewer on this machine can connect live
    {
        SVKT_ZONE("work");  // a zone: from here to the end of the scope
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    svkt::save("run.svkt");  // then: svkt_viewer --open run.svkt
}
