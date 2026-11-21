// coroutines: C++20 coroutines traced with SVKT (DESIGN 1.8).
//
// Part 1 — automatic mode: a small thread-pool scheduler and a Task<T> type whose promise derives
// from svkt::coro::TracedPromise. Every coroutine gets its own fiber track, named after its
// coroutine function; ordinary SVKT_ZONEs inside it land on that track no matter which pool thread
// resumes it, and the pool threads show FiberSlices. Arrows: from the zone that created a coroutine
// to its first slice, from a co_await of a Task through that task's completion to the resumption,
// and waker -> wakee where the scheduler calls note_wake().
//
// Part 2 — explicit fibers with a "foreign" (callback-based) task type you cannot change: each
// connection object owns an svkt::Fiber; its steps run on pool threads inside an
// svkt::FiberScope, or record with SVKT_FIBER_ZONE without entering. note_wake() arrows end when
// the fiber is next entered, so note them only for steps that enter it.
//
//   coroutines [--seconds N] [--port P] [--bind ADDR] [--name NAME] [--save FILE]
//              [--workers W] [--no-discovery] [--no-server]
#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include "example_common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <source_location>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void busy_us(double us) {
    const auto end = Clock::now() + std::chrono::duration<double, std::micro>(us);
    while (Clock::now() < end) {
    }
}

// ---------------------------------------------------------------------------------------
// Scheduler: worker threads + a timer thread. Resumes coroutines (or runs callbacks).
// ---------------------------------------------------------------------------------------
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
            std::lock_guard<std::mutex> lk(mu_);
            timers_.emplace(Clock::now() + d, std::move(fn));
        }
        tcv_.notify_one();
    }

    // co_await sched.schedule(): continue on a pool thread.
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

    // co_await sched.sleep(d): resumed by the timer, on a pool thread.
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
        char name[32];
        std::snprintf(name, sizeof name, "pool %d", i);
        svkt::set_thread_name(name);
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
        svkt::set_thread_name("timer");
        std::unique_lock<std::mutex> lk(mu_);
        while (!stop_) {
            if (timers_.empty()) {
                tcv_.wait(lk);
                continue;
            }
            auto it = timers_.begin();
            if (Clock::now() < it->first) {
                tcv_.wait_until(lk, it->first);
                continue;
            }
            auto fn = std::move(it->second);
            timers_.erase(it);
            lk.unlock();
            {
                SVKT_ZONE_L("timer fired", svkt::Level::Detail);
                fn();
            }
            lk.lock();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_, tcv_;
    std::deque<std::function<void()>> q_;
    std::multimap<Clock::time_point, std::function<void()>> timers_;
    bool stop_ = false;
    std::vector<std::thread> workers_;
    std::thread timer_;
};

// ---------------------------------------------------------------------------------------
// Task<T>: lazy, awaitable, symmetric transfer to the awaiting coroutine; traced.
// ---------------------------------------------------------------------------------------
template <class T>
class Task;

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
        static constexpr const char* svkt_name = "task";  // (where the compiler reports no location)
        std::coroutine_handle<> continuation;
        std::exception_ptr ex;
        // One promise type serves every coroutine function, so each coroutine is named after its function: the
        // defaulted argument is evaluated in the coroutine ("db_lookup", "handle_request").
        Task get_return_object(std::source_location loc = std::source_location::current()) {
            this->svkt_set_site(loc);
            return Task(std::coroutine_handle<promise_type>::from_promise(*this));
        }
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
            // Names the awaited coroutine: the mixin then draws co_await -> its completion -> resumption.
            handle svkt_awaited() const noexcept { return h; }
        };
        return A{h_};
    }

private:
    handle h_;
};

// Fire-and-forget root that keeps a Task alive until it completes.
struct Spawn {
    struct promise_type {
        Spawn get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

std::atomic<int> g_inflight{0};
std::atomic<uint64_t> g_completed{0};

Task<int> db_lookup(Scheduler& s, int key) {
    SVKT_ZONE_NAMED(z, "db lookup");
    z.arg("key", key);
    busy_us(150);
    co_await s.sleep(std::chrono::microseconds(500 + (key % 7) * 300));  // I/O wait
    busy_us(100);
    co_return key * 7 % 1000;
}

Task<size_t> handle_request(Scheduler& s, int id) {
    char name[32];
    std::snprintf(name, sizeof name, "request %d", id);
    co_await svkt::coro::rename{name};
    {
        SVKT_ZONE_NAMED(z, "parse");
        z.arg("request", id);
        busy_us(200);
    }
    co_await s.schedule();  // hop to another worker
    int rows = 0;
    {
        SVKT_ZONE("query");  // spans co_await: fine inside a traced coroutine (recorded on its fiber)
        rows += co_await db_lookup(s, id);
        rows += co_await db_lookup(s, id + 1);
    }
    size_t bytes = 0;
    {
        SVKT_ZONE_NAMED(z, "render");
        busy_us(300 + rows % 200);
        bytes = static_cast<size_t>(1000 + rows);
        z.arg("bytes", static_cast<uint64_t>(bytes));
    }
    if (id % 50 == 0) SVKT_MESSAGEF(svkt::Level::Important, "request %d was slow-ish (%d rows)", id, rows);
    co_return bytes;
}

Spawn run_request(Scheduler& s, int id) {
    g_inflight.fetch_add(1);
    co_await s.schedule();
    (void)co_await handle_request(s, id);
    g_completed.fetch_add(1);
    g_inflight.fetch_sub(1);
}

// ---------------------------------------------------------------------------------------
// Part 2: a callback-based state machine (a "foreign" task type) with an explicit fiber.
// ---------------------------------------------------------------------------------------
class LegacyConnection : public std::enable_shared_from_this<LegacyConnection> {
public:
    LegacyConnection(Scheduler& s, int id) : s_(s), id_(id), fiber_(name_for(id)) {}
    static void start(Scheduler& s, int id) {
        auto c = std::make_shared<LegacyConnection>(s, id);
        svkt::coro::note_wake(c->fiber_);
        s.post([c] { c->on_connected(); });
    }

private:
    static std::string name_for(int id) { return "legacy conn " + std::to_string(id); }

    // Every step leaves the fiber (end of the FiberScope block) BEFORE it schedules the next step.
    // A fiber is entered on one thread at a time: if the next step were scheduled inside the
    // scope, another pool thread could start it while this thread still holds the fiber (it only
    // takes a preemption between the post and the end of the scope). That step's FiberScope would
    // then not enter: its zones would land on the pool thread's track and the pending wake-up
    // would never be consumed (an arrow without an end).
    // note_wake() is still called inside the scope, so the arrow starts in this step's zone on
    // the fiber track; nothing can consume it before the step is posted.
    void on_connected() {
        {
            svkt::FiberScope scope(fiber_);  // enter: ordinary zones below record on the fiber
            SVKT_ZONE("handshake");
            busy_us(120);
            svkt::coro::note_wake(fiber_);  // arrow from this step to the next one
        }
        next([self = shared_from_this()] { self->on_data(); }, 400);
    }
    void on_data() {
        bool more = false;
        {
            svkt::FiberScope scope(fiber_);
            SVKT_ZONE_NAMED(z, "read message");
            z.arg("message", messages_);
            busy_us(80);
            more = ++messages_ < 4;
            // on_close() does not enter the fiber, and only entering it (FiberScope, a
            // TracedPromise resumption) consumes a pending note_wake(): a wake-up noted for it
            // would leave an arrow that never ends. So only another on_data() gets one.
            if (more) svkt::coro::note_wake(fiber_);
        }
        if (more) next([self = shared_from_this()] { self->on_data(); }, 250);
        else next([self = shared_from_this()] { self->on_close(); }, 100);
    }
    void on_close() {
        SVKT_FIBER_ZONE(fiber_, "close");  // record on the fiber without entering it
        busy_us(50);
    }
    // Runs fn on a pool thread after delay_us. Call it outside the FiberScope (see above).
    void next(std::function<void()> fn, int delay_us) {
        s_.post_after(std::chrono::microseconds(delay_us),
                      [this, fn = std::move(fn)]() mutable { s_.post(std::move(fn)); });
    }

    Scheduler& s_;
    int id_;
    svkt::Fiber fiber_;
    int messages_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    example::Options o;
    o.workers = 3;
    if (!example::parse(argc, argv, o, " [--workers W]")) return 0;
    example::install_ctrl_c();
    if (!svkt::init(example::make_config(o, "coroutines"))) {
        std::fprintf(stderr, "svkt::init failed\n");
        return 1;
    }
    svkt::set_thread_name("main");
    example::print_startup("coroutines");
    {
        Scheduler sched(std::clamp(o.workers, 1, 32));
        const auto t0 = Clock::now();
        int next_id = 0;
        while (!example::stop_flag().load()) {
            if (o.seconds > 0 && Clock::now() - t0 >= std::chrono::duration<double>(o.seconds)) break;
            {
                SVKT_ZONE("spawn batch");
                for (int i = 0; i < 4; ++i) run_request(sched, next_id++);
                LegacyConnection::start(sched, next_id);
            }
            SVKT_PLOT("requests in flight", g_inflight.load());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        // let everything in flight finish before the scheduler goes away
        for (int i = 0; i < 500 && g_inflight.load() > 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::printf("completed %llu requests\n", static_cast<unsigned long long>(g_completed.load()));
    example::print_stats();
    example::save_and_report(o.save);
    svkt::shutdown();
    return 0;
}
