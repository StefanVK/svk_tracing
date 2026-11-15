// quickstart: the SVKT instrumentation API in one file (the README's C++ example).
//
//   svkt_example_quickstart [--seconds N] [--port P] [--bind ADDR] [--save FILE] [--no-discovery] [--no-server]
//
// While it runs, open svkt_viewer (it discovers the process) or `svkt capture 127.0.0.1:<port> -o run.svkt`.
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace {

struct Task {
    uint32_t frame;
    uint64_t flow;  // svkt flow id travelling with the work item
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<Task> g_queue;
bool g_done = false;

void spin_us(int us) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < end) {
    }
}

void camera(int seconds) {
    svkt::set_thread_name("camera");
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (uint32_t frame = 0; std::chrono::steady_clock::now() < t_end && !example::stop_flag(); ++frame) {
        SVKT_FRAME("camera0");                               // frame boundary on the "camera0" frame set
        SVKT_ZONE_NAMED(z, "acquire");                       // zone bound to a variable: args, flows, rename
        const uint64_t fid = svkt::new_flow_id();
        z.arg("frame", frame).arg("exposure_us", 800.0).flow_begin(fid);  // arrow starts here
        {
            SVKT_ZONE_L("sensor readout", svkt::Level::Detail);  // Detail: kept only in the short-term tier
            spin_us(300);
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_queue.push_back({frame, fid});
            SVKT_PLOT("queue depth", static_cast<double>(g_queue.size()));  // counter track
        }
        g_cv.notify_one();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_done = true;
    }
    g_cv.notify_all();
}

void worker(int index) {
    svkt::set_thread_name("worker " + std::to_string(index));
    for (;;) {
        Task t;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_done || !g_queue.empty(); });
            if (g_queue.empty()) return;
            t = g_queue.front();
            g_queue.pop_front();
        }
        SVKT_ZONE_NAMED(z, "process frame");
        z.flow_end(t.flow).arg("frame", t.frame).arg("worker", index);  // arrow ends here (any thread/process)
        {
            SVKT_ZONE("detect");                           // static zone: ~20-35 ns, no lock, no allocation
            spin_us(1500 + static_cast<int>(t.frame % 7) * 200);
        }
        const std::string stage = t.frame % 2 ? "classify/odd" : "classify/even";
        {
            SVKT_ZONE_DYN(stage);                          // runtime-named zone
            spin_us(400);
        }
        if (t.frame % 50 == 0) SVKT_MESSAGEF(svkt::Level::Important, "frame %u: checkpoint", t.frame);
        if (t.frame % 97 == 0) SVKT_INSTANT_ARGS("defect found", "frame", t.frame, "score", 0.93);
    }
}

// A unit of work that is suspended and resumed on different threads (e.g. a coroutine or a callback chain):
// its own fiber track keeps depth and zones correct wherever it runs.
void fiber_demo() {
    svkt::Fiber conn("connection 1");
    for (int step = 0; step < 3; ++step) {
        std::thread([&conn, step] {
            svkt::set_thread_name("io " + std::to_string(step));
            SVKT_FIBER_ZONE(conn, "request step");         // recorded on conn's track, not the thread's
            spin_us(200);
        }).join();
    }
}

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    o.seconds = 3;
    if (!example::parse(argc, argv, o)) return 0;
    example::install_ctrl_c();

    svkt::Config cfg = example::make_config(o, "quickstart");
    cfg.tiers = {                                  // one shared pool: 32 + 16 + 8 MiB
        {32ull << 20, svkt::Level::Detail},        // tier 0: the most recent data, every level
        {16ull << 20, svkt::Level::Normal},        // tier 1: older data, Normal and above
        {8ull << 20, svkt::Level::Important}};     // tier 2: oldest data, Important and above
    if (!svkt::init(cfg)) return 1;
    example::print_startup("quickstart");

    std::thread cam(camera, o.seconds > 0 ? static_cast<int>(o.seconds) : 3);
    std::thread w1(worker, 1), w2(worker, 2);
    fiber_demo();
    cam.join();
    w1.join();
    w2.join();

    example::print_stats();
    example::save_and_report(o.save);              // svkt::save("x.svkt") or svkt::export_chrome_json("x.json")
    svkt::shutdown();
    return 0;
}
