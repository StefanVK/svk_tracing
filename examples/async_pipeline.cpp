// async_pipeline: post / callback chains in the style of asynchronous libraries such as boost::asynchronous
// (single-threaded servants posting work to thread pools, results posted back as callbacks), plus a coroutine hop.
// Every hand-off carries a flow id, so one frame forms a chain across threads and a fiber:
//
//   camera servant "acquire" --> pool "preprocess" --+--> pool "detect"  --> camera servant "on result"
//                                                    +--> pool "measure" --> camera servant "on result" (the join)
//   ... the join spawns the coroutine "inspection" (its own fiber track); co_await pool.schedule() hops to a pool
//   thread (a waker arrow), where it runs "classify" and "write report" --> io servant "publish".
//
// In the viewer, select any zone of a frame and use "preceding" / "following" in the Selection panel (or
// svkt_viewer --screenshot out.png --open trace.svkt --focus "on result" --related all) to see the whole chain.
//
//   async_pipeline [--seconds N] [--port P] [--bind ADDR] [--name NAME] [--save FILE] [--workers W]
//                  [--no-discovery] [--no-server]
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void busy_us(double us) {
    const auto end = Clock::now() + std::chrono::duration<double, std::micro>(us);
    while (Clock::now() < end) {
    }
}

// A named thread pool; a servant is a pool with one thread (its tasks never run concurrently).
class Pool {
public:
    Pool(std::string name, int threads) : name_(std::move(name)) {
        for (int i = 0; i < threads; ++i) threads_.emplace_back([this, i, threads] { run(i, threads); });
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) t.join();
    }
    void post(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back(std::move(fn));
        }
        cv_.notify_one();
    }
    // co_await pool.schedule(): continue on a thread of this pool. SVKT_NOTE_WAKE draws the arrow from the poster
    // and names the point "post" (svkt::coro::note_wake(h) does the same with the name "wake").
    struct Schedule {
        Pool* p;
        bool await_ready() const noexcept { return false; }
        template <class P>
        void await_suspend(std::coroutine_handle<P> h) {
            if constexpr (std::is_base_of_v<svkt::coro::TracedPromiseBase, P>) SVKT_NOTE_WAKE(h, "post");
            p->post([h] { h.resume(); });
        }
        void await_resume() const noexcept {}
    };
    Schedule schedule() { return {this}; }

private:
    void run(int i, int n) {
        const std::string tn = n == 1 ? name_ : name_ + " " + std::to_string(i);
        svkt::set_thread_name(tn.c_str());
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                fn = std::move(q_.front());
                q_.pop_front();
            }
            fn();
        }
    }

    std::string name_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

struct Pools {
    Pool camera{"camera servant", 1};
    Pool workers;
    Pool io{"io servant", 1};
    explicit Pools(int n) : workers("pool", n) {}
};

struct Frame {
    int id = 0;
    std::atomic<int> parts{0};
};

std::atomic<int> g_inflight{0};
std::atomic<int> g_published{0};

// Fire-and-forget coroutine, one per frame: TracedPromise gives it a fiber track and a lifetime zone, where the
// waker arrows of its resumptions end.
struct Inspection {
    struct promise_type : svkt::coro::TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "inspection";
        Inspection get_return_object() noexcept { return {}; }
        std::suspend_never svkt_initial_suspend() noexcept { return {}; }  // start right away (in "on result")
        std::suspend_never svkt_final_suspend() noexcept { return {}; }    // frame destroyed at the end
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

void publish(Pools& p, std::shared_ptr<Frame> f, uint64_t flow) {
    SVKT_ZONE_NAMED(z, "publish");
    z.flow_end(flow).arg("frame", f->id);
    busy_us(40);
    (void)p;
    g_published.fetch_add(1);
    g_inflight.fetch_sub(1);
}

Inspection inspect(Pools& p, std::shared_ptr<Frame> f) {
    co_await svkt::coro::rename{"inspection " + std::to_string(f->id)};
    co_await p.workers.schedule();  // hop to a pool thread
    {
        SVKT_ZONE_NAMED(z, "classify");
        z.arg("frame", f->id);
        busy_us(150);
    }
    {
        SVKT_ZONE_NAMED(z, "write report");
        const uint64_t id = svkt::new_flow_id();
        z.flow_begin(id);
        busy_us(60);
        p.io.post([&p, f, id] { publish(p, f, id); });
    }
}

void on_result(Pools& p, std::shared_ptr<Frame> f, uint64_t flow, const char* part) {
    SVKT_ZONE_NAMED(z, "on result");
    z.flow_end(flow).arg("frame", f->id).arg("part", part);
    busy_us(20);
    if (f->parts.fetch_add(1) + 1 == 2) inspect(p, f);  // the join: both parts arrived
}

void analyze(Pools& p, std::shared_ptr<Frame> f, uint64_t flow, const char* what, double us) {
    SVKT_ZONE_NAMED(z, "analyze");
    z.name(what).flow_end(flow).arg("frame", f->id);
    busy_us(us);
    const uint64_t cb = svkt::new_flow_id();
    z.flow_begin(cb);
    p.camera.post([&p, f, cb, what] { on_result(p, f, cb, what); });  // the callback, back on the servant
}

void preprocess(Pools& p, std::shared_ptr<Frame> f, uint64_t flow) {
    SVKT_ZONE_NAMED(z, "preprocess");
    z.flow_end(flow).arg("frame", f->id);
    busy_us(120);
    const uint64_t a = svkt::new_flow_id(), b = svkt::new_flow_id();
    z.flow_begin(a).flow_begin(b);  // fan-out: two parallel tasks
    p.workers.post([&p, f, a] { analyze(p, f, a, "detect", 300); });
    p.workers.post([&p, f, b] { analyze(p, f, b, "measure", 180); });
}

void acquire(Pools& p, int id) {
    SVKT_ZONE_NAMED(z, "acquire");
    auto f = std::make_shared<Frame>();
    f->id = id;
    z.arg("frame", id);
    busy_us(50);
    const uint64_t flow = svkt::new_flow_id();
    z.flow_begin(flow);
    g_inflight.fetch_add(1);
    p.workers.post([&p, f, flow] { preprocess(p, f, flow); });
}

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    o.seconds = 3;
    if (!example::parse(argc, argv, o, " [--workers W]")) return 0;
    example::install_ctrl_c();
    if (!svkt::init(example::make_config(o, "async_pipeline"))) {
        std::fprintf(stderr, "svkt::init failed\n");
        return 1;
    }
    svkt::set_thread_name("main");
    example::print_startup("async_pipeline");
    {
        Pools p(o.workers > 0 ? o.workers : 4);
        // A camera timer on the servant: one frame every 2 ms.
        std::thread timer([&] {
            svkt::set_thread_name("camera timer");
            for (int id = 1; !example::stop_flag().load(); ++id) {
                p.camera.post([&p, id] { acquire(p, id); });
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
        example::run_for(o.seconds);
        timer.join();
        // Let the frames in flight finish, so every chain is complete in the saved trace.
        const auto t0 = Clock::now();
        while (g_inflight.load() > 0 && Clock::now() - t0 < std::chrono::seconds(5))
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::printf("published %d frames (%d still in flight)\n", g_published.load(), g_inflight.load());
        example::print_stats();
        example::save_and_report(o.save);
    }
    svkt::shutdown();
    return 0;
}
