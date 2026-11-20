// Round-4 soak harness: a simulated industrial CV application instrumented with SVKT.
//
//   4 cameras @ 60 fps -> 2 decoders -> 8 workers (churned) -> publisher -> HTTP to a Python WSGI app
//   + coroutine IO layer (hundreds of TracedPromise fibers) + FiberScope legacy connections
//   + short-lived housekeeping threads + thread bursts
//   + periodic svkt::save(), one export_chrome_json(), set_min_level() cycles.
// Self-measures the latency of a sample of macro calls (and an empty timing baseline) and samples
// RSS/commit/handles/threads every 10 s.
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include "core.hpp"  // slow_path_stats (internal diagnostics)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <condition_variable>
#include <coroutine>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <malloc.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

Clock::time_point g_t0;
std::atomic<bool> g_stop{false};
std::string g_out;
int g_py_port = 0;

double since_start_s() { return std::chrono::duration<double>(Clock::now() - g_t0).count(); }

void busy_us(double us) {
    const auto end = Clock::now() + std::chrono::duration<double, std::micro>(us);
    while (Clock::now() < end) {
    }
}

// ------------------------------------------------------------------------------------------------
// Latency accounting
// ------------------------------------------------------------------------------------------------
enum Cat {
    kZoneStatic,
    kZoneArgs,
    kZoneDyn,
    kInstant,
    kPlot,
    kMessage,
    kFrame,
    kFlow,
    kFiberScope,
    kBaseline,
    kNumCat
};
const char* kCatName[kNumCat] = {"zone_static", "zone_args", "zone_dyn", "instant",    "plot",
                                 "message",     "frame",     "flow",     "fiberscope", "baseline"};

struct Hist {
    std::atomic<uint64_t> b[40];  // log2(ns) buckets
    std::atomic<uint64_t> n{0}, over100us{0}, over1ms{0}, maxns{0};
    Hist() {
        for (auto& x : b) x.store(0);
    }
};
Hist g_hist[kNumCat];

// Per-region measurement: wall time, thread CPU time, context switches (Linux), chunk switch.
struct Mark {
    Clock::time_point t{};
    uint64_t cpu = 0;
    long nv = 0, niv = 0;
    uint8_t* data = nullptr;
    bool on = false;
};
struct Span {
    uint64_t wall = 0, cpu = 0;
    long nv = 0, niv = 0;
    bool sw = false;
    bool on = false;
    Span operator+(const Span& o) const {
        return {wall + o.wall, cpu + o.cpu, nv + o.nv, niv + o.niv, sw || o.sw, on && o.on};
    }
};
double g_ns_per_cycle = 0.0;
inline uint8_t* slot_data() {
    svkt::detail::ThreadSlot* t = svkt::detail::current_slot();
    return t ? t->data : nullptr;
}
inline void thread_cpu(Mark& m) {
#ifdef _WIN32
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    m.cpu = static_cast<uint64_t>(double(c) * g_ns_per_cycle);
#else
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    m.cpu = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
    rusage ru{};
    getrusage(RUSAGE_THREAD, &ru);
    m.nv = ru.ru_nvcsw;
    m.niv = ru.ru_nivcsw;
#endif
}
inline Mark MS(bool on = true) {  // start of a timed segment
    Mark m;
    if (!on) return m;
    m.on = true;
    m.data = slot_data();
    thread_cpu(m);
    m.t = Clock::now();
    return m;
}
inline Mark ME(bool on = true) {  // end of a timed segment
    Mark m;
    if (!on) return m;
    m.on = true;
    m.t = Clock::now();
    thread_cpu(m);
    m.data = slot_data();
    return m;
}
inline Span sp(const Mark& a, const Mark& b) {
    Span s;
    if (!a.on || !b.on) return s;
    s.on = true;
    s.wall = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b.t - a.t).count());
    s.cpu = b.cpu >= a.cpu ? b.cpu - a.cpu : 0;
    s.nv = b.nv - a.nv;
    s.niv = b.niv - a.niv;
    s.sw = a.data != b.data;
    return s;
}

struct Outlier {
    double t;
    int cat;
    Span s;
    std::string thread;
};
std::mutex g_out_mu;
std::vector<Outlier> g_outliers;
std::atomic<uint64_t> g_o1_sw{0}, g_o1_nosw{0}, g_o100_sw{0}, g_sw_samples{0};
thread_local std::string tl_name = "?";

void rec(int cat, const Span& sp_) {
    if (!sp_.on) return;
    const uint64_t ns = sp_.wall;
    Hist& h = g_hist[cat];
    int k = 0;
    for (uint64_t v = ns; v > 1 && k < 39; v >>= 1) ++k;
    h.b[k].fetch_add(1, std::memory_order_relaxed);
    h.n.fetch_add(1, std::memory_order_relaxed);
    if (sp_.sw) g_sw_samples.fetch_add(1, std::memory_order_relaxed);
    if (ns > 100000) {
        h.over100us.fetch_add(1, std::memory_order_relaxed);
        if (sp_.sw) g_o100_sw.fetch_add(1, std::memory_order_relaxed);
    }
    if (ns > 1000000) {
        h.over1ms.fetch_add(1, std::memory_order_relaxed);
        (sp_.sw ? g_o1_sw : g_o1_nosw).fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(g_out_mu);
        if (g_outliers.size() < 20000) g_outliers.push_back({since_start_s(), cat, sp_, tl_name});
    }
    uint64_t m = h.maxns.load(std::memory_order_relaxed);
    while (ns > m && !h.maxns.compare_exchange_weak(m, ns, std::memory_order_relaxed)) {
    }
}

thread_local uint32_t tl_ctr = 0;
inline bool sample() { return (++tl_ctr & 3) == 0; }

// Baseline: the same measurement around ~250 ns of non-svkt work.
volatile uint64_t g_sink = 0;
inline void baseline() {
    if (!sample()) return;
    const Mark a = MS();
    for (int i = 0; i < 60; ++i) g_sink = g_sink + static_cast<uint64_t>(i);
    rec(kBaseline, sp(a, ME()));
}

void name_thread(const std::string& n) {
    tl_name = n;
    svkt::set_thread_name(n);
}

// ------------------------------------------------------------------------------------------------
// Queues
// ------------------------------------------------------------------------------------------------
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
    // 1 = got, 0 = timeout, -1 = closed
    int pop(T& out, int ms) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return closed_ || !q_.empty(); })) return 0;
        if (q_.empty()) return -1;
        out = std::move(q_.front());
        q_.pop_front();
        return 1;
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

struct FrameJob {
    uint64_t flow = 0;
    uint64_t seq = 0;
    int cam = 0;
    Clock::time_point t;
};

Queue<FrameJob> g_decode_q(512), g_work_q(512), g_pub_q(1024);
std::atomic<uint64_t> g_frames{0}, g_published{0}, g_queue_drops{0}, g_http_ok{0}, g_http_fail{0}, g_jobs{0};
std::atomic<uint64_t> g_threads_spawned{0}, g_sessions_done{0}, g_legacy_done{0};
std::atomic<int> g_sessions_inflight{0};

// ------------------------------------------------------------------------------------------------
// HTTP client (to the Python WSGI app)
// ------------------------------------------------------------------------------------------------
#ifdef _WIN32
using sock_t = SOCKET;
inline void close_sock(sock_t s) { closesocket(s); }
const sock_t kBadSock = INVALID_SOCKET;
#else
using sock_t = int;
inline void close_sock(sock_t s) { ::close(s); }
const sock_t kBadSock = -1;
#endif

bool http_get(int port, const std::string& path, uint64_t flow) {
    sock_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kBadSock) return false;
#ifdef _WIN32
    DWORD tmo = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
#else
    timeval tv{3, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        close_sock(s);
        return false;
    }
    char req[512];
    const int n = std::snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: 127.0.0.1\r\nX-SVKT-Flow: %llu\r\n\r\n",
                                path.c_str(), static_cast<unsigned long long>(flow));
    if (::send(s, req, n, 0) != n) {
        close_sock(s);
        return false;
    }
    char buf[2048];
    std::string resp;
    for (;;) {
        const int r = static_cast<int>(::recv(s, buf, sizeof buf, 0));
        if (r <= 0) break;
        if (resp.size() < 4096) resp.append(buf, static_cast<size_t>(r));
    }
    close_sock(s);
    return resp.compare(0, 12, "HTTP/1.0 200") == 0 || resp.compare(0, 12, "HTTP/1.1 200") == 0;
}

// ------------------------------------------------------------------------------------------------
// Pipeline stages
// ------------------------------------------------------------------------------------------------
void frame_mark(int cam) {
    const Mark a = MS();
    switch (cam) {
        case 0: SVKT_FRAME("camera 0"); break;
        case 1: SVKT_FRAME("camera 1"); break;
        case 2: SVKT_FRAME("camera 2"); break;
        default: SVKT_FRAME("camera 3"); break;
    }
    rec(kFrame, sp(a, ME()));
}

void camera_main(int cam) {
    name_thread("camera " + std::to_string(cam));
    std::mt19937 rng(100u + static_cast<unsigned>(cam));
    std::normal_distribution<double> exposure(800.0 + 100.0 * cam, 50.0);
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / 60.0));
    auto next = Clock::now();
    uint64_t seq = 0;
    while (!g_stop.load()) {
        std::this_thread::sleep_until(next);
        next += period;
        if (Clock::now() - next > std::chrono::milliseconds(200)) next = Clock::now();  // resync after a stall
        frame_mark(cam);
        FrameJob job;
        job.cam = cam;
        job.seq = seq++;
        Mark a, b, c;
        a = MS();
        {
            SVKT_ZONE_NAMED(z, "acquire");
            job.flow = svkt::new_flow_id();
            z.arg("camera", cam)
                .arg("frame", job.seq)
                .arg("exposure_us", std::max(100.0, exposure(rng)))
                .flow_begin(job.flow);
            b = ME();
            {
                SVKT_ZONE_L("sensor readout", svkt::Level::Detail);
                busy_us(60);
            }
            {
                SVKT_ZONE_L("debayer", svkt::Level::Detail);
                busy_us(40);
            }
            job.t = Clock::now();
            if (!g_decode_q.try_push(job)) {
                g_queue_drops.fetch_add(1);
                SVKT_FLOW_END(job.flow);
                SVKT_MESSAGEF(svkt::Level::Important, "camera %d: decode queue full, frame %llu dropped", cam,
                              static_cast<unsigned long long>(job.seq));
            }
            c = MS();
        }
        rec(kZoneArgs, sp(a, b) + sp(c, ME()));
        g_frames.fetch_add(1);
        if (sample()) {
            const Mark t = MS();
            SVKT_PLOT("decode queue", static_cast<double>(g_decode_q.size()));
            rec(kPlot, sp(t, ME()));
        } else {
            SVKT_PLOT("decode queue", static_cast<double>(g_decode_q.size()));
        }
        if (job.seq % 100 == 0) {
            const Mark t = MS();
            SVKT_MESSAGEF(svkt::Level::Important, "camera %d: frame %llu exposure ok", cam,
                          static_cast<unsigned long long>(job.seq));
            rec(kMessage, sp(t, ME()));
        }
        baseline();
    }
}

void decode_main(int idx) {
    name_thread("decode " + std::to_string(idx));
    FrameJob job;
    for (;;) {
        const int r = g_decode_q.pop(job, 100);
        if (r < 0) break;
        if (r == 0) continue;
        {
            SVKT_ZONE_NAMED(z, "decode");
            z.flow_step(job.flow).arg("camera", job.cam).arg("frame", job.seq);
            {
                SVKT_ZONE_L("entropy decode", svkt::Level::Detail);
                busy_us(50);
            }
            {
                const Mark a = MS();
                Mark b, c;
                {
                    SVKT_ZONE("color convert");
                    b = ME();
                    busy_us(30);
                    c = MS();
                }
                rec(kZoneStatic, sp(a, b) + sp(c, ME()));
            }
            if (!g_work_q.try_push(job)) {
                g_queue_drops.fetch_add(1);
                SVKT_FLOW_END(job.flow);
            }
        }
        SVKT_PLOT("work queue", static_cast<double>(g_work_q.size()));
        baseline();
    }
}

const char* const kDynNames[] = {"roi: edge", "roi: blob", "roi: ocr", "roi: barcode", "roi: color", "roi: gauge"};

struct WorkerCtl {
    std::thread th;
    std::atomic<bool> done{false};
    double die_at = 0;
    int idx = 0;
};

void worker_main(WorkerCtl* ctl) {
    name_thread("worker " + std::to_string(ctl->idx));
    std::mt19937 rng(777u + static_cast<unsigned>(ctl->idx));
    std::uniform_int_distribution<int> nch(10, 50);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    FrameJob job;
    for (;;) {
        if (since_start_s() > ctl->die_at && !g_stop.load()) break;  // churn: exit, supervisor restarts
        const int r = g_work_q.pop(job, 50);
        if (r < 0) break;
        if (r == 0) continue;
        const int n = nch(rng);
        {
            SVKT_ZONE_NAMED(z, "process");
            z.flow_step(job.flow).arg("frame", job.seq).arg("camera", job.cam).arg("nchild", n);
            for (int k = 0; k < n; ++k) {
                const bool smp = sample();
                const Mark a = MS(smp);
                Mark b, c;
                int cat = 0;
                switch (k % 4) {
                    case 0: {
                        SVKT_ZONE("filter");
                        b = ME(smp);
                        cat = kZoneStatic;
                        if (k % 3 == 0) {
                            SVKT_ZONE_L("px loop", svkt::Level::Detail);
                            busy_us(5);
                        }
                        busy_us(10);
                        c = MS(smp);
                        break;
                    }
                    case 1: {
                        SVKT_ZONE_NAMED(m, "measure");
                        m.arg("i", k).arg("score", uni(rng)).arg("ok", k % 7 != 0);
                        b = ME(smp);
                        cat = kZoneArgs;
                        busy_us(10);
                        c = MS(smp);
                        break;
                    }
                    case 2: {
                        SVKT_ZONE_DYN(kDynNames[(job.seq + static_cast<uint64_t>(k)) % 6]);
                        b = ME(smp);
                        cat = kZoneDyn;
                        if (k % 3 == 0) {
                            SVKT_ZONE_L("px loop", svkt::Level::Detail);
                            busy_us(5);
                        }
                        busy_us(10);
                        c = MS(smp);
                        break;
                    }
                    default: {
                        SVKT_ZONE_ARGS("blob", "n", k, "label", "roi-label-text");
                        b = ME(smp);
                        cat = kZoneArgs;
                        busy_us(10);
                        c = MS(smp);
                        break;
                    }
                }
                if (smp) rec(cat, sp(a, b) + sp(c, ME()));
            }
            if (uni(rng) < 0.1) {
                const Mark a = MS();
                SVKT_INSTANT_ARGS("defect", "frame", job.seq, "score", uni(rng));
                rec(kInstant, sp(a, ME()));
            }
            if (uni(rng) < 0.005)
                SVKT_MESSAGEF(svkt::Level::Important, "worker %d: slow frame %llu", ctl->idx,
                              static_cast<unsigned long long>(job.seq));
            if (!g_pub_q.try_push(job)) {
                g_queue_drops.fetch_add(1);
                SVKT_FLOW_END(job.flow);
            }
        }
        g_jobs.fetch_add(1);
        baseline();
    }
    ctl->done.store(true);
}

void publisher_main() {
    name_thread("publisher");
    FrameJob job;
    uint64_t n = 0;
    Clock::time_point http_retry_at{};
    for (;;) {
        const int r = g_pub_q.pop(job, 100);
        if (r < 0) break;
        if (r == 0) continue;
        {
            SVKT_ZONE_NAMED(z, "publish");
            z.arg("frame", job.seq).arg("camera", job.cam);
            const bool via_http = g_py_port > 0 && (job.seq % 8 == 0) && Clock::now() >= http_retry_at;
            if (via_http) {
                z.flow_step(job.flow);
                SVKT_ZONE_NAMED(h, "http request");
                h.arg("path", "/frame");
                const bool ok = http_get(
                    g_py_port, "/frame?cam=" + std::to_string(job.cam) + "&seq=" + std::to_string(job.seq), job.flow);
                h.arg("ok", ok);
                (ok ? g_http_ok : g_http_fail).fetch_add(1);
                if (!ok) {
                    h.flow_end(job.flow);  // the Python side did not end it
                    http_retry_at = Clock::now() + std::chrono::seconds(5);
                }
            } else {
                z.flow_end(job.flow);
            }
            const double lat = std::chrono::duration<double, std::milli>(Clock::now() - job.t).count();
            SVKT_PLOT("latency ms", lat);
        }
        if (++n % 64 == 0) {
            const Mark a = MS();
            SVKT_FLOW_STEP(job.flow);  // a standalone extra step (bound to nothing: after publish)
            rec(kFlow, sp(a, ME()));
        }
        g_published.fetch_add(1);
        SVKT_PLOT("publish queue", static_cast<double>(g_pub_q.size()));
        baseline();
    }
}

// ------------------------------------------------------------------------------------------------
// Coroutine IO layer
// ------------------------------------------------------------------------------------------------
class Scheduler {
public:
    explicit Scheduler(int threads) {
        for (int i = 0; i < threads; ++i) workers_.emplace_back([this, i] { worker(i); });
        timer_ = std::thread([this] { timer(); });
    }
    ~Scheduler() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        tcv_.notify_all();
        for (auto& t : workers_) t.join();
        timer_.join();
    }
    void post(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back(std::move(fn));
        }
        cv_.notify_one();
    }
    void post_after(std::chrono::microseconds d, std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(tmu_);
            timers_.emplace(Clock::now() + d, std::move(fn));
        }
        tcv_.notify_one();
    }
    struct ScheduleAwaiter {
        Scheduler* s;
        bool await_ready() const noexcept { return false; }
        template <class P>
        void await_suspend(std::coroutine_handle<P> h) {
            if constexpr (std::is_base_of_v<svkt::coro::TracedPromiseBase, P>) svkt::coro::note_wake(h);
            s->post([h] { h.resume(); });
        }
        void await_resume() const noexcept {}
    };
    ScheduleAwaiter schedule() { return {this}; }
    struct SleepAwaiter {
        Scheduler* s;
        std::chrono::microseconds d;
        bool await_ready() const noexcept { return d.count() <= 0; }
        template <class P>
        void await_suspend(std::coroutine_handle<P> h) {
            s->post_after(d, [s = s, h] {
                if constexpr (std::is_base_of_v<svkt::coro::TracedPromiseBase, P>) svkt::coro::note_wake(h);
                s->post([h] { h.resume(); });
            });
        }
        void await_resume() const noexcept {}
    };
    SleepAwaiter sleep(std::chrono::microseconds d) { return {this, d}; }
    size_t queued() {
        std::lock_guard<std::mutex> lk(mu_);
        return q_.size();
    }

private:
    void worker(int i) {
        name_thread("io " + std::to_string(i));
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                fn = std::move(q_.front());
                q_.pop_front();
            }
            SVKT_ZONE_L("run task", svkt::Level::Detail);
            fn();
        }
    }
    void timer() {
        name_thread("io timer");
        std::unique_lock<std::mutex> lk(tmu_);
        for (;;) {
            {
                std::lock_guard<std::mutex> g(mu_);
                if (stop_) break;
            }
            if (timers_.empty()) {
                tcv_.wait_for(lk, std::chrono::milliseconds(50));
                continue;
            }
            auto it = timers_.begin();
            if (Clock::now() < it->first) {
                tcv_.wait_until(lk, std::min(it->first, Clock::now() + std::chrono::milliseconds(50)));
                continue;
            }
            auto fn = std::move(it->second);
            timers_.erase(it);
            lk.unlock();
            fn();
            lk.lock();
        }
    }
    std::mutex mu_, tmu_;
    std::condition_variable cv_, tcv_;
    std::deque<std::function<void()>> q_;
    std::multimap<Clock::time_point, std::function<void()>> timers_;
    bool stop_ = false;
    std::vector<std::thread> workers_;
    std::thread timer_;
};

template <class T>
struct TaskResult {
    std::optional<T> value;
    void return_value(T v) { value = std::move(v); }
    T take() { return std::move(*value); }
};
template <>
struct TaskResult<void> {
    void return_void() noexcept {}
    void take() {}
};

template <class T>
class Task {
public:
    struct promise_type : svkt::coro::TracedPromise<promise_type>, TaskResult<T> {
        static constexpr const char* svkt_name = "io task";
        std::coroutine_handle<> continuation;
        std::exception_ptr ex;
        Task get_return_object() { return Task(std::coroutine_handle<promise_type>::from_promise(*this)); }
        void unhandled_exception() noexcept { ex = std::current_exception(); }
        struct Final {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                auto c = h.promise().continuation;
                return c ? c : std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };
        Final svkt_final_suspend() noexcept { return {}; }
    };
    using handle = std::coroutine_handle<promise_type>;
    explicit Task(handle h) : h_(h) {}
    Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    ~Task() {
        if (h_) h_.destroy();
    }
    auto operator co_await() && noexcept {
        struct A {
            handle h;
            bool await_ready() const noexcept { return h.done(); }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> c) noexcept {
                h.promise().continuation = c;
                return h;
            }
            T await_resume() {
                if (h.promise().ex) std::rethrow_exception(h.promise().ex);
                return h.promise().take();
            }
        };
        return A{h_};
    }

private:
    handle h_;
};

struct Spawn {
    struct promise_type {
        Spawn get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

Task<int> db_query(Scheduler& s, int key) {
    SVKT_ZONE_NAMED(z, "db query");
    z.arg("key", key);
    busy_us(10);
    co_await s.sleep(std::chrono::microseconds(1000 + (key % 5) * 1000));
    if (key % 97 == 0) throw std::runtime_error("db timeout");
    co_return key * 3;
}

Task<int> session(Scheduler& s, int id, int rounds, unsigned seed) {
    char name[32];
    std::snprintf(name, sizeof name, "session %d", id);
    co_await svkt::coro::rename{name};
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> sl(5000, 50000);
    int total = 0;
    for (int r = 0; r < rounds; ++r) {
        co_await s.sleep(std::chrono::microseconds(sl(rng)));
        {
            SVKT_ZONE_NAMED(z, "rx");
            z.arg("round", r).arg("bytes", 100 + r * 10);
            {
                SVKT_ZONE("parse");
                busy_us(3);
            }
        }
        if (r % 4 == 3) {
            SVKT_ZONE("query");  // spans a co_await
            try {
                total += co_await db_query(s, id * 31 + r);
            } catch (const std::exception&) {
                SVKT_MESSAGE(svkt::Level::Important, "db timeout");
            }
        }
        if (r % 6 == 5) co_await s.schedule();
    }
    co_return total;
}

Spawn run_session(Scheduler& s, int id, int rounds, unsigned seed) {
    g_sessions_inflight.fetch_add(1);
    co_await s.schedule();
    (void)co_await session(s, id, rounds, seed);
    g_sessions_done.fetch_add(1);
    g_sessions_inflight.fetch_sub(1);
}

class LegacyConnection : public std::enable_shared_from_this<LegacyConnection> {
public:
    LegacyConnection(Scheduler& s, int id) : s_(s), fiber_(("legacy " + std::to_string(id)).c_str()) {}
    static void start(Scheduler& s, int id) {
        auto c = std::make_shared<LegacyConnection>(s, id);
        svkt::coro::note_wake(c->fiber_);
        s.post([c] { c->on_connected(); });
    }

private:
    // As examples/coroutines.cpp: each step notes the wake-up inside its FiberScope (only for a next
    // step that enters the fiber: on_close() records without entering, so a wake-up noted for it
    // would never be consumed) and posts the next step after leaving the fiber (posted inside the
    // scope, a preempted poster would still hold the fiber when the next step starts on another
    // pool thread: that step would not enter and record on the pool thread's track).
    void on_connected() {
        const Mark a = MS();
        Mark b, c;
        {
            svkt::FiberScope scope(fiber_);
            b = ME();
            SVKT_ZONE("handshake");
            busy_us(10);
            svkt::coro::note_wake(fiber_);
            c = MS();  // last: the measured scope overhead brackets only enter and leave
        }
        rec(kFiberScope, sp(a, b) + sp(c, ME()));
        next([self = shared_from_this()] { self->on_data(); }, 2000);
    }
    void on_data() {
        bool more = false;
        {
            svkt::FiberScope scope(fiber_);
            SVKT_ZONE_NAMED(z, "read message");
            z.arg("message", messages_);
            busy_us(5);
            more = ++messages_ < 4;
            if (more) svkt::coro::note_wake(fiber_);
        }
        if (more) next([self = shared_from_this()] { self->on_data(); }, 3000);
        else next([self = shared_from_this()] { self->on_close(); }, 1000);
    }
    void on_close() {
        SVKT_FIBER_ZONE(fiber_, "close");
        g_legacy_done.fetch_add(1);
    }
    // Runs fn on a pool thread after delay_us. Call it outside the FiberScope (see above).
    void next(std::function<void()> fn, int delay_us) {
        s_.post_after(std::chrono::microseconds(delay_us),
                      [this, fn = std::move(fn)]() mutable { s_.post(std::move(fn)); });
    }
    Scheduler& s_;
    svkt::Fiber fiber_;
    int messages_ = 0;
};

// ------------------------------------------------------------------------------------------------
// Process metrics
// ------------------------------------------------------------------------------------------------
struct ProcMetrics {
    double rss_mb = 0, commit_mb = 0;
    uint64_t handles = 0, threads = 0;
};
ProcMetrics proc_metrics() {
    ProcMetrics m;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc)) {
        m.rss_mb = double(pmc.WorkingSetSize) / 1048576.0;
        m.commit_mb = double(pmc.PrivateUsage) / 1048576.0;
    }
    DWORD hc = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &hc)) m.handles = hc;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof te;
        const DWORD pid = GetCurrentProcessId();
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == pid) ++m.threads;
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }
#else
    if (FILE* f = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long v = 0;
            if (std::sscanf(line, "VmRSS: %llu kB", &v) == 1) m.rss_mb = double(v) / 1024.0;
            else if (std::sscanf(line, "RssAnon: %llu kB", &v) == 1) m.commit_mb = double(v) / 1024.0;
            else if (std::sscanf(line, "Threads: %llu", &v) == 1) m.threads = v;
        }
        std::fclose(f);
    }
    if (DIR* d = opendir("/proc/self/fd")) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') ++m.handles;
        closedir(d);
    }
#endif
    return m;
}

double sys_cpu_busy() {  // machine-wide busy % since the previous call
#ifdef _WIN32
    static ULONGLONG li = 0, lk = 0, lu = 0;
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return -1;
    auto q = [](FILETIME f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const ULONGLONG I = q(i), K = q(k), U = q(u);
    const ULONGLONG dt = (K - lk) + (U - lu), di = I - li;
    li = I;
    lk = K;
    lu = U;
    return dt ? 100.0 * double(dt - di) / double(dt) : 0.0;
#else
    static unsigned long long lt = 0, lidle = 0;
    unsigned long long v[10] = {};
    FILE* f = std::fopen("/proc/stat", "r");
    if (!f) return -1;
    const int n = std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4],
                              &v[5], &v[6], &v[7]);
    std::fclose(f);
    if (n < 5) return -1;
    unsigned long long tot = 0;
    for (int j = 0; j < 8; ++j) tot += v[j];
    const unsigned long long idle = v[3] + v[4];
    const double busy = tot > lt ? 100.0 * double((tot - lt) - (idle - lidle)) / double(tot - lt) : 0.0;
    lt = tot;
    lidle = idle;
    return busy;
#endif
}

uint64_t heap_inuse_kb() {
#if defined(__GLIBC__)
    const struct mallinfo2 mi = mallinfo2();
    return (mi.uordblks + mi.hblkhd) / 1024;
#else
    return 0;
#endif
}

FILE* g_mon = nullptr;
void monitor_line(const char* tag) {
    const ProcMetrics pm = proc_metrics();
    const svkt::Stats s = svkt::stats();
    const svkt::detail::SlowPathStats sp = svkt::detail::slow_path_stats();
    uint64_t o100 = 0, o1 = 0, b100 = g_hist[kBaseline].over100us.load(), b1 = g_hist[kBaseline].over1ms.load();
    for (int c = 0; c < kBaseline; ++c) {
        o100 += g_hist[c].over100us.load();
        o1 += g_hist[c].over1ms.load();
    }
    std::fprintf(g_mon,
                 "%s,%.1f,%.2f,%.2f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%llu,%llu,%llu,%llu,%llu,%.1f,%llu,%"
                 "llu,%llu,%llu,"
                 "%llu,%llu,%llu,%llu,%llu,%d,%llu,%llu,%d,%.1f,%llu,%llu\n",
                 tag, since_start_s(), pm.rss_mb, pm.commit_mb, (unsigned long long)pm.handles,
                 (unsigned long long)pm.threads, (unsigned long long)s.events_written,
                 (unsigned long long)s.events_dropped_no_chunk, (unsigned long long)s.events_dropped_reentrant,
                 (unsigned long long)s.events_dropped_stream, (unsigned long long)s.events_streamed,
                 (unsigned long long)s.chunks_free, s.threads, s.fibers, (unsigned long long)sp.switches,
                 (unsigned long long)sp.self_recycles, (unsigned long long)sp.chunks_dropped,
                 (unsigned long long)sp.over_100us, (unsigned long long)heap_inuse_kb(), sp.max_switch_ns / 1000.0,
                 (unsigned long long)o100, (unsigned long long)o1, (unsigned long long)b100, (unsigned long long)b1,
                 (unsigned long long)g_frames.load(), (unsigned long long)g_published.load(),
                 (unsigned long long)g_http_ok.load(), (unsigned long long)g_http_fail.load(),
                 (unsigned long long)g_threads_spawned.load(), g_sessions_inflight.load(),
                 (unsigned long long)g_sessions_done.load(), (unsigned long long)g_queue_drops.load(),
                 s.client_connected ? 1 : 0, sys_cpu_busy(), (unsigned long long)g_o1_sw.load(),
                 (unsigned long long)g_o1_nosw.load());
    std::fflush(g_mon);
}

void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("[%8.1f] ", since_start_s());
    std::vprintf(fmt, ap);
    std::printf("\n");
    std::fflush(stdout);
    va_end(ap);
}

}  // namespace

int main(int argc, char** argv) {
    g_t0 = Clock::now();
    double minutes = 30, save_every = 180, json_at = 900;
    std::string port_file, stop_file;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto nx = [&] { return std::string(i + 1 < argc ? argv[++i] : ""); };
        if (a == "--out") g_out = nx();
        else if (a == "--minutes") minutes = std::atof(nx().c_str());
        else if (a == "--py-port") g_py_port = std::atoi(nx().c_str());
        else if (a == "--port-file") port_file = nx();
        else if (a == "--stop-file") stop_file = nx();
        else if (a == "--save-every") save_every = std::atof(nx().c_str());
        else if (a == "--json-at") json_at = std::atof(nx().c_str());
    }
    if (g_out.empty()) g_out = ".";
#ifdef _WIN32
    {  // thread cycle counter -> ns (QueryThreadCycleTime counts at the TSC rate)
        ULONG64 c0 = 0, c1 = 0;
        LARGE_INTEGER q0, q1, fq;
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&q0);
        QueryThreadCycleTime(GetCurrentThread(), &c0);
        busy_us(200000);
        QueryThreadCycleTime(GetCurrentThread(), &c1);
        QueryPerformanceCounter(&q1);
        const double ns = double(q1.QuadPart - q0.QuadPart) * 1e9 / double(fq.QuadPart);
        g_ns_per_cycle = ns / double(c1 - c0);
        std::printf("cycle calibration: %.4f ns/cycle\n", g_ns_per_cycle);
    }
#endif
    sys_cpu_busy();
    fs::create_directories(fs::path(g_out) / "saves");
    fs::create_directories(fs::path(g_out) / "reqsaves");
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    svkt::Config cfg;
    cfg.process_name = "soak_cv";
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.enable_discovery = false;
    cfg.save_directory = (fs::path(g_out) / "reqsaves").string();
    if (!svkt::init(cfg)) {
        std::fprintf(stderr, "init failed\n");
        return 1;
    }
    name_thread("main");
    const svkt::Stats st0 = svkt::stats();
    logf("listening on port %u", st0.port);
    if (!port_file.empty()) {
        FILE* f = std::fopen((port_file + ".tmp").c_str(), "w");
        std::fprintf(f, "%u\n", st0.port);
        std::fclose(f);
        fs::rename(port_file + ".tmp", port_file);
    }
    g_mon = std::fopen((fs::path(g_out) / "monitor_app.csv").string().c_str(), "w");
    std::fprintf(g_mon,
                 "tag,t,rss_mb,commit_mb,handles,threads,ev_written,drop_nochunk,drop_reentrant,drop_stream,streamed,"
                 "chunks_free,svkt_threads,"
                 "svkt_fibers,switches,self_recycles,chunks_dropped,switch_over100us,heap_inuse_kb,max_switch_us,lat_"
                 "over100us,lat_over1ms,"
                 "base_over100us,base_over1ms,frames,published,http_ok,http_fail,threads_spawned,sessions_inflight,"
                 "sessions_done,"
                 "queue_drops,connected,sys_cpu_pct,o1ms_switch,o1ms_noswitch\n");
    monitor_line("start");

    std::vector<std::thread> fixed;
    for (int c = 0; c < 4; ++c) fixed.emplace_back(camera_main, c);
    for (int d = 0; d < 2; ++d) fixed.emplace_back(decode_main, d);
    std::thread publisher(publisher_main);

    std::mt19937 rng(4242);
    std::uniform_real_distribution<double> life(120.0, 300.0);
    std::vector<std::unique_ptr<WorkerCtl>> workers;
    int next_worker = 0;
    auto start_worker = [&] {
        auto w = std::make_unique<WorkerCtl>();
        w->idx = next_worker++;
        w->die_at = since_start_s() + life(rng);
        w->th = std::thread(worker_main, w.get());
        g_threads_spawned.fetch_add(1);
        return w;
    };
    for (int i = 0; i < 8; ++i) workers.push_back(start_worker());

    // IO layer
    auto sched = std::make_unique<Scheduler>(4);
    std::atomic<bool> spawner_stop{false};
    std::thread spawner([&] {
        name_thread("io spawner");
        std::mt19937 r2(99);
        std::uniform_int_distribution<int> rounds(3, 30);
        int id = 0;
        int legacy = 0;
        while (!spawner_stop.load()) {
            {
                SVKT_ZONE_L("spawn", svkt::Level::Detail);
                while (g_sessions_inflight.load() < 300) run_session(*sched, id++, rounds(r2), r2());
                if (++legacy % 5 == 0) LegacyConnection::start(*sched, legacy);
            }
            SVKT_PLOT("sessions in flight", g_sessions_inflight.load());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    std::vector<std::thread> short_threads;
    int hk = 0;
    double next_mon = 10, next_save = save_every, next_hk = 2, next_burst = 300, next_lvl_check = 1;
    bool json_done = false;
    int save_idx = 0;
    svkt::Level cur_lvl = svkt::Level::Detail;
    std::vector<std::string> save_log;
    const double end_s = minutes * 60.0;
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const double t = since_start_s();
        if (t >= end_s || (!stop_file.empty() && fs::exists(stop_file))) break;
        if (t >= next_mon) {
            next_mon += 10;
            monitor_line("run");
        }
        // churned workers
        for (auto& w : workers) {
            if (w->done.load()) {
                w->th.join();
                w = start_worker();
            }
        }
        // short-lived housekeeping threads
        if (t >= next_hk) {
            next_hk += 2;
            for (auto& th : short_threads) th.join();
            short_threads.clear();
            short_threads.emplace_back([n = hk++] {
                name_thread("housekeeping " + std::to_string(n));
                SVKT_ZONE_NAMED(z, "housekeeping");
                z.arg("n", n);
                for (int i = 0; i < 20; ++i) {
                    SVKT_ZONE("hk step");
                    busy_us(20);
                }
                SVKT_MESSAGEF(svkt::Level::Normal, "housekeeping %d done", n);
            });
            g_threads_spawned.fetch_add(1);
        }
        if (t >= next_burst) {
            next_burst += 300;
            std::vector<std::thread> burst;
            for (int i = 0; i < 64; ++i)
                burst.emplace_back([i] {
                    name_thread("burst " + std::to_string(i));
                    SVKT_ZONE_NAMED(z, "burst work");
                    z.arg("i", i);
                    busy_us(200);
                });
            for (auto& th : burst) th.join();
            g_threads_spawned.fetch_add(64);
            logf("thread burst of 64 done");
        }
        // min_level cycle (period 300 s)
        if (t >= next_lvl_check) {
            next_lvl_check += 1;
            const double ph = std::fmod(t, 300.0);
            svkt::Level want = svkt::Level::Detail;
            if (ph >= 100 && ph < 130) want = svkt::Level::Normal;
            else if (ph >= 200 && ph < 215) want = svkt::Level::Important;
            if (want != cur_lvl) {
                SVKT_MESSAGEF(svkt::Level::Critical, "soak: min_level -> %d", static_cast<int>(want));
                svkt::set_min_level(want);
                SVKT_MESSAGEF(svkt::Level::Critical, "soak: min_level now %d", static_cast<int>(want));
                cur_lvl = want;
                logf("min_level -> %d", static_cast<int>(want));
            }
        }
        if (t >= next_save) {
            next_save += save_every;
            const std::string p =
                (fs::path(g_out) / "saves" / ("app_" + std::to_string(save_idx++) + ".svkt")).string();
            const auto a = Clock::now();
            const bool ok = svkt::save(p.c_str());
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - a).count();
            logf("save %s %s in %.0f ms", p.c_str(), ok ? "ok" : "FAILED", ms);
        }
        if (!json_done && t >= json_at) {
            json_done = true;
            const std::string p = (fs::path(g_out) / "saves" / "app_export.json").string();
            const auto a = Clock::now();
            const bool ok = svkt::export_chrome_json(p.c_str());
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - a).count();
            logf("export_chrome_json %s %s in %.0f ms", p.c_str(), ok ? "ok" : "FAILED", ms);
        }
    }
    logf("stopping");
    svkt::set_min_level(svkt::Level::Detail);
    g_stop.store(true);
    for (auto& th : short_threads) th.join();
    spawner_stop.store(true);
    spawner.join();
    for (int i = 0; i < 400 && g_sessions_inflight.load() > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    logf("sessions inflight at stop: %d", g_sessions_inflight.load());
    for (int c = 0; c < 4; ++c) fixed[static_cast<size_t>(c)].join();
    g_decode_q.close();
    for (size_t d = 4; d < fixed.size(); ++d) fixed[d].join();
    g_work_q.close();
    for (auto& w : workers) w->th.join();
    g_pub_q.close();
    publisher.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sched.reset();
    monitor_line("end");
    {
        const std::string p = (fs::path(g_out) / "saves" / "app_final.svkt").string();
        const bool ok = svkt::save(p.c_str());
        logf("final save %s %s", p.c_str(), ok ? "ok" : "FAILED");
    }
    const svkt::Stats s = svkt::stats();
    const svkt::detail::SlowPathStats sp = svkt::detail::slow_path_stats();
    FILE* f = std::fopen((fs::path(g_out) / "summary_app.json").string().c_str(), "w");
    std::fprintf(f, "{\n \"runtime_s\": %.1f,\n", since_start_s());
    std::fprintf(
        f,
        " \"stats\": {\"events_written\": %llu, \"events_demoted\": %llu, \"events_discarded\": %llu, "
        "\"events_streamed\": %llu, "
        "\"events_dropped_stream\": %llu, \"events_dropped_no_chunk\": %llu, \"events_dropped_reentrant\": %llu, "
        "\"chunks_total\": %llu, \"chunks_free\": %llu, \"threads\": %u, \"fibers\": %u},\n",
        (unsigned long long)s.events_written, (unsigned long long)s.events_demoted,
        (unsigned long long)s.events_discarded, (unsigned long long)s.events_streamed,
        (unsigned long long)s.events_dropped_stream, (unsigned long long)s.events_dropped_no_chunk,
        (unsigned long long)s.events_dropped_reentrant, (unsigned long long)s.chunks_total,
        (unsigned long long)s.chunks_free, s.threads, s.fibers);
    std::fprintf(
        f,
        " \"slow_path\": {\"switches\": %llu, \"self_recycles\": %llu, \"chunks_dropped\": %llu, \"over_100us\": %llu, "
        "\"max_switch_us\": %.1f},\n",
        (unsigned long long)sp.switches, (unsigned long long)sp.self_recycles, (unsigned long long)sp.chunks_dropped,
        (unsigned long long)sp.over_100us, sp.max_switch_ns / 1000.0);
    std::fprintf(
        f,
        " \"app\": {\"frames\": %llu, \"published\": %llu, \"jobs\": %llu, \"queue_drops\": %llu, \"http_ok\": %llu, "
        "\"http_fail\": %llu, \"threads_spawned\": %llu, \"sessions_done\": %llu, \"legacy_done\": %llu, "
        "\"samples_with_chunk_switch\": %llu, \"over100us_with_switch\": %llu, \"over1ms_with_switch\": %llu, "
        "\"over1ms_without_switch\": %llu},\n",
        (unsigned long long)g_frames.load(), (unsigned long long)g_published.load(), (unsigned long long)g_jobs.load(),
        (unsigned long long)g_queue_drops.load(), (unsigned long long)g_http_ok.load(),
        (unsigned long long)g_http_fail.load(), (unsigned long long)g_threads_spawned.load(),
        (unsigned long long)g_sessions_done.load(), (unsigned long long)g_legacy_done.load(),
        (unsigned long long)g_sw_samples.load(), (unsigned long long)g_o100_sw.load(),
        (unsigned long long)g_o1_sw.load(), (unsigned long long)g_o1_nosw.load());
    std::fprintf(f, " \"latency\": {\n");
    for (int c = 0; c < kNumCat; ++c) {
        const Hist& h = g_hist[c];
        const uint64_t n = h.n.load();
        auto pct = [&](double q) -> double {
            const uint64_t want = static_cast<uint64_t>(q * double(n));
            uint64_t acc = 0;
            for (int k = 0; k < 40; ++k) {
                acc += h.b[k].load();
                if (acc > want) return double(1ull << (k + 1));
            }
            return 0;
        };
        std::fprintf(f,
                     "  \"%s\": {\"n\": %llu, \"p50_le_ns\": %.0f, \"p99_le_ns\": %.0f, \"p9999_le_ns\": %.0f, "
                     "\"over100us\": %llu, "
                     "\"over1ms\": %llu, \"max_us\": %.1f, \"buckets\": [",
                     kCatName[c], (unsigned long long)n, pct(0.5), pct(0.99), pct(0.9999),
                     (unsigned long long)h.over100us.load(), (unsigned long long)h.over1ms.load(),
                     double(h.maxns.load()) / 1000.0);
        for (int k = 0; k < 40; ++k) std::fprintf(f, "%s%llu", k ? "," : "", (unsigned long long)h.b[k].load());
        std::fprintf(f, "]}%s\n", c + 1 < kNumCat ? "," : "");
    }
    std::fprintf(f, " },\n \"outliers_1ms\": [\n");
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        for (size_t i = 0; i < g_outliers.size(); ++i)
            std::fprintf(f,
                         "  [%.3f, \"%s\", %.1f, \"cpu_us\", %.1f, \"nvcsw\", %ld, \"nivcsw\", %ld, \"chunk_switch\", "
                         "%d, \"%s\"]%s\n",
                         g_outliers[i].t, kCatName[g_outliers[i].cat], double(g_outliers[i].s.wall) / 1000.0,
                         double(g_outliers[i].s.cpu) / 1000.0, g_outliers[i].s.nv, g_outliers[i].s.niv,
                         g_outliers[i].s.sw ? 1 : 0, g_outliers[i].thread.c_str(),
                         i + 1 < g_outliers.size() ? "," : "");
    }
    std::fprintf(f, " ]\n}\n");
    std::fclose(f);
    logf("summary written; shutdown");
    svkt::shutdown();
    std::fclose(g_mon);
    logf("exit");
    return 0;
}
