// cv_pipeline: a simulated industrial computer-vision application instrumented with SVKT.
//
//   camera threads (fixed frame rates)  --queue-->  processing pool  --queue-->  output thread
//
// * one frame set per camera (SVKT_FRAME), acquisition zones with args (image id, exposure)
// * a flow per image: begin at acquisition, step in processing, end at publication (arrows in
//   the viewer across threads)
// * runtime-named zones (detector model), plots (queue depth, latency, throughput), messages
//   (warnings on slow inspections / full queues, rare critical PLC errors)
// * levels: inner steps are Detail, per-image stages Normal, frames / rejects / warnings
//   Important, errors Critical — so the long-term tiers keep the interesting part.
//
//   cv_pipeline [--seconds N] [--port P] [--bind ADDR] [--name NAME] [--save FILE]
//               [--cameras K] [--workers W] [--no-discovery] [--no-server]
//               [--auth-token T] [--auth-password USER:PASS] [--auth-keys FILE]
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Image {
    uint64_t id = 0;
    int camera = 0;
    uint64_t flow = 0;
    double exposure_us = 0;
    Clock::time_point acquired;
};

struct Result {
    Image img;
    double score = 0;
    int objects = 0;
    bool reject = false;
};

// Bounded MPMC queue; push fails (instead of blocking the camera) when full.
template <class T>
class Queue {
public:
    explicit Queue(size_t cap) : cap_(cap) {}
    bool try_push(T v) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (q_.size() >= cap_) return false;
            q_.push_back(std::move(v));
        }
        cv_.notify_one();
        return true;
    }
    bool pop(T& out) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return closed_ || !q_.empty(); });
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        return true;
    }
    size_t size() {
        std::lock_guard<std::mutex> lk(mu_);
        return q_.size();
    }
    void close() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> q_;
    size_t cap_;
    bool closed_ = false;
};

// Simulated CPU work.
void busy_us(double us) {
    const auto end = Clock::now() + std::chrono::duration<double, std::micro>(us);
    while (Clock::now() < end) {
    }
}

void frame_mark(int camera) {
    // frame sets are static names; one call site per camera
    switch (camera) {
        case 0: SVKT_FRAME("camera 0"); break;
        case 1: SVKT_FRAME("camera 1"); break;
        case 2: SVKT_FRAME("camera 2"); break;
        case 3: SVKT_FRAME("camera 3"); break;
        case 4: SVKT_FRAME("camera 4"); break;
        case 5: SVKT_FRAME("camera 5"); break;
        case 6: SVKT_FRAME("camera 6"); break;
        default: SVKT_FRAME("camera 7+"); break;
    }
}

const char* const kModels[] = {"detect yolo-s 640", "detect resnet-50", "detect segformer-b0", "detect yolo-n 320"};
const double kFps[] = {30, 60, 25, 50, 15, 30, 60, 25};

void camera_main(int cam, Queue<Image>& work) {
    char name[32];
    std::snprintf(name, sizeof name, "camera %d", cam);
    svkt::set_thread_name(name);
    std::mt19937 rng(1234u + static_cast<unsigned>(cam));
    std::normal_distribution<double> exposure(800.0 + 150.0 * cam, 60.0);
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / kFps[cam % 8]));
    auto next = Clock::now();
    uint64_t seq = 0;
    while (!example::stop_flag().load()) {
        std::this_thread::sleep_until(next);
        next += period;
        frame_mark(cam);
        Image img;
        img.id = (static_cast<uint64_t>(cam) << 32) | seq++;
        img.camera = cam;
        img.exposure_us = std::max(100.0, exposure(rng));
        {
            SVKT_ZONE("acquire").args("camera", cam, "image_id", img.id, "exposure_us", img.exposure_us);
            {
                SVKT_ZONE("sensor readout", svkt::Level::Detail);
                busy_us(250);
            }
            {
                SVKT_ZONE("debayer", svkt::Level::Detail);
                busy_us(180);
            }
            img.acquired = Clock::now();
            {
                SVKT_ZONE_NAMED(e, "enqueue");
                // Begin the flow only once the hand-off succeeded: a dropped image would leave an
                // arrow that ends nowhere. (A named zone's args and flows are recorded with the zone's
                // end, so adding the begin after the push is fine.)
                img.flow = svkt::new_flow_id();
                if (work.try_push(img)) {
                    e.flow_begin(img.flow);
                } else {
                    SVKT_MESSAGEF(svkt::Level::Important, "camera %d: processing queue full, image %llu dropped", cam,
                                  static_cast<unsigned long long>(img.id));
                }
            }
        }
        SVKT_PLOT("queue depth", static_cast<double>(work.size()));
    }
}

void worker_main(int idx, Queue<Image>& work, Queue<Result>& out) {
    char name[32];
    std::snprintf(name, sizeof name, "worker %d", idx);
    svkt::set_thread_name(name);
    std::mt19937 rng(777u + static_cast<unsigned>(idx));
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    Image img;
    while (work.pop(img)) {
        Result r;
        r.img = img;
        SVKT_ZONE("process").flow_step(img.flow).args("image_id", img.id, "camera", img.camera);
        {
            SVKT_ZONE("preprocess", svkt::Level::Detail);
            busy_us(400 + 200 * uni(rng));
        }
        {
            SVKT_ZONE_NAMED(d, "");
            d.name(kModels[img.camera % 4]);  // runtime name: the camera's model
            busy_us(1500 + 1500 * uni(rng));
            {
                SVKT_ZONE("nms", svkt::Level::Detail);
                busy_us(100);
            }
            r.score = uni(rng);
            r.objects = static_cast<int>(uni(rng) * 6);
            d.arg("score", r.score).arg("objects", r.objects);
        }
        if (uni(rng) < 0.01) {
            SVKT_ZONE("slow path: re-inspect", svkt::Level::Important).arg("reason", "low contrast");
            const double ms = 6 + 6 * uni(rng);
            busy_us(ms * 1000);
            SVKT_MESSAGEF(svkt::Level::Important, "camera %d image %llu: slow inspection %.1f ms", img.camera,
                          static_cast<unsigned long long>(img.id), ms);
        }
        {
            SVKT_ZONE("classify", svkt::Level::Detail);
            busy_us(300);
        }
        r.reject = r.score < 0.05;
        out.try_push(r);
    }
}

void output_main(Queue<Result>& results) {
    svkt::set_thread_name("output");
    std::mt19937 rng(99);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    Result r;
    uint64_t count = 0;
    auto window = Clock::now();
    while (results.pop(r)) {
        SVKT_ZONE("publish").flow_end(r.img.flow).args("image_id", r.img.id, "verdict", r.reject ? "reject" : "ok");
        const double latency_ms = std::chrono::duration<double, std::milli>(Clock::now() - r.img.acquired).count();
        SVKT_PLOT("latency ms", latency_ms);
        if (r.reject) {
            SVKT_ZONE("reject", svkt::Level::Important)
                .args("camera", r.img.camera, "score", r.score, "image_id", r.img.id);
            busy_us(50);
        }
        if (uni(rng) < 0.001) SVKT_MESSAGE(svkt::Level::Critical, "PLC handshake timeout, retrying");
        busy_us(80);
        ++count;
        const double dt = std::chrono::duration<double>(Clock::now() - window).count();
        if (dt >= 1.0) {
            SVKT_PLOT("throughput fps", static_cast<double>(count) / dt);
            count = 0;
            window = Clock::now();
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    if (!example::parse(argc, argv, o, " [--cameras K] [--workers W]")) return 0;
    example::install_ctrl_c();
    svkt::Config cfg = example::make_config(o, "cv_pipeline");
    if (!svkt::init(cfg)) {
        std::fprintf(stderr, "svkt::init failed\n");
        return 1;
    }
    svkt::set_thread_name("main");
    example::print_startup("cv_pipeline");
    SVKT_MESSAGE(svkt::Level::Important, "pipeline starting");

    const int cams = std::clamp(o.cameras, 1, 8);
    const int workers = std::clamp(o.workers, 1, 64);
    Queue<Image> work(64);
    Queue<Result> results(256);
    std::vector<std::thread> threads;
    for (int w = 0; w < workers; ++w) threads.emplace_back(worker_main, w, std::ref(work), std::ref(results));
    std::thread out(output_main, std::ref(results));
    for (int c = 0; c < cams; ++c) threads.emplace_back(camera_main, c, std::ref(work));

    {
        SVKT_ZONE("main loop", svkt::Level::Important);  // a long-running zone (open in live view)
        example::run_for(o.seconds);
    }
    // cameras stop on the flag; then drain the queues
    for (int c = 0; c < cams; ++c) threads[static_cast<size_t>(workers + c)].join();
    work.close();
    for (int w = 0; w < workers; ++w) threads[static_cast<size_t>(w)].join();
    results.close();
    out.join();
    SVKT_MESSAGE(svkt::Level::Important, "pipeline stopped");

    example::print_stats();
    // consumers answered "authentication failed" (the integration test checks the count)
    std::printf("cv_pipeline: auth_failures %llu\n", static_cast<unsigned long long>(svkt::stats().auth_failures));
    example::save_and_report(o.save);
    svkt::shutdown();
    return 0;
}
