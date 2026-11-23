// Round-5 client2 fiber-metadata soak: fm_work's workload (R5 fibermeta prototype harness) + ground-truth
// log of every fiber (creation parent/name/t_create, renames, destruction) + periodic svkt::save() and
// in-process connect histories (the server's Streamer) + FiberEnd memory share per tier.
#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif
#include <cstring>
#include "snapshot.hpp"
#include "streamer.hpp"
// R5 fiber-metadata workload: realistic coroutine churn (TracedPromise sessions + child tasks, ~3000 fibers/s),
// R5 fiber-metadata workload: realistic coroutine churn (TracedPromise sessions + child tasks, ~3000 fibers/s),
// FiberScope legacy connections, explicit Fiber churn with random lifetimes, a few long-lived fibers, and
// thread-track load on "camera" threads so every tier ages. At the end it saves while the load still runs.
//
//   fm_work <seconds> <out.svkt> [sessions_per_s=1200] [t0_mib=16] [t1_mib=4] [t2_mib=2] [max_fibers=4096]
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include "core.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef FM_PROTO
#include "snapshot.hpp"
#endif

using Clock = std::chrono::steady_clock;

namespace {

std::atomic<uint64_t> g_fibers_created{0};

// Ground truth (round 5 client2): every fiber's creation (track, parent, t_create bounds, name), renames and
// destruction, written to <out>.truth for analyze_truth.py.
struct TruthRec {
    char kind;  // C create, R rename, D destroy
    uint64_t track, parent, t0, t1;
    std::string name;
};
std::mutex g_truth_mu;
std::vector<TruthRec> g_truth;
void truth(char kind, uint64_t track, uint64_t parent, uint64_t t0, uint64_t t1, std::string_view name) {
    std::lock_guard<std::mutex> lk(g_truth_mu);
    g_truth.push_back({kind, track, parent, t0, t1, std::string(name)});
}
// A fiber created on this thread now gets the thread's current track as its parent.
uint64_t cur_track() { return svkt::detail::current_track(); }
struct TrackedFiber {
    svkt::Fiber f;
    // parent_now is 0 on a thread without a slot yet (set_thread_name does not attach): the Fiber
    // constructor attaches it, and the parent is then the thread's own track, read afterwards.
    explicit TrackedFiber(const std::string& name, uint64_t parent_now, uint64_t t0) : f(name) {
        truth('C', f.track_id(), parent_now ? parent_now : cur_track(), t0, svkt::now_ticks(), name);
    }
    ~TrackedFiber() { truth('D', f.track_id(), 0, svkt::now_ticks(), 0, ""); }
};
inline std::unique_ptr<TrackedFiber> make_fiber(const std::string& name) {
    const uint64_t p = cur_track();
    const uint64_t t0 = svkt::now_ticks();
    return std::make_unique<TrackedFiber>(name, p, t0);
}
std::atomic<int> g_sessions_inflight{0};
std::atomic<int> g_spawned{0};

void busy_us(int us) {
    const auto end = Clock::now() + std::chrono::microseconds(us);
    while (Clock::now() < end) {
    }
}

class Scheduler {
public:
    explicit Scheduler(int threads) {
        for (int i = 0; i < threads; ++i) workers_.emplace_back([this, i] { worker(i); });
        timer_ = std::thread([this] { timer(); });
    }
    ~Scheduler() { stop(); }
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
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

private:
    void worker(int i) {
        svkt::set_thread_name("io " + std::to_string(i));
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                fn = std::move(q_.front());
                q_.pop_front();
            }
            SVKT_ZONE("run task", svkt::Level::Detail);
            fn();
        }
    }
    void timer() {
        svkt::set_thread_name("io timer");
        std::unique_lock<std::mutex> lk(tmu_);
        for (;;) {
            {
                std::lock_guard<std::mutex> g(mu_);
                if (stop_) break;
            }
            if (timers_.empty()) {
                tcv_.wait_for(lk, std::chrono::milliseconds(20));
                continue;
            }
            auto it = timers_.begin();
            if (Clock::now() < it->first) {
                tcv_.wait_until(lk, std::min(it->first, Clock::now() + std::chrono::milliseconds(20)));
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

template <class T>
class Task {
public:
    struct promise_type : svkt::coro::TracedPromise<promise_type>, TaskResult<T> {
        static constexpr const char* svkt_name = "io task";
        std::coroutine_handle<> continuation;
        std::exception_ptr ex;
        promise_type() {
            g_fibers_created.fetch_add(1, std::memory_order_relaxed);
            // (the base TracedPromise constructed the fiber just before: parent = this thread's current track)
            truth('C', this->svkt_fiber().track_id(), cur_track(), 0, svkt::now_ticks(), "io task");
        }
        ~promise_type() { truth('D', this->svkt_fiber().track_id(), 0, svkt::now_ticks(), 0, ""); }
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
    SVKT_ZONE("db query").arg("key", key);
    busy_us(5);
    co_await s.sleep(std::chrono::microseconds(1000 + (key % 5) * 1000));
    if (key % 97 == 0) throw std::runtime_error("db timeout");
    co_return key * 3;
}

Task<int> tiny_task(Scheduler& s) {
    co_await s.schedule();
    co_return 1;
}
Spawn run_tiny(Scheduler& s) {
    co_await s.schedule();
    (void)co_await tiny_task(s);
}

Task<int> session(Scheduler& s, int id, int rounds, unsigned seed) {
    char name[32];
    std::snprintf(name, sizeof name, "session %d", id);
    co_await svkt::coro::rename{name};
    truth('R', cur_track(), 0, svkt::now_ticks(), 0, name);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> sl(1000, 20000);
    int total = 0;
    for (int r = 0; r < rounds; ++r) {
        co_await s.sleep(std::chrono::microseconds(sl(rng)));
        {
            SVKT_ZONE("rx").args("round", r, "bytes", 100 + r * 10);
            {
                SVKT_ZONE("parse");
                busy_us(2);
            }
        }
        if (r % 4 == 3) {
            try {
                total += co_await db_query(s, id * 31 + r);
            } catch (const std::exception&) {
                SVKT_MESSAGE(svkt::Level::Important, "db timeout");
            }
        }
        if (id % 10 == 0 && r == rounds - 1) {
            SVKT_ZONE("commit", svkt::Level::Important);
            busy_us(2);
        }
        if (r % 6 == 5) co_await s.schedule();
    }
    co_return total;
}

Spawn run_session(Scheduler& s, int id, int rounds, unsigned seed) {
    g_sessions_inflight.fetch_add(1);
    co_await s.schedule();
    (void)co_await session(s, id, rounds, seed);
    g_sessions_inflight.fetch_sub(1);
}

class LegacyConnection : public std::enable_shared_from_this<LegacyConnection> {
public:
    LegacyConnection(Scheduler& s, int id) : s_(s), tf_(make_fiber("legacy " + std::to_string(id))), fiber_(tf_->f) {
        g_fibers_created.fetch_add(1, std::memory_order_relaxed);
    }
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
        {
            svkt::FiberScope scope(fiber_);
            SVKT_ZONE("handshake");
            busy_us(3);
            svkt::coro::note_wake(fiber_);
        }
        next([self = shared_from_this()] { self->on_data(); }, 2000);
    }
    void on_data() {
        bool more = false;
        {
            svkt::FiberScope scope(fiber_);
            SVKT_ZONE("read message").arg("message", messages_);
            busy_us(2);
            more = ++messages_ < 4;
            if (more) svkt::coro::note_wake(fiber_);
        }
        if (more) next([self = shared_from_this()] { self->on_data(); }, 3000);
        else next([self = shared_from_this()] { self->on_close(); }, 1000);
    }
    void on_close() { SVKT_FIBER_ZONE(fiber_, "close"); }
    // Runs fn on a pool thread after delay_us. Call it outside the FiberScope (see above).
    void next(std::function<void()> fn, int delay_us) {
        s_.post_after(std::chrono::microseconds(delay_us),
                      [this, fn = std::move(fn)]() mutable { s_.post(std::move(fn)); });
    }
    Scheduler& s_;
    std::unique_ptr<TrackedFiber> tf_;
    svkt::Fiber& fiber_;
    int messages_ = 0;
};

}  // namespace

namespace {
size_t peak_rss_mb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    return pmc.PeakWorkingSetSize >> 20;
#else
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<size_t>(ru.ru_maxrss) >> 10;
#endif
}
size_t cur_rss_mb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    return pmc.WorkingSetSize >> 20;
#else
    long rss = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        long a = 0;
        if (std::fscanf(f, "%ld %ld", &a, &rss) != 2) rss = 0;
        std::fclose(f);
    }
    return static_cast<size_t>(rss) * 4096 >> 20;
#endif
}

// FiberEnd share of retained bytes per tier (and of fiber-referencing data).
void tier_stats(FILE* out) {
    using namespace svkt::detail;
    Snapshot snap;
    take_snapshot(snap);
    uint64_t tb[8] = {}, eb[8] = {}, fb[8] = {}, en[8] = {};
    for (const SnapChunk& c : snap.chunks) {
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
            off += v.size;
            tb[c.tier] += v.size;
            if (v.kind == rec::kRecFiberEnd) {
                eb[c.tier] += v.size;
                ++en[c.tier];
            } else if (is_fiber_track(v.track) || v.kind == static_cast<uint8_t>(svkt::proto::Rec::FiberSlice)) {
                fb[c.tier] += v.size;
            }
        }
    }
    for (int k = 0; k < 3; ++k)
        std::fprintf(out,
                     "TIER %d retained %8.2f MiB  fiber-ref records %6.2f MiB  FiberEnd %6.3f MiB (%llu) = %.2f%% of "
                     "tier, %.2f%% of fiber data\n",
                     k, tb[k] / 1048576.0, fb[k] / 1048576.0, eb[k] / 1048576.0, (unsigned long long)en[k],
                     tb[k] ? 100.0 * eb[k] / tb[k] : 0.0, (fb[k] + eb[k]) ? 100.0 * eb[k] / (fb[k] + eb[k]) : 0.0);
}

// Writes framed stream messages (u32 size + message) as a .svkt file (header + u32 stream id 0 per message).
void write_stream_file(const std::string& path, const std::vector<uint8_t>& stream) {
    std::vector<uint8_t> out;
    svkt::proto::write_file_header(out);
    size_t off = 0;
    while (stream.size() - off >= 4) {
        uint32_t size;
        std::memcpy(&size, stream.data() + off, 4);
        if (stream.size() - off - 4 < size) break;
        const uint32_t sid = 0;
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(&sid), reinterpret_cast<const uint8_t*>(&sid) + 4);
        out.insert(out.end(), stream.begin() + static_cast<ptrdiff_t>(off),
                   stream.begin() + static_cast<ptrdiff_t>(off + 4 + size));
        off += 4 + size;
    }
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
}
}  // namespace

//   fm_soak <seconds> <out_prefix> [sessions_per_s=1200] [t0_mib=64] [t1_mib=16] [t2_mib=8] [max_fibers=4096]
//           [save_every_s=10] [tiny_per_s=0] [workers=4]
int main(int argc, char** argv) {
    const double secs = argc > 1 ? std::atof(argv[1]) : 60;
    const std::string prefix = argc > 2 ? argv[2] : "fm_soak";
    const int sess_rate = argc > 3 ? std::atoi(argv[3]) : 1200;
    const uint64_t t0m = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 64;
    const uint64_t t1m = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 16;
    const uint64_t t2m = argc > 6 ? std::strtoull(argv[6], nullptr, 10) : 8;
    const uint32_t maxf = argc > 7 ? static_cast<uint32_t>(std::atoi(argv[7])) : 4096;
    const double save_every = argc > 8 ? std::atof(argv[8]) : 10;
    const int tiny_rate = argc > 9 ? std::atoi(argv[9]) : 0;
    const int workers = argc > 10 ? std::atoi(argv[10]) : 4;

    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.max_fibers = maxf;
    cfg.tiers = {
        {t0m << 20, svkt::Level::Detail}, {t1m << 20, svkt::Level::Normal}, {t2m << 20, svkt::Level::Important}};
    if (!svkt::init(cfg)) {
        std::printf("init failed\n");
        return 1;
    }
    svkt::register_thread("main");  // (the ground truth's parent of the pool fibers is this thread's track)
    FILE* saves = std::fopen((prefix + ".saves").c_str(), "w");
    std::atomic<bool> stop{false};
    Scheduler sched(workers);

    std::vector<std::unique_ptr<TrackedFiber>> pool;
    for (int i = 0; i < 50; ++i) pool.push_back(make_fiber("pool conn " + std::to_string(i)));
    std::thread pool_thread([&] {
        svkt::set_thread_name("pool");
        int k = 0;
        while (!stop.load()) {
            svkt::FiberScope sc(pool[static_cast<size_t>(k++ % 50)]->f);
            SVKT_ZONE("pool work");
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    std::vector<std::thread> cams;
    for (int c = 0; c < 4; ++c)
        cams.emplace_back([&, c] {
            svkt::set_thread_name("camera " + std::to_string(c));
            uint64_t n = 0;
            while (!stop.load()) {
                SVKT_ZONE("frame", svkt::Level::Important);
                for (int i = 0; i < 20; ++i) {
                    SVKT_ZONE("tile", svkt::Level::Detail);
                    for (int j = 0; j < 4; ++j) {
                        SVKT_ZONE("kernel", svkt::Level::Detail);
                    }
                }
                {
                    SVKT_ZONE("stage", svkt::Level::Normal);
                }
                if (++n % 4 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

    std::vector<std::thread> churn;
    for (int k = 0; k < 2; ++k)
        churn.emplace_back([&, k] {
            svkt::set_thread_name("churn " + std::to_string(k));
            std::mt19937 rng(static_cast<unsigned>(k + 1));
            std::uniform_int_distribution<int> life_ms(5, 1500);
            std::multimap<Clock::time_point, std::unique_ptr<TrackedFiber>> live;
            int id = 0;
            while (!stop.load()) {
                for (int i = 0; i < 4; ++i) {
                    auto f = make_fiber("conn " + std::to_string(k) + "/" + std::to_string(id++));
                    g_fibers_created.fetch_add(1, std::memory_order_relaxed);
                    {
                        SVKT_FIBER_ZONE(f->f, "rx");
                    }
                    live.emplace(Clock::now() + std::chrono::milliseconds(life_ms(rng)), std::move(f));
                }
                for (auto& [t, f] : live) {
                    if (rng() % 8 == 0) {
                        SVKT_FIBER_ZONE(f->f, "poll");
                    }
                }
                while (!live.empty() && live.begin()->first <= Clock::now()) live.erase(live.begin());
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });

    std::thread spawner([&] {
        svkt::set_thread_name("spawner");
        std::mt19937 rng(7);
        std::uniform_int_distribution<int> rounds(2, 10);
        int id = 0, lid = 0;
        auto next = Clock::now();
        const auto period = std::chrono::milliseconds(10);  // 100 batches/s
        while (!stop.load()) {
            const int batch = sess_rate / 100;
            for (int i = 0; i < batch; ++i) {
                if (g_sessions_inflight.load() < 20000) {
                    run_session(sched, id, rounds(rng), static_cast<unsigned>(id));
                    g_spawned.fetch_add(1);
                }
                ++id;
            }
            for (int i = 0; i < tiny_rate / 100; ++i) run_tiny(sched);
            if (sess_rate) LegacyConnection::start(sched, lid++);
            next += period;
            std::this_thread::sleep_until(next);
        }
    });

    const auto ts = Clock::now();
    int nsave = 0;
    const auto every = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(save_every));
    const Clock::time_point t_stop =
        ts + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(secs));
    Clock::time_point next_save = ts + every;
    size_t rss_before_saves = cur_rss_mb();
    while (Clock::now() < t_stop) {
        std::this_thread::sleep_until(std::min(next_save, t_stop));
        if (Clock::now() < next_save) break;
        next_save += every;
        ++nsave;
        // native save
        {
            const std::string p = prefix + "_s" + std::to_string(nsave) + ".svkt";
            const uint64_t a = svkt::now_ticks();
            const auto w0 = Clock::now();
            const bool ok = svkt::save(p.c_str());
            const uint64_t b = svkt::now_ticks();
            std::fprintf(saves, "%s %llu %llu\n", p.c_str(), (unsigned long long)a, (unsigned long long)b);
            std::printf("save %s ok=%d %.0f ms rss %zu MiB peak %zu MiB\n", p.c_str(), ok ? 1 : 0,
                        std::chrono::duration<double, std::milli>(Clock::now() - w0).count(), cur_rss_mb(),
                        peak_rss_mb());
        }
        // connect history (the server's streamer, in process)
        {
            const std::string p = prefix + "_h" + std::to_string(nsave) + ".svkt";
            svkt::detail::Streamer st(*svkt::detail::G());
            const uint64_t a = svkt::now_ticks();
            const auto w0 = Clock::now();
            st.start(0);
            std::vector<uint8_t> all;
            size_t peak_out = 0;
            while (st.in_history()) {
                st.pump(4u << 20);
                peak_out = std::max(peak_out, st.out().size());
                all.insert(all.end(), st.out().begin(), st.out().end());
                st.out().clear();
            }
            const uint64_t b = svkt::now_ticks();
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - w0).count();
            std::fprintf(saves, "%s %llu %llu\n", p.c_str(), (unsigned long long)a, (unsigned long long)b);
            write_stream_file(p, all);
            // live part: ~1 s of passes with track maintenance, written separately (names only are checked)
            std::vector<uint8_t> live;
            const auto lend = Clock::now() + std::chrono::seconds(1);
            int pass = 0;
            while (Clock::now() < lend) {
                st.pump(4u << 20);
                if (++pass % 10 == 0) st.track_maintenance();
                live.insert(live.end(), st.out().begin(), st.out().end());
                st.out().clear();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            // (as the stream would continue: one more pass + maintenance, so the cut-off is not mid-cycle)
            st.pump(4u << 20);
            st.track_maintenance();
            st.pump(4u << 20);
            st.track_maintenance();
            live.insert(live.end(), st.out().begin(), st.out().end());
            st.out().clear();
            const std::string pl = prefix + "_l" + std::to_string(nsave) + ".svkt";
            all.insert(all.end(), live.begin(), live.end());
            write_stream_file(pl, all);
            std::printf("history %s %.0f ms, %zu bytes, rss %zu MiB peak %zu MiB\n", p.c_str(), ms, all.size(),
                        cur_rss_mb(), peak_rss_mb());
            st.stop();
        }
        tier_stats(stdout);
        std::fflush(stdout);
    }
    const double el = std::chrono::duration<double>(Clock::now() - ts).count();
    const svkt::Stats s = svkt::stats();
    svkt::detail::Global* g = svkt::detail::G();
    std::printf(
        "elapsed %.1f s fibers_created %llu (%.0f/s) alive %u untracked %u fiber_meta_lost %llu events_written %llu "
        "dropped %llu\n",
        el, (unsigned long long)g_fibers_created.load(), double(g_fibers_created.load()) / el, s.fibers,
        g->untracked_fibers.load(), (unsigned long long)g->fiber_meta_lost.load(), (unsigned long long)s.events_written,
        (unsigned long long)s.events_dropped_no_chunk);
    std::printf("rss before saves %zu MiB, peak %zu MiB\n", rss_before_saves, peak_rss_mb());
    std::fflush(stdout);
    stop.store(true);
    spawner.join();
    for (auto& t : churn) t.join();
    for (auto& t : cams) t.join();
    pool_thread.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sched.stop();
    pool.clear();
    std::fclose(saves);
    {
        std::lock_guard<std::mutex> lk(g_truth_mu);
        FILE* f = std::fopen((prefix + ".truth").c_str(), "w");
        for (const TruthRec& r : g_truth)
            std::fprintf(f, "%c %llu %llu %llu %llu %s\n", r.kind, (unsigned long long)r.track,
                         (unsigned long long)r.parent, (unsigned long long)r.t0, (unsigned long long)r.t1,
                         r.name.c_str());
        std::fclose(f);
        std::printf("truth records %zu\n", g_truth.size());
    }
    svkt::shutdown();
    return 0;
}
