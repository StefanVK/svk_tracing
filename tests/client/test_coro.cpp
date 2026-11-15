// Coroutine support (DESIGN 1.8, include/svkt/coro.hpp): TracedPromise with a thread-hopping
// scheduler (resumption on other threads, symmetric transfer, inline resumption, await_suspend
// returning false / throwing, frames destroyed while suspended), FiberScope, waker flows.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <svkt/coro.hpp>

#include "core.hpp"
#include "test_common.hpp"

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace svkt_test;
namespace proto = svkt::proto;
using svkt::coro::TracedPromise;
using svkt::coro::TracedPromiseBase;

namespace {

void ensure_init() {
    static bool ok = [] {
        svkt::Config c = test_config();
        c.process_name = "svkt_coro_test";
        c.tiers = {{32ull << 20, svkt::Level::Detail}};
        c.max_threads = 64;
        c.max_fibers = 1024;
        return svkt::init(c);
    }();
    REQUIRE(ok);
}

// ---------------------------------------------------------------------------------------
// A small thread pool executor (any executor works; this one hops threads on every schedule()).
// ---------------------------------------------------------------------------------------
class Pool {
public:
    explicit Pool(int n) {
        for (int i = 0; i < n; ++i)
            threads_.emplace_back([this, i] {
                char name[32];
                std::snprintf(name, sizeof name, "pool worker %d", i);
                svkt::set_thread_name(name);
                for (;;) {
                    std::coroutine_handle<> h;
                    {
                        std::unique_lock<std::mutex> lk(mu_);
                        cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                        if (q_.empty()) return;
                        h = q_.front();
                        q_.pop_front();
                    }
                    SVKT_ZONE("worker_run");
                    h.resume();
                }
            });
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_) t.join();
    }
    void post(std::coroutine_handle<> h) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            q_.push_back(h);
        }
        cv_.notify_one();
    }
    struct Schedule {
        Pool* p;
        bool await_ready() const noexcept { return false; }
        template <class P>
        void await_suspend(std::coroutine_handle<P> h) {
            if constexpr (std::is_base_of_v<TracedPromiseBase, P>) svkt::coro::note_wake(h);
            p->post(h);
        }
        void await_resume() const noexcept {}
    };
    Schedule schedule() { return {this}; }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::coroutine_handle<>> q_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

// ---------------------------------------------------------------------------------------
// Lazy task with symmetric transfer to its continuation.
// ---------------------------------------------------------------------------------------
class Task {
public:
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "task";
        std::coroutine_handle<> continuation;
        std::exception_ptr ex;
        Task get_return_object() { return Task(std::coroutine_handle<promise_type>::from_promise(*this)); }
        void return_void() noexcept {}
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
    Task& operator=(Task&&) = delete;
    ~Task() {
        if (h_) h_.destroy();
    }
    auto operator co_await() && noexcept {
        struct A {
            handle h;
            bool await_ready() const noexcept { return !h || h.done(); }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> c) noexcept {
                h.promise().continuation = c;
                return h;  // symmetric transfer: start the child on this thread
            }
            void await_resume() const {
                if (h.promise().ex) std::rethrow_exception(h.promise().ex);
            }
        };
        return A{h_};
    }
    handle get() const { return h_; }
    void start() { h_.resume(); }

private:
    handle h_;
};

// Fire-and-forget root (plain promise, not traced): awaits a Task and counts completion.
struct Detached {
    struct promise_type {
        Detached get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

// Traced fire-and-forget: initial and final suspend_never (frame self-destroys).
struct TracedDetached {
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "traced detached";
        TracedDetached get_return_object() noexcept { return {}; }
        std::suspend_never svkt_initial_suspend() noexcept { return {}; }
        std::suspend_never svkt_final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

std::atomic<int> g_done{0};

Detached run_root(Task t) {
    co_await std::move(t);
    g_done.fetch_add(1);
}

void spin_us(int us) {
    const uint64_t t0 = svkt::now_ticks();
    const double npt = svkt::ns_per_tick();
    while (static_cast<double>(svkt::now_ticks() - t0) * npt < us * 1000.0) {
    }
}

std::atomic<uint64_t> g_bad_track{0};

Task child(Pool& pool) {
    SVKT_ZONE("child_work");
    spin_us(5);
    co_await pool.schedule();
    spin_us(5);
}

Task hopper(Pool& pool, int id, int hops) {
    char name[32];
    std::snprintf(name, sizeof name, "hopper %d", id);
    co_await svkt::coro::rename{name};
    for (int i = 0; i < hops; ++i) {
        {
            SVKT_ZONE("hop_work");
            spin_us(3);
        }
        co_await pool.schedule();
    }
    {
        // a thread-style zone across co_await is fine in traced mode: it lives on the fiber
        SVKT_ZONE("span_zone");
        co_await pool.schedule();
        spin_us(2);
    }
    co_await child(pool);
}

std::vector<const Zone*> zones_named(const File& f, const std::string& n) {
    std::vector<const Zone*> v;
    for (const auto& z : f.zones)
        if (f.name_of(z) == n) v.push_back(&z);
    return v;
}

bool is_fiber(const File& f, uint64_t track) {
    auto it = f.tracks.find(track);
    return it != f.tracks.end() && it->second.kind == static_cast<uint8_t>(proto::TrackKind::Fiber);
}

// ---------------------------------------------------------------------------------------
// Special awaiters
// ---------------------------------------------------------------------------------------
struct InlineResume {  // resumes the coroutine inside await_suspend (nested on this thread)
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) { h.resume(); }
    int await_resume() const noexcept { return 1; }
};
struct ResumeFalse {  // await_suspend returns false: continue immediately
    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<>) const noexcept { return false; }
    int await_resume() const noexcept { return 2; }
};
struct Ready {
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 3; }
};
struct Throws {
    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<>) const { throw std::runtime_error("await_suspend failed"); }
    int await_resume() const noexcept { return 4; }
};
struct HasCoAwait {  // awaitable via member operator co_await returning an awaiter by value
    int v;
    Ready operator co_await() const noexcept { return {}; }
};
// A one-shot event: set() resumes the waiter on the setting thread (inline).
struct Event {
    std::coroutine_handle<> waiter;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept { waiter = h; }
    void await_resume() const noexcept {}
};

std::vector<uint64_t> g_observed;  // current_track() as seen inside the coroutine

Task special_awaiters(uint64_t* fiber_track, int* sum, bool* caught) {
    *fiber_track = svkt::detail::current_track();
    g_observed.push_back(svkt::detail::current_track());
    {
        SVKT_ZONE("sa_zone");
        *sum += co_await InlineResume{};
        g_observed.push_back(svkt::detail::current_track());
        *sum += co_await ResumeFalse{};
        g_observed.push_back(svkt::detail::current_track());
        *sum += co_await Ready{};
        g_observed.push_back(svkt::detail::current_track());
        *sum += co_await HasCoAwait{5};
        Ready lvalue_awaiter;
        *sum += co_await lvalue_awaiter;
        try {
            *sum += co_await Throws{};
        } catch (const std::runtime_error&) {
            *caught = true;
        }
        g_observed.push_back(svkt::detail::current_track());
    }
}

}  // namespace

TEST_CASE("traced coroutines hop threads: zones on fiber tracks, slices, waker flows") {
    ensure_init();
    constexpr int kTasks = 48, kHops = 8;
    g_done = 0;
    {
        Pool pool(4);
        {
            SVKT_ZONE("spawn_all");
            for (int i = 0; i < kTasks; ++i) run_root(hopper(pool, i, kHops));
        }
        for (int i = 0; i < 2000 && g_done.load() < kTasks; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(g_done.load() == kTasks);
    }
    // the main thread's context is its own again
    CHECK_FALSE(svkt::detail::is_fiber_track(svkt::detail::current_track()));

    File f = save_and_load("coro_hop.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(f.undefined_refs == 0);

    std::map<uint64_t, std::string> hopper_tracks;
    for (const auto& kv : f.tracks)
        if (kv.second.kind == static_cast<uint8_t>(proto::TrackKind::Fiber) && kv.second.name.rfind("hopper ", 0) == 0)
            hopper_tracks[kv.first] = kv.second.name;
    CHECK(hopper_tracks.size() == kTasks);

    auto hop = zones_named(f, "hop_work");
    CHECK(hop.size() == static_cast<size_t>(kTasks * kHops));
    for (const Zone* z : hop) {
        CHECK(hopper_tracks.count(z->track) == 1);
        CHECK(z->depth == 1);  // under the lifetime zone
        CHECK((z->flags & proto::flags::CrossContext) == 0);
    }
    auto span = zones_named(f, "span_zone");
    CHECK(span.size() == static_cast<size_t>(kTasks));
    for (const Zone* z : span) {
        CHECK(hopper_tracks.count(z->track) == 1);
        CHECK(z->depth == 1);
        CHECK((z->flags & proto::flags::CrossContext) == 0);
    }
    // children: own fiber track, parent = the hopper's fiber
    auto cw = zones_named(f, "child_work");
    CHECK(cw.size() == static_cast<size_t>(kTasks));
    for (const Zone* z : cw) {
        REQUIRE(is_fiber(f, z->track));
        CHECK(f.tracks.at(z->track).name == "task");
        CHECK(hopper_tracks.count(f.tracks.at(z->track).parent) == 1);
        CHECK(z->depth == 1);
    }
    // lifetime zones: depth 0, named after the fiber, enclosing the fiber's zones
    std::map<uint64_t, const Zone*> life;
    for (const auto& z : f.zones)
        if (hopper_tracks.count(z.track) && z.depth == 0) life[z.track] = &z;
    CHECK(life.size() == static_cast<size_t>(kTasks));
    for (const auto& kv : life) CHECK(f.name_of(*kv.second) == hopper_tracks[kv.first]);
    for (const Zone* z : hop) {
        auto it = life.find(z->track);
        REQUIRE(it != life.end());
        CHECK(z->t0 >= it->second->t0);
        CHECK(z->t1 <= it->second->t1);
    }
    // FiberSlices: each hopper ran on several OS threads, slices of one fiber never overlap
    std::map<uint64_t, std::set<uint64_t>> threads_of;
    std::map<uint64_t, std::vector<std::pair<uint64_t, uint64_t>>> slices_of;
    for (const auto& s : f.slices) {
        CHECK_FALSE(is_fiber(f, s.track));
        threads_of[s.fiber].insert(s.track);
        slices_of[s.fiber].push_back({s.t0, s.t1});
    }
    size_t multi = 0;
    for (const auto& kv : hopper_tracks) {
        multi += threads_of[kv.first].size() >= 2;
        auto v = slices_of[kv.first];
        std::sort(v.begin(), v.end());
        for (size_t i = 1; i < v.size(); ++i) CHECK(v[i].first >= v[i - 1].second);
        CHECK(v.size() >= static_cast<size_t>(kHops));
    }
    CHECK(multi >= static_cast<size_t>(kTasks) / 2);
    // worker zones stay on thread tracks; slices on workers nest inside them (depth 1)
    for (const Zone* z : zones_named(f, "worker_run")) {
        CHECK_FALSE(is_fiber(f, z->track));
        CHECK(z->depth == 0);
    }
    size_t worker_slices = 0;
    for (const auto& s : f.slices)
        if (f.track_name(s.track).rfind("pool worker", 0) == 0) {
            ++worker_slices;
            CHECK(s.depth == 1);
        }
    CHECK(worker_slices > 0);
    // waker flows: begin on the poster (thread), end on the resumed fiber
    std::map<uint64_t, std::pair<int, int>> flows;
    for (const auto& fl : f.flows) {
        if (fl.phase == 1) {
            ++flows[fl.id].first;
            CHECK_FALSE(is_fiber(f, fl.track));
        } else if (fl.phase == 3) {
            ++flows[fl.id].second;
            CHECK(is_fiber(f, fl.track));
        }
    }
    size_t matched = 0;
    for (const auto& kv : flows) matched += kv.second.first == 1 && kv.second.second == 1;
    CHECK(matched >= static_cast<size_t>(kTasks * kHops));
}

TEST_CASE("inline resumption, await_suspend returning false or throwing, ready and lvalue awaiters") {
    ensure_init();
    const uint64_t main_track = svkt::detail::current_track();
    uint64_t fiber_track = 0;
    int sum = 0;
    bool caught = false;
    g_observed.clear();
    {
        Task t = special_awaiters(&fiber_track, &sum, &caught);
        t.start();
        REQUIRE(t.get().done());
    }
    CHECK(sum == 1 + 2 + 3 + 3 + 3);
    CHECK(caught);
    CHECK(svkt::detail::is_fiber_track(fiber_track));
    for (uint64_t tr : g_observed) CHECK(tr == fiber_track);
    CHECK(svkt::detail::current_track() == main_track);
    {
        SVKT_ZONE("after_special");
    }
    File f = save_and_load("coro_special.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    auto z = zones_named(f, "sa_zone");
    REQUIRE(z.size() == 1);
    CHECK(z[0]->track == fiber_track);
    CHECK((z[0]->flags & proto::flags::CrossContext) == 0);
    auto a = zones_named(f, "after_special");
    REQUIRE(a.size() == 1);
    CHECK(a[0]->track == main_track);
}

TEST_CASE("frames destroyed while suspended, traced detached coroutines, destruction on another thread") {
    ensure_init();
    const uint64_t main_track = svkt::detail::current_track();
    Event ev;
    uint64_t suspended_track = 0;
    {
        auto waiter = [](Event& e, uint64_t* tr) -> Task {
            *tr = svkt::detail::current_track();
            SVKT_ZONE("before_wait");
            co_await e;  // never resumed
            SVKT_ZONE("never_reached");
        };
        Task t = waiter(ev, &suspended_track);
        t.start();
        CHECK(ev.waiter);
        CHECK_FALSE(t.get().done());
        CHECK(svkt::detail::current_track() == main_track);
        // destroy the suspended frame on another thread
        std::thread([tt = std::move(t)]() mutable { Task dead = std::move(tt); }).join();
    }
    CHECK(svkt::detail::is_fiber_track(suspended_track));

    // initial/final suspend_never: runs immediately on this thread, self-destroys at the end
    std::atomic<bool> finished{false};
    {
        Pool pool(2);
        auto td = [](Pool& p, std::atomic<bool>& fin) -> TracedDetached {
            SVKT_ZONE("td_first");
            co_await p.schedule();
            SVKT_ZONE("td_second");
            fin = true;
        };
        td(pool, finished);
        CHECK(svkt::detail::current_track() == main_track);
        for (int i = 0; i < 1000 && !finished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        REQUIRE(finished.load());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    File f = save_and_load("coro_destroy.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    CHECK(zones_named(f, "never_reached").empty());
    auto bw = zones_named(f, "before_wait");
    REQUIRE(bw.size() == 1);
    CHECK(bw[0]->track == suspended_track);
    CHECK(f.track_end.count(suspended_track) == 1);  // fiber ended with its frame
    auto first = zones_named(f, "td_first");
    auto second = zones_named(f, "td_second");
    REQUIRE(first.size() == 1);
    REQUIRE(second.size() == 1);
    CHECK(first[0]->track == second[0]->track);
    CHECK(is_fiber(f, first[0]->track));
    CHECK(f.tracks.at(first[0]->track).name == "traced detached");
    // its lifetime zone ended at final_suspend (suspend_never path)
    bool life = false;
    for (const auto& z : f.zones)
        life = life || (z.track == first[0]->track && z.depth == 0 && f.name_of(z) == "traced detached");
    CHECK(life);
}

TEST_CASE("FiberScope, explicit fiber zones, concurrent entrant, note_wake") {
    ensure_init();
    svkt::Fiber fiber("manual fiber");
    REQUIRE(fiber.track_id() != 0);
    {
        SVKT_ZONE("poster_zone");
        svkt::coro::note_wake(fiber);
    }
    std::atomic<bool> a_in{false}, b_done{false};
    Latch release;
    uint64_t a_track = 0, b_track = 0;
    std::thread a([&] {
        svkt::register_thread("scope thread A");
        a_track = svkt::detail::current_track();
        svkt::FiberScope s(fiber);
        CHECK(s.entered());
        CHECK(svkt::detail::current_track() == fiber.track_id());
        {
            SVKT_ZONE("in_scope_a");
        }
        a_in = true;
        release.wait();
    });
    while (!a_in) std::this_thread::yield();
    std::thread b([&] {
        svkt::register_thread("scope thread B");
        b_track = svkt::detail::current_track();
        {
            svkt::FiberScope s(fiber);  // held by A: not entered, records on B's own track
            CHECK_FALSE(s.entered());
            SVKT_ZONE("in_scope_b");
        }
        {
            SVKT_FIBER_ZONE(fiber, "explicit_fiber_zone");
        }  // baseline API: always on the fiber
        b_done = true;
    });
    b.join();
    release.open();
    a.join();
    File f = save_and_load("coro_scope.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    auto za = zones_named(f, "in_scope_a");
    auto zb = zones_named(f, "in_scope_b");
    auto ze = zones_named(f, "explicit_fiber_zone");
    REQUIRE(za.size() == 1);
    REQUIRE(zb.size() == 1);
    REQUIRE(ze.size() == 1);
    CHECK(za[0]->track == fiber.track_id());
    CHECK(zb[0]->track == b_track);
    CHECK(ze[0]->track == fiber.track_id());
    bool slice_a = false;
    for (const auto& s : f.slices) slice_a = slice_a || (s.track == a_track && s.fiber == fiber.track_id());
    CHECK(slice_a);
    // note_wake: begin bound to the poster's zone (main thread), end on the fiber at its next
    // entry (thread A)
    const uint64_t main_track = svkt::detail::current_track();
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> ends;  // flow id -> (begin track, end track)
    for (const auto& fl : f.flows) {
        if (fl.phase == 1) ends[fl.id].first = fl.track;
        if (fl.phase == 3) ends[fl.id].second = fl.track;
    }
    bool pair = false;
    for (const auto& kv : ends) pair = pair || (kv.second.first == main_track && kv.second.second == fiber.track_id());
    CHECK(pair);
}

namespace {
// Generator: co_yield goes through TracedPromise::yield_value (svkt_yield_value hook).
class Gen {
public:
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "generator";
        int value = 0;
        Gen get_return_object() { return Gen(std::coroutine_handle<promise_type>::from_promise(*this)); }
        std::suspend_always svkt_yield_value(int v) noexcept {
            value = v;
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
    explicit Gen(std::coroutine_handle<promise_type> h) : h_(h) {}
    Gen(Gen&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    ~Gen() {
        if (h_) h_.destroy();
    }
    bool next() {
        h_.resume();
        return !h_.done();
    }
    int value() const { return h_.promise().value; }

private:
    std::coroutine_handle<promise_type> h_;
};

Gen counter_gen(int n) {
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE("gen_step");
        co_yield i * 10;
    }
}
}  // namespace

TEST_CASE("co_yield: generator resumed from different threads") {
    ensure_init();
    Gen g = counter_gen(6);
    std::vector<int> got;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(g.next());
        got.push_back(g.value());
        CHECK_FALSE(svkt::detail::is_fiber_track(svkt::detail::current_track()));
    }
    std::thread t([&] {
        while (g.next()) got.push_back(g.value());
    });
    t.join();
    CHECK(got == std::vector<int>{0, 10, 20, 30, 40, 50});
    File f = save_and_load("coro_gen.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    auto steps = zones_named(f, "gen_step");
    REQUIRE(steps.size() == 6);
    std::set<uint64_t> tracks;
    for (const Zone* z : steps) {
        tracks.insert(z->track);
        CHECK(z->depth == 1);
        CHECK((z->flags & proto::flags::CrossContext) == 0);
    }
    REQUIRE(tracks.size() == 1);
    const uint64_t ft = *tracks.begin();
    CHECK(is_fiber(f, ft));
    CHECK(f.tracks.at(ft).name == "generator");
    std::set<uint64_t> slice_threads;
    for (const auto& s : f.slices)
        if (s.fiber == ft) slice_threads.insert(s.track);
    CHECK(slice_threads.size() == 2);  // main thread and t
}

namespace {
// Lazy task whose unhandled_exception() rethrows (common for synchronous / lazily started tasks):
// final_suspend() is then never evaluated, so the fiber is still entered when the exception
// reaches the resumer.
struct RethrowTask {
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "rethrower";
        RethrowTask get_return_object() {
            return RethrowTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        void return_void() noexcept {}
        void unhandled_exception() { throw; }
    };
    std::coroutine_handle<promise_type> h;
    explicit RethrowTask(std::coroutine_handle<promise_type> hh) : h(hh) {}
    RethrowTask(RethrowTask&& o) noexcept : h(std::exchange(o.h, {})) {}
    ~RethrowTask() {
        if (h) h.destroy();
    }
};

struct Hop {  // suspends; resumed explicitly by the test
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

RethrowTask rethrower(uint64_t* track, bool hop, Pool*) {
    *track = svkt::detail::current_track();
    if (hop) co_await Hop{};
    {
        SVKT_ZONE("before_throw");
    }
    throw std::runtime_error("boom");
}
}  // namespace

TEST_CASE("exception escaping through a rethrowing unhandled_exception(): the thread leaves the fiber") {
    ensure_init();
    svkt::register_thread("rethrow main");
    const uint64_t main_track = svkt::detail::current_track();
    REQUIRE_FALSE(svkt::detail::is_fiber_track(main_track));
    uint64_t fiber_track = 0;
    bool caught = false;
    {
        RethrowTask t = rethrower(&fiber_track, false, nullptr);
        try {
            t.h.resume();
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(t.h.done());  // suspended at the final point
    }  // frame destroyed on the thread the exception escaped on
    CHECK(caught);
    CHECK(svkt::detail::is_fiber_track(fiber_track));
    CHECK(svkt::detail::current_track() == main_track);
    // with a live fiber entered on top while the dead one is still entered below it
    uint64_t fiber_track2 = 0;
    {
        svkt::Fiber outer("outer while rethrowing");
        svkt::FiberScope fs(outer);
        REQUIRE(fs.entered());
        RethrowTask t = rethrower(&fiber_track2, false, nullptr);
        CHECK_THROWS_AS(t.h.resume(), std::runtime_error);
        CHECK(svkt::detail::current_track() == fiber_track2);  // still entered (no final_suspend)
    }  // ~t (inner fiber left), then ~fs (outer left)
    CHECK(svkt::detail::current_track() == main_track);
    // started on this thread, resumed (and failing) on another thread, destroyed there
    uint64_t fiber_track3 = 0;
    bool other_ok = false;
    {
        RethrowTask t = rethrower(&fiber_track3, true, nullptr);
        t.h.resume();  // runs to the co_await of the hop (suspends)
        CHECK(svkt::detail::current_track() == main_track);
        std::thread([&] {
            svkt::register_thread("rethrow other");
            const uint64_t mine = svkt::detail::current_track();
            try {
                t.h.resume();
            } catch (const std::runtime_error&) {
            }
            t.h.destroy();
            t.h = {};
            other_ok = svkt::detail::current_track() == mine;
        }).join();
    }
    CHECK(other_ok);
    {
        SVKT_ZONE("after_rethrow");
    }
    File f = save_and_load("coro_rethrow.svkt");
    for (const auto& e : f.errors) FAIL_CHECK(e);
    auto after = zones_named(f, "after_rethrow");
    REQUIRE(after.size() == 1);
    CHECK(after[0]->track == main_track);
    CHECK(after[0]->depth == 0);
    for (uint64_t ft : {fiber_track, fiber_track2, fiber_track3}) {
        // the lifetime zone ended (at destruction) and the slice was recorded on the main thread
        bool life = false, slice = false;
        for (const auto& z : f.zones) life = life || (z.track == ft && z.depth == 0 && f.name_of(z) == "rethrower");
        for (const auto& s : f.slices) slice = slice || s.fiber == ft;
        CHECK(life);
        CHECK(slice);
    }
}

namespace {
// TracedPromise as compiled in a translation unit built with SVKT_ENABLED=0 or
// SVKT_MIN_COMPILE_LEVEL > 1 (TracedPromise<P> is BasicTracedPromise<P, false> there).
struct OffGen {
    struct promise_type : svkt::coro::BasicTracedPromise<promise_type, false> {
        int value = 0;
        int transformed = 0;
        OffGen get_return_object() { return OffGen{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        void return_void() noexcept {}
        void unhandled_exception() { throw; }
        std::suspend_always svkt_yield_value(int v) noexcept {
            value = v;
            return {};
        }
        template <class T>
        T&& svkt_await_transform(T&& t) noexcept {
            ++transformed;
            return static_cast<T&&>(t);
        }
    };
    std::coroutine_handle<promise_type> h;
    explicit OffGen(std::coroutine_handle<promise_type> hh) : h(hh) {}
    OffGen(OffGen&& o) noexcept : h(std::exchange(o.h, {})) {}
    ~OffGen() {
        if (h) h.destroy();
    }
    bool next() {
        h.resume();
        return !h.done();
    }
};

OffGen off_gen(int n, uint64_t* track) {
    co_await svkt::coro::rename{"renamed"};  // no-op
    *track = svkt::detail::current_track();
    co_await std::suspend_never{};
    for (int i = 0; i < n; ++i) {
        SVKT_ZONE_L("off body", svkt::Level::Detail);  // ordinary zone: still records (thread track)
        co_yield i * 10;
    }
}

struct OnProbe : TracedPromise<OnProbe> {};
}  // namespace

TEST_CASE("TracedPromise compiled out (SVKT_ENABLED=0 / SVKT_MIN_COMPILE_LEVEL > 1): no fiber, nothing recorded") {
    ensure_init();
    // This translation unit is built with the defaults: TracedPromise instruments.
    static_assert(std::is_same_v<TracedPromise<OnProbe>, svkt::coro::BasicTracedPromise<OnProbe, true>>);
    static_assert(std::is_base_of_v<TracedPromiseBase, OnProbe>);
    static_assert(!std::is_base_of_v<TracedPromiseBase, OffGen::promise_type>);
    svkt::register_thread("coro off main");
    const uint64_t thread_track = svkt::detail::current_track();
    const svkt::Stats s0 = svkt::stats();
    const uint64_t fiber_ids0 = svkt::detail::current_slot()->fiber_next;
    uint64_t track = 0;
    std::vector<int> got;
    {
        OffGen g = off_gen(3, &track);
        svkt::coro::note_wake(g.h);  // no-op
        while (g.next()) {
            got.push_back(g.h.promise().value);
            CHECK(svkt::stats().fibers == s0.fibers);
        }
        CHECK(g.h.promise().transformed == 1);  // suspend_never went through svkt_await_transform
        CHECK_FALSE(g.h.promise().svkt_entered());
    }
    const svkt::Stats s1 = svkt::stats();
    CHECK(got == std::vector<int>{0, 10, 20});
    CHECK(track == thread_track);                                   // the body ran on the thread's own track
    CHECK(svkt::detail::current_slot()->fiber_next == fiber_ids0);  // no fiber id taken
    CHECK(s1.fibers == s0.fibers);
    CHECK(s1.events_written - s0.events_written == 3);  // only the 3 ordinary zones
}
