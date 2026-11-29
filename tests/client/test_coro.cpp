// Coroutine support (DESIGN 1.8, include/svkt/coro.hpp): TracedPromise with a thread-hopping
// scheduler (resumption on other threads, symmetric transfer, inline resumption, await_suspend
// returning false / throwing, frames destroyed while suspended), FiberScope, waker flows.
#include "svkt_gtest.hpp"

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
#include <optional>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(ok));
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
            handle svkt_awaited() const noexcept { return h; }  // await flow through the child's completion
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

// The points of one flow id (standalone Flow records).
struct FlowChain {
    const FlowRec* begin = nullptr;
    const FlowRec* end = nullptr;
    std::vector<const FlowRec*> steps;
    int begins = 0, ends = 0;
};
std::map<uint64_t, FlowChain> flow_chains(const File& f) {
    std::map<uint64_t, FlowChain> m;
    for (const auto& fl : f.flows) {
        FlowChain& c = m[fl.id];
        if (fl.phase == 1) {
            c.begin = &fl;
            ++c.begins;
        } else if (fl.phase == 3) {
            c.end = &fl;
            ++c.ends;
        } else {
            c.steps.push_back(&fl);
        }
    }
    return m;
}

// The zone on `track` at `depth` whose interval contains t (what a flow point binds to).
const Zone* zone_at(const File& f, uint64_t track, uint16_t depth, uint64_t t) {
    for (const auto& z : f.zones)
        if (z.track == track && z.depth == depth && z.t0 <= t && t <= z.t1) return &z;
    return nullptr;
}
// Name of the zone a flow point is bound to ("" if none).
std::string bound_zone(const File& f, const FlowRec* p) {
    const Zone* z = p ? zone_at(f, p->track, p->depth, p->t) : nullptr;
    return z ? f.name_of(*z) : std::string();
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

// traced coroutines hop threads: zones on fiber tracks, slices, waker flows
TEST(Coro, TracedCoroutinesHopThreadsZonesOnFiberTracksSlicesWakerFlows) {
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
        ASSERT_EQ(g_done.load(), kTasks);
    }
    // the main thread's context is its own again
    EXPECT_FALSE(svkt::detail::is_fiber_track(svkt::detail::current_track()));

    File f = save_and_load("coro_hop.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_EQ(f.undefined_refs, 0);

    std::map<uint64_t, std::string> hopper_tracks;
    for (const auto& kv : f.tracks)
        if (kv.second.kind == static_cast<uint8_t>(proto::TrackKind::Fiber) && kv.second.name.rfind("hopper ", 0) == 0)
            hopper_tracks[kv.first] = kv.second.name;
    EXPECT_EQ(hopper_tracks.size(), kTasks);

    auto hop = zones_named(f, "hop_work");
    EXPECT_EQ(hop.size(), static_cast<size_t>(kTasks * kHops));
    for (const Zone* z : hop) {
        EXPECT_EQ(hopper_tracks.count(z->track), 1);
        EXPECT_EQ(z->depth, 1);  // under the lifetime zone
        EXPECT_EQ((z->flags & proto::flags::CrossContext), 0);
    }
    auto span = zones_named(f, "span_zone");
    EXPECT_EQ(span.size(), static_cast<size_t>(kTasks));
    for (const Zone* z : span) {
        EXPECT_EQ(hopper_tracks.count(z->track), 1);
        EXPECT_EQ(z->depth, 1);
        EXPECT_EQ((z->flags & proto::flags::CrossContext), 0);
    }
    // children: own fiber track, parent = the hopper's fiber
    auto cw = zones_named(f, "child_work");
    EXPECT_EQ(cw.size(), static_cast<size_t>(kTasks));
    for (const Zone* z : cw) {
        ASSERT_TRUE(is_fiber(f, z->track));
        EXPECT_EQ(f.tracks.at(z->track).name, "task");
        EXPECT_EQ(hopper_tracks.count(f.tracks.at(z->track).parent), 1);
        EXPECT_EQ(z->depth, 1);
    }
    // lifetime zones: depth 0, named after the fiber, enclosing the fiber's zones
    std::map<uint64_t, const Zone*> life;
    for (const auto& z : f.zones)
        if (hopper_tracks.count(z.track) && z.depth == 0) life[z.track] = &z;
    EXPECT_EQ(life.size(), static_cast<size_t>(kTasks));
    for (const auto& kv : life) EXPECT_EQ(f.name_of(*kv.second), hopper_tracks[kv.first]);
    for (const Zone* z : hop) {
        auto it = life.find(z->track);
        ASSERT_NE(it, life.end());
        EXPECT_GE(z->t0, it->second->t0);
        EXPECT_LE(z->t1, it->second->t1);
    }
    // FiberSlices: each hopper ran on several OS threads, slices of one fiber never overlap
    std::map<uint64_t, std::set<uint64_t>> threads_of;
    std::map<uint64_t, std::vector<std::pair<uint64_t, uint64_t>>> slices_of;
    for (const auto& s : f.slices) {
        EXPECT_FALSE(is_fiber(f, s.track));
        threads_of[s.fiber].insert(s.track);
        slices_of[s.fiber].push_back({s.t0, s.t1});
    }
    size_t multi = 0;
    for (const auto& kv : hopper_tracks) {
        multi += threads_of[kv.first].size() >= 2;
        auto v = slices_of[kv.first];
        std::sort(v.begin(), v.end());
        for (size_t i = 1; i < v.size(); ++i) EXPECT_GE(v[i].first, v[i - 1].second);
        EXPECT_GE(v.size(), static_cast<size_t>(kHops));
    }
    EXPECT_GE(multi, static_cast<size_t>(kTasks) / 2);
    // worker zones stay on thread tracks; slices on workers nest inside them (depth 1)
    for (const Zone* z : zones_named(f, "worker_run")) {
        EXPECT_FALSE(is_fiber(f, z->track));
        EXPECT_EQ(z->depth, 0);
    }
    size_t worker_slices = 0;
    for (const auto& s : f.slices)
        if (f.track_name(s.track).rfind("pool worker", 0) == 0) {
            ++worker_slices;
            EXPECT_EQ(s.depth, 1);
        }
    EXPECT_GT(worker_slices, 0);
    // Flows. Every flow ends on a fiber (at an entry). Begun on a thread: the waker flows (poster -> resumed
    // fiber, one per hop of a hopper and one for its child) and the creation flows of the hoppers (main thread ->
    // first slice). Begun on a hopper's fiber: the creation flow of its child and its await flow, which has a
    // step on the child's fiber (the child's completion). Only this test's flows count: they begin after
    // spawn_all did (the file also holds the flows of the test cases that ran before in this process).
    uint64_t t_spawn = 0;
    for (const Zone* z : zones_named(f, "spawn_all")) t_spawn = std::max(t_spawn, z->t0);
    ASSERT_NE(t_spawn, 0);
    const auto chains = flow_chains(f);
    size_t from_thread = 0, child_created = 0, awaited = 0;
    for (const auto& kv : chains) {
        const FlowChain& c = kv.second;
        const FlowRec* first = c.begin ? c.begin : c.end;
        if (!first || first->t < t_spawn) continue;
        if (c.begin) {
            EXPECT_TRUE(c.end);
        }  // everything completed: no arrow without an end
        if (!c.begin || !c.end) continue;
        EXPECT_TRUE(is_fiber(f, c.end->track));
        if (!is_fiber(f, c.begin->track)) {
            ++from_thread;
            EXPECT_TRUE(c.steps.empty());
        } else if (c.steps.empty()) {
            // child created inside the hopper
            EXPECT_EQ(hopper_tracks.count(c.begin->track), 1);
            EXPECT_EQ(f.tracks.at(c.end->track).parent, c.begin->track);
            ++child_created;
        } else {
            // hopper awaits its child: co_await -> child's completion -> hopper's resumption
            ASSERT_EQ(c.steps.size(), 1);
            EXPECT_EQ(hopper_tracks.count(c.begin->track), 1);
            EXPECT_EQ(c.end->track, c.begin->track);
            EXPECT_EQ(f.tracks.at(c.steps[0]->track).parent, c.begin->track);
            EXPECT_LE(c.begin->t, c.steps[0]->t);
            EXPECT_LE(c.steps[0]->t, c.end->t);
            ++awaited;
        }
    }
    EXPECT_EQ(from_thread, static_cast<size_t>(kTasks * (kHops + 1) + kTasks + kTasks));
    EXPECT_EQ(child_created, static_cast<size_t>(kTasks));
    EXPECT_EQ(awaited, static_cast<size_t>(kTasks));
}

// inline resumption, await_suspend returning false or throwing, ready and lvalue awaiters
TEST(Coro, InlineResumptionAwaitSuspendReturningFalseOrThrowingReadyAndLvalueAwaiters) {
    ensure_init();
    (void)svkt::detail::current_slot();  // attach (in a fresh process the thread has no track yet)
    const uint64_t main_track = svkt::detail::current_track();
    uint64_t fiber_track = 0;
    int sum = 0;
    bool caught = false;
    g_observed.clear();
    {
        Task t = special_awaiters(&fiber_track, &sum, &caught);
        t.start();
        ASSERT_TRUE(t.get().done());
    }
    EXPECT_EQ(sum, 1 + 2 + 3 + 3 + 3);
    EXPECT_TRUE(caught);
    EXPECT_TRUE(svkt::detail::is_fiber_track(fiber_track));
    for (uint64_t tr : g_observed) EXPECT_EQ(tr, fiber_track);
    EXPECT_EQ(svkt::detail::current_track(), main_track);
    {
        SVKT_ZONE("after_special");
    }
    File f = save_and_load("coro_special.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    auto z = zones_named(f, "sa_zone");
    ASSERT_EQ(z.size(), 1);
    EXPECT_EQ(z[0]->track, fiber_track);
    EXPECT_EQ((z[0]->flags & proto::flags::CrossContext), 0);
    auto a = zones_named(f, "after_special");
    ASSERT_EQ(a.size(), 1);
    EXPECT_EQ(a[0]->track, main_track);
}

// frames destroyed while suspended, traced detached coroutines, destruction on another thread
TEST(Coro, FramesDestroyedWhileSuspendedTracedDetachedCoroutinesDestructionOnAnotherThread) {
    ensure_init();
    (void)svkt::detail::current_slot();  // attach (in a fresh process the thread has no track yet)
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
        EXPECT_TRUE(ev.waiter);
        EXPECT_FALSE(t.get().done());
        EXPECT_EQ(svkt::detail::current_track(), main_track);
        // destroy the suspended frame on another thread
        std::thread([tt = std::move(t)]() mutable { Task dead = std::move(tt); }).join();
    }
    EXPECT_TRUE(svkt::detail::is_fiber_track(suspended_track));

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
        EXPECT_EQ(svkt::detail::current_track(), main_track);
        for (int i = 0; i < 1000 && !finished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ASSERT_TRUE(finished.load());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    File f = save_and_load("coro_destroy.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_TRUE(zones_named(f, "never_reached").empty());
    auto bw = zones_named(f, "before_wait");
    ASSERT_EQ(bw.size(), 1);
    EXPECT_EQ(bw[0]->track, suspended_track);
    EXPECT_EQ(f.track_end.count(suspended_track), 1);  // fiber ended with its frame
    auto first = zones_named(f, "td_first");
    auto second = zones_named(f, "td_second");
    ASSERT_EQ(first.size(), 1);
    ASSERT_EQ(second.size(), 1);
    EXPECT_EQ(first[0]->track, second[0]->track);
    EXPECT_TRUE(is_fiber(f, first[0]->track));
    EXPECT_EQ(f.tracks.at(first[0]->track).name, "traced detached");
    // its lifetime zone ended at final_suspend (suspend_never path)
    bool life = false;
    for (const auto& z : f.zones)
        life = life || (z.track == first[0]->track && z.depth == 0 && f.name_of(z) == "traced detached");
    EXPECT_TRUE(life);
}

// FiberScope, explicit fiber zones, concurrent entrant, note_wake
TEST(Coro, FiberScopeExplicitFiberZonesConcurrentEntrantNoteWake) {
    ensure_init();
    svkt::Fiber fiber("manual fiber");
    ASSERT_NE(fiber.track_id(), 0);
    {
        SVKT_ZONE("poster_zone");
        SVKT_NOTE_WAKE(fiber, "hand over");  // (the Fiber& overload; plain note_wake(): the TracedPromise tests)
    }
    std::atomic<bool> a_in{false}, b_done{false};
    Latch release;
    uint64_t a_track = 0, b_track = 0;
    std::thread a([&] {
        svkt::register_thread("scope thread A");
        a_track = svkt::detail::current_track();
        svkt::FiberScope s(fiber);
        EXPECT_TRUE(s.entered());
        EXPECT_EQ(svkt::detail::current_track(), fiber.track_id());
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
            EXPECT_FALSE(s.entered());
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
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    auto za = zones_named(f, "in_scope_a");
    auto zb = zones_named(f, "in_scope_b");
    auto ze = zones_named(f, "explicit_fiber_zone");
    ASSERT_EQ(za.size(), 1);
    ASSERT_EQ(zb.size(), 1);
    ASSERT_EQ(ze.size(), 1);
    EXPECT_EQ(za[0]->track, fiber.track_id());
    EXPECT_EQ(zb[0]->track, b_track);
    EXPECT_EQ(ze[0]->track, fiber.track_id());
    bool slice_a = false;
    for (const auto& s : f.slices) slice_a = slice_a || (s.track == a_track && s.fiber == fiber.track_id());
    EXPECT_TRUE(slice_a);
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
    EXPECT_TRUE(pair);
    bool named = false;  // SVKT_NOTE_WAKE: the begin carries the name given there
    for (const auto& fl : f.flows) named = named || (fl.phase == 1 && f.str(fl.name_id) == "hand over");
    EXPECT_TRUE(named);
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

// co_yield: generator resumed from different threads
TEST(Coro, CoYieldGeneratorResumedFromDifferentThreads) {
    ensure_init();
    Gen g = counter_gen(6);
    std::vector<int> got;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(g.next());
        got.push_back(g.value());
        EXPECT_FALSE(svkt::detail::is_fiber_track(svkt::detail::current_track()));
    }
    std::thread t([&] {
        while (g.next()) got.push_back(g.value());
    });
    t.join();
    EXPECT_EQ(got, (std::vector<int>{0, 10, 20, 30, 40, 50}));
    File f = save_and_load("coro_gen.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    auto steps = zones_named(f, "gen_step");
    ASSERT_EQ(steps.size(), 6);
    std::set<uint64_t> tracks;
    for (const Zone* z : steps) {
        tracks.insert(z->track);
        EXPECT_EQ(z->depth, 1);
        EXPECT_EQ((z->flags & proto::flags::CrossContext), 0);
    }
    ASSERT_EQ(tracks.size(), 1);
    const uint64_t ft = *tracks.begin();
    EXPECT_TRUE(is_fiber(f, ft));
    EXPECT_EQ(f.tracks.at(ft).name, "generator");
    std::set<uint64_t> slice_threads;
    for (const auto& s : f.slices)
        if (s.fiber == ft) slice_threads.insert(s.track);
    EXPECT_EQ(slice_threads.size(), 2);  // main thread and t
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
        // cppcheck-suppress rethrowNoCurrentException ; called only inside the coroutine body's implicit catch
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

// exception escaping through a rethrowing unhandled_exception(): the thread leaves the fiber
TEST(Coro, ExceptionEscapingThroughARethrowingUnhandledExceptionTheThreadLeavesTheFiber) {
    ensure_init();
    svkt::register_thread("rethrow main");
    const uint64_t main_track = svkt::detail::current_track();
    ASSERT_FALSE(svkt::detail::is_fiber_track(main_track));
    uint64_t fiber_track = 0;
    bool caught = false;
    {
        RethrowTask t = rethrower(&fiber_track, false, nullptr);
        try {
            t.h.resume();
        } catch (const std::runtime_error&) {
            caught = true;
        }
        EXPECT_TRUE(t.h.done());  // suspended at the final point
    }  // frame destroyed on the thread the exception escaped on
    EXPECT_TRUE(caught);
    EXPECT_TRUE(svkt::detail::is_fiber_track(fiber_track));
    EXPECT_EQ(svkt::detail::current_track(), main_track);
    // with a live fiber entered on top while the dead one is still entered below it
    uint64_t fiber_track2 = 0;
    {
        svkt::Fiber outer("outer while rethrowing");
        svkt::FiberScope fs(outer);
        ASSERT_TRUE(fs.entered());
        RethrowTask t = rethrower(&fiber_track2, false, nullptr);
        EXPECT_THROW(t.h.resume(), std::runtime_error);
        EXPECT_EQ(svkt::detail::current_track(), fiber_track2);  // still entered (no final_suspend)
    }  // ~t (inner fiber left), then ~fs (outer left)
    EXPECT_EQ(svkt::detail::current_track(), main_track);
    // started on this thread, resumed (and failing) on another thread, destroyed there
    uint64_t fiber_track3 = 0;
    bool other_ok = false;
    {
        RethrowTask t = rethrower(&fiber_track3, true, nullptr);
        t.h.resume();  // runs to the co_await of the hop (suspends)
        EXPECT_EQ(svkt::detail::current_track(), main_track);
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
    EXPECT_TRUE(other_ok);
    {
        SVKT_ZONE("after_rethrow");
    }
    File f = save_and_load("coro_rethrow.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    auto after = zones_named(f, "after_rethrow");
    ASSERT_EQ(after.size(), 1);
    EXPECT_EQ(after[0]->track, main_track);
    EXPECT_EQ(after[0]->depth, 0);
    for (uint64_t ft : {fiber_track, fiber_track2, fiber_track3}) {
        // the lifetime zone ended (at destruction) and the slice was recorded on the main thread
        bool life = false, slice = false;
        for (const auto& z : f.zones) life = life || (z.track == ft && z.depth == 0 && f.name_of(z) == "rethrower");
        for (const auto& s : f.slices) slice = slice || s.fiber == ft;
        EXPECT_TRUE(life);
        EXPECT_TRUE(slice);
    }
}

namespace {
// Lazy traced task resumed by hand (initial and final suspend_always).
struct OuterTask {
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "outer of a rethrower";
        OuterTask get_return_object() { return OuterTask{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
    std::coroutine_handle<promise_type> h;
    explicit OuterTask(std::coroutine_handle<promise_type> hh) : h(hh) {}
    OuterTask(OuterTask&& o) noexcept : h(std::exchange(o.h, {})) {}
    ~OuterTask() {
        if (h) h.destroy();
    }
};

struct OuterState {
    uint64_t outer = 0, inner = 0, after_catch = 0, resumed = 0;
    bool caught = false;
};

// Resumes a rethrowing task, catches its exception and suspends while the task's frame is still alive
// (owned by the caller): the task's fiber is still entered above this one when it suspends.
OuterTask outer_of_rethrower(OuterState* st, RethrowTask* inner) {
    st->outer = svkt::detail::current_track();
    try {
        inner->h.resume();
    } catch (const std::runtime_error&) {
        st->caught = true;
    }
    st->after_catch = svkt::detail::current_track();
    co_await Hop{};
    st->resumed = svkt::detail::current_track();
    {
        SVKT_ZONE("outer_after_hop");
    }
}
}  // namespace

// a fiber left entered by a rethrown exception is left with the enclosing coroutine or FiberScope
TEST(Coro, AFiberLeftEnteredByARethrownExceptionIsLeftWithTheEnclosingCoroutineOrFiberScope) {
    ensure_init();
    svkt::register_thread("rethrow leave main");
    const uint64_t main_track = svkt::detail::current_track();
    ASSERT_FALSE(svkt::detail::is_fiber_track(main_track));
    OuterState st;
    uint64_t other_track = 0, other_after = 1;
    bool outer_done = false;
    {
        RethrowTask inner = rethrower(&st.inner, false, nullptr);
        OuterTask outer = outer_of_rethrower(&st, &inner);
        outer.h.resume();  // runs to the co_await, with the rethrown task's frame still alive
        EXPECT_TRUE(st.caught);
        ASSERT_TRUE(svkt::detail::is_fiber_track(st.outer));
        ASSERT_TRUE(svkt::detail::is_fiber_track(st.inner));
        EXPECT_EQ(st.after_catch, st.inner);  // documented: until the outer coroutine suspends
        // Its suspension left both fibers: this thread no longer records on either of them ...
        EXPECT_EQ(svkt::detail::current_track(), main_track);
        std::thread([&] {
            svkt::register_thread("rethrow leave other");
            other_track = svkt::detail::current_track();
            outer.h.resume();  // ... and the outer coroutine's fiber is free to enter elsewhere
            outer_done = outer.h.done();
            outer.h.destroy();
            outer.h = {};
            other_after = svkt::detail::current_track();
        }).join();
        EXPECT_TRUE(outer_done);
        EXPECT_EQ(st.resumed, st.outer);
        EXPECT_EQ(other_after, other_track);
        EXPECT_EQ(svkt::detail::current_track(), main_track);
    }  // the rethrown task's frame destroyed here: its fiber was left already
    EXPECT_EQ(svkt::detail::current_track(), main_track);

    // FiberScope: a rethrown task resumed inside the scope is left when the scope ends
    svkt::Fiber scoped("scope over a rethrower");
    uint64_t in_scope = 0;
    {
        RethrowTask t = rethrower(&in_scope, false, nullptr);
        {
            svkt::FiberScope fs(scoped);
            ASSERT_TRUE(fs.entered());
            EXPECT_THROW(t.h.resume(), std::runtime_error);
            EXPECT_EQ(svkt::detail::current_track(), in_scope);
        }
        EXPECT_EQ(svkt::detail::current_track(), main_track);
    }
    EXPECT_EQ(svkt::detail::current_track(), main_track);
    bool other_entered = false;
    std::thread([&] {
        svkt::FiberScope fs(scoped);  // released by this thread: enterable elsewhere
        other_entered = fs.entered() && svkt::detail::current_track() == scoped.track_id();
    }).join();
    EXPECT_TRUE(other_entered);
    {
        svkt::FiberScope again(scoped);
        EXPECT_TRUE(again.entered());
    }
    EXPECT_EQ(svkt::detail::current_track(), main_track);

    File f = save_and_load("coro_rethrow_leave.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    auto after = zones_named(f, "outer_after_hop");
    ASSERT_EQ(after.size(), 1);
    EXPECT_EQ(after[0]->track, st.outer);
    // On the main thread the rethrown task's slice nests in the outer coroutine's
    const Slice* s_outer = nullptr;
    const Slice* s_inner = nullptr;
    for (const auto& s : f.slices) {
        if (s.track != main_track) continue;
        if (s.fiber == st.outer) s_outer = &s;
        if (s.fiber == st.inner) s_inner = &s;
    }
    ASSERT_TRUE(s_outer);
    ASSERT_TRUE(s_inner);
    EXPECT_EQ(s_inner->depth, s_outer->depth + 1);
    EXPECT_LE(s_outer->t0, s_inner->t0);
    EXPECT_LE(s_inner->t1, s_outer->t1);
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
        // cppcheck-suppress rethrowNoCurrentException ; called only inside the coroutine body's implicit catch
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
        SVKT_ZONE("off body", svkt::Level::Detail);  // ordinary zone: still records (thread track)
        co_yield i * 10;
    }
}

struct OnProbe : TracedPromise<OnProbe> {};
}  // namespace

// TracedPromise compiled out (SVKT_ENABLED=0 / SVKT_MIN_COMPILE_LEVEL > 1): no fiber, nothing recorded
TEST(Coro, TracedPromiseCompiledOutSVKTENABLED0SVKTMINCOMPILELEVEL1NoFiberNothingRecorded) {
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
        svkt::coro::note_wake(g.h);                                    // no-op
        SVKT_NOTE_WAKE(g.h, "post");                                   // no-op
        g.h.promise().svkt_set_site(std::source_location::current());  // no-op
        while (g.next()) {
            got.push_back(g.h.promise().value);
            EXPECT_EQ(svkt::stats().fibers, s0.fibers);
        }
        EXPECT_EQ(g.h.promise().transformed, 1);  // suspend_never went through svkt_await_transform
        EXPECT_FALSE(g.h.promise().svkt_entered());
    }
    const svkt::Stats s1 = svkt::stats();
    EXPECT_EQ(got, (std::vector<int>{0, 10, 20}));
    EXPECT_EQ(track, thread_track);                                   // the body ran on the thread's own track
    EXPECT_EQ(svkt::detail::current_slot()->fiber_next, fiber_ids0);  // no fiber id taken
    EXPECT_EQ(s1.fibers, s0.fibers);
    EXPECT_EQ(s1.events_written - s0.events_written, 3);  // only the 3 ordinary zones
}

// ---------------------------------------------------------------------------------------
// Coroutine sites (svkt_set_site) and the flows of TracedPromise (creation, await, suspension)
// ---------------------------------------------------------------------------------------
// A named namespace: the coroutine functions below are recognised by their qualified names.
namespace sitetest {

struct Defaults {
    static constexpr bool site = true, create = true, await = true, suspend = false;
};
struct NoSite : Defaults {
    static constexpr bool site = false;
};
struct NoFlows : Defaults {
    static constexpr bool create = false, await = false;
};
struct SuspendFlows : Defaults {
    static constexpr bool suspend = true;
};

// One promise type for every coroutine function, like a generic task type of an application: the coroutine's
// source location names its fiber, and the awaiter names the coroutine it waits for.
template <class O>
class FTask {
public:
    struct promise_type : TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "ftask";
        static constexpr bool svkt_flow_create = O::create;
        static constexpr bool svkt_flow_await = O::await;
        static constexpr bool svkt_flow_suspend = O::suspend;
        std::coroutine_handle<> continuation;
        FTask get_return_object(svkt::coro::Site site = {}) {
            if constexpr (O::site) this->svkt_set_site(site);
            else (void)site;
            return FTask(std::coroutine_handle<promise_type>::from_promise(*this));
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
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
    explicit FTask(handle h) : h_(h) {}
    FTask(FTask&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    FTask& operator=(FTask&&) = delete;
    ~FTask() {
        if (h_) h_.destroy();
    }
    auto operator co_await() && noexcept {
        struct A {
            handle h;
            bool await_ready() const noexcept { return !h || h.done(); }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> c) noexcept {
                h.promise().continuation = c;
                return h;
            }
            void await_resume() const noexcept {}
            handle svkt_awaited() const noexcept { return h; }
        };
        return A{h_};
    }
    handle get() const { return h_; }
    void start() { h_.resume(); }

private:
    handle h_;
};

using T = FTask<Defaults>;

// Whether this compiler evaluates a defaulted svkt::coro::Site argument of get_return_object() in the
// coroutine (coro.hpp lists what was measured). Where it does not, svkt_set_site() changes nothing.
struct Probe {
    struct promise_type {
        const char* fn = "";
        Probe get_return_object(svkt::coro::Site site = {}) { return Probe{site.function_name()}; }
        std::suspend_never initial_suspend() noexcept { return {}; }
        std::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
    std::string fn;
};
Probe probe_coro() { co_return; }
bool sites_supported() { return probe_coro().fn.find("probe_coro") != std::string::npos; }

T alpha(uint64_t* track) {
    *track = svkt::detail::current_track();
    co_return;
}
struct Owner {
    T member(uint64_t* track, int) {
        *track = svkt::detail::current_track();
        co_return;
    }
};
T renamed(uint64_t* track) {
    co_await svkt::coro::rename{"renamed 7"};
    *track = svkt::detail::current_track();
}
FTask<NoSite> plain(uint64_t* track) {
    *track = svkt::detail::current_track();
    co_return;
}
// Two coroutine functions whose qualified names share more than the 47 bytes of a fiber name.
struct PreviewLibrarySource {
    T loadFramesWithImagesInChannels(uint64_t* track) {
        *track = svkt::detail::current_track();
        co_return;
    }
    T loadFramesWithImagesForExport(uint64_t* track) {
        *track = svkt::detail::current_track();
        co_return;
    }
};
// Two lambda coroutines of one function with the same parameters (clang prints the same text for both, g++ too
// but for the line). Nothing is captured: the closure objects are gone before the coroutines run.
std::pair<T, T> lambdas(uint64_t* first, uint64_t* second) {
    auto a = [](uint64_t* track) -> T {
        *track = svkt::detail::current_track();
        co_return;
    };
    auto b = [](uint64_t* track) -> T {
        *track = svkt::detail::current_track();
        co_return;
    };
    return {a(first), b(second)};
}

T flow_child(Pool& pool, uint64_t* track) {
    *track = svkt::detail::current_track();
    SVKT_ZONE("fc_work");
    co_await pool.schedule();
}
T flow_parent(Pool& pool, uint64_t* track, uint64_t* child_track, std::atomic<bool>* done) {
    *track = svkt::detail::current_track();
    std::optional<T> child;
    {
        SVKT_ZONE("fp_create");
        child.emplace(flow_child(pool, child_track));
    }
    {
        SVKT_ZONE("fp_await");
        co_await std::move(*child);
    }
    done->store(true);
}

FTask<SuspendFlows> waits_twice(Event& e, uint64_t* track) {
    *track = svkt::detail::current_track();
    SVKT_ZONE("sw_zone");
    co_await e;
    co_await e;
}

// A wake-up noted while the coroutine is still running (the handle was known before the co_await).
FTask<SuspendFlows> noted_early(Event& e, uint64_t* track, FTask<SuspendFlows>::handle* self) {
    *track = svkt::detail::current_track();
    SVKT_ZONE("ne_zone");
    svkt::coro::note_wake(*self);
    co_await e;
}

// Names the coroutine it waits for but never suspends (await_suspend returns false).
struct Peek {
    T::handle h;
    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<>) const noexcept { return false; }
    void await_resume() const noexcept {}
    T::handle svkt_awaited() const noexcept { return h; }
};
T peeker(T::handle other, uint64_t* track) {
    *track = svkt::detail::current_track();
    SVKT_ZONE("pk_zone");
    co_await Peek{other};
}

FTask<NoFlows> quiet_child() { co_return; }
FTask<NoFlows> quiet_parent(uint64_t* track) {
    *track = svkt::detail::current_track();
    SVKT_ZONE("quiet_zone");
    co_await quiet_child();
}

}  // namespace sitetest

namespace {
const Zone* lifetime_zone(const File& f, uint64_t track) {
    for (const auto& z : f.zones)
        if (z.track == track && z.depth == 0) return &z;
    return nullptr;
}
bool ends_with(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}
svkt::coro::Site site_of_caller(svkt::coro::Site site = {}) { return site; }
}  // namespace

// svkt::coro::Site: the caller's location, like std::source_location::current()
TEST(Coro, SvktCoroSiteTheCallersLocationLikeStdSourceLocationCurrent) {
    static_assert(std::is_nothrow_convertible_v<std::source_location, svkt::coro::Site>);
    // explicit std::source_location: the same strings (addresses) and line
    const std::source_location loc = std::source_location::current();
    const svkt::coro::Site from_loc = loc;
    EXPECT_EQ(from_loc.function_name(), loc.function_name());
    EXPECT_EQ(from_loc.file_name(), loc.file_name());
    EXPECT_EQ(from_loc.line(), loc.line());
    // defaulted argument (g++ 13+: __builtin_source_location): the same text as current() at the call
    // clang-format off
    const svkt::coro::Site s = site_of_caller(); const std::source_location here = std::source_location::current();
    // clang-format on
    EXPECT_EQ(std::string(s.function_name()), here.function_name());
    EXPECT_EQ(std::string(s.file_name()), here.file_name());
    EXPECT_EQ(s.line(), here.line());
}

// coroutine sites: fiber and lifetime zone named after the coroutine function
TEST(Coro, CoroutineSitesFiberAndLifetimeZoneNamedAfterTheCoroutineFunction) {
    ensure_init();
    const bool sites = sitetest::sites_supported();
    SVKT_NOTE("svkt::coro::Site in get_return_object() names the coroutine: " << sites);
#if defined(_MSC_VER) || (defined(__GNUC__) && !defined(__clang__)) || (defined(__clang__) && __clang_major__ >= 18)
    EXPECT_TRUE(sites);  // MSVC 19.3x / 19.5x, g++ 11+ and clang 18 do (clang 15 does not; 16 and 17 not measured)
#endif
    uint64_t ta = 0, ta2 = 0, tm = 0, tr = 0, tp = 0, tc = 0, te = 0, tl1 = 0, tl2 = 0;
    {
        sitetest::PreviewLibrarySource source;
        auto c = source.loadFramesWithImagesInChannels(&tc);
        c.start();
        auto e = source.loadFramesWithImagesForExport(&te);
        e.start();
        auto [l1, l2] = sitetest::lambdas(&tl1, &tl2);
        l1.start();
        l2.start();
        auto a = sitetest::alpha(&ta);
        a.start();
        auto a2 = sitetest::alpha(&ta2);
        a2.start();
        sitetest::Owner owner;
        auto m = owner.member(&tm, 3);
        m.start();
        auto r = sitetest::renamed(&tr);
        r.start();
        auto p = sitetest::plain(&tp);
        p.start();
        EXPECT_TRUE(a.get().done());
        EXPECT_TRUE(p.get().done());
    }
    File f = save_and_load("coro_site.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_EQ(f.undefined_refs, 0);
    for (uint64_t t : {ta, ta2, tm, tr, tp, tc, te, tl1, tl2}) ASSERT_TRUE(is_fiber(f, t));
    const Zone* za = lifetime_zone(f, ta);
    const Zone* za2 = lifetime_zone(f, ta2);
    const Zone* zm = lifetime_zone(f, tm);
    const Zone* zr = lifetime_zone(f, tr);
    const Zone* zp = lifetime_zone(f, tp);
    ASSERT_TRUE(za);
    ASSERT_TRUE(za2);
    ASSERT_TRUE(zm);
    ASSERT_TRUE(zr);
    ASSERT_TRUE(zp);
    // without a site: the promise type's name, the shared location
    EXPECT_EQ(f.tracks.at(tp).name, "ftask");
    EXPECT_EQ(f.name_of(*zp), "ftask");
    EXPECT_EQ(f.loc_name(zp->loc), "coroutine");
    if (!sites) {
        // svkt_set_site() changed nothing
        EXPECT_EQ(f.tracks.at(ta).name, "ftask");
        EXPECT_EQ(za->loc, zp->loc);
        return;
    }
    // track and lifetime zone: the short function name; the zone's location: the signature
    EXPECT_EQ(f.tracks.at(ta).name, "sitetest::alpha");
    EXPECT_EQ(f.tracks.at(ta2).name, "sitetest::alpha");
    EXPECT_EQ(f.tracks.at(tm).name, "sitetest::Owner::member");
    EXPECT_EQ(f.name_of(*za), "sitetest::alpha");
    EXPECT_EQ(za->name_id, 0);  // from the location, no runtime name
    EXPECT_EQ(f.name_of(*zm), "sitetest::Owner::member");
    ASSERT_EQ(f.locs.count(za->loc), 1);
    ASSERT_EQ(f.locs.count(zm->loc), 1);
    const LocDef& la = f.locs.at(za->loc);
    const LocDef& lm = f.locs.at(zm->loc);
    EXPECT_NE(f.str(la.function).find("sitetest::alpha("), std::string::npos);
    // the whole signature: a return type comes first (g++ spells it with the alias, "sitetest::T")
    EXPECT_NE(f.str(la.function).rfind("sitetest::alpha", 0), 0);
    EXPECT_NE(f.str(lm.function).find("sitetest::Owner::member("), std::string::npos);
    EXPECT_EQ(la.level, static_cast<uint8_t>(svkt::Level::Normal));
    // one location per coroutine function
    EXPECT_EQ(za2->loc, za->loc);
    EXPECT_NE(zm->loc, za->loc);
    EXPECT_NE(zp->loc, za->loc);
    // file and line where the compiler reports them
    const std::string file = f.str(la.file);
    SVKT_NOTE("site of sitetest::alpha: '" << file << "' line " << la.line);
#if (defined(__GNUC__) && !defined(__clang__)) || (defined(_MSC_VER) && _MSC_VER >= 1952) || \
    (defined(__clang__) && __clang_major__ >= 18)
    EXPECT_FALSE(file.empty());
#endif
    if (!file.empty()) {
        EXPECT_TRUE(ends_with(file, "test_coro.cpp"));
        EXPECT_GT(la.line, 0);
        EXPECT_GT(lm.line, la.line);  // Owner::member is defined below alpha
    }
    // a runtime rename wins for the names; the location stays the function's
    EXPECT_EQ(f.tracks.at(tr).name, "renamed 7");
    EXPECT_EQ(f.name_of(*zr), "renamed 7");
    EXPECT_NE(f.str(f.locs.at(zr->loc).function).find("sitetest::renamed("), std::string::npos);

    // A name longer than a fiber name: the lifetime zone has all of it, the fiber its first 47 bytes. Two functions
    // that share those bytes are told apart by their zones (the viewer names and groups fibers by them).
    const Zone* zc = lifetime_zone(f, tc);
    const Zone* ze = lifetime_zone(f, te);
    ASSERT_TRUE(zc);
    ASSERT_TRUE(ze);
    const std::string in_channels = "sitetest::PreviewLibrarySource::loadFramesWithImagesInChannels";
    const std::string for_export = "sitetest::PreviewLibrarySource::loadFramesWithImagesForExport";
    EXPECT_EQ(f.name_of(*zc), in_channels);
    EXPECT_EQ(f.name_of(*ze), for_export);
    EXPECT_EQ(zc->name_id, 0);
    EXPECT_NE(zc->loc, ze->loc);
    EXPECT_EQ(f.tracks.at(tc).name, in_channels.substr(0, 47));
    EXPECT_EQ(f.tracks.at(te).name, f.tracks.at(tc).name);

    // Lambdas. g++ and clang: named after the function around them and their line, without its parameter list
    // (svkt::coroutine_name); MSVC numbers them itself.
    const Zone* zl1 = lifetime_zone(f, tl1);
    const Zone* zl2 = lifetime_zone(f, tl2);
    ASSERT_TRUE(zl1);
    ASSERT_TRUE(zl2);
    const std::string n1 = f.name_of(*zl1), n2 = f.name_of(*zl2);
    const uint32_t line1 = f.locs.at(zl1->loc).line, line2 = f.locs.at(zl2->loc).line;
    SVKT_NOTE("lambda coroutines: '" << n1 << "' line " << line1 << ", '" << n2 << "' line " << line2);
    SVKT_NOTE("  reported as: " << f.str(f.locs.at(zl1->loc).function));
    EXPECT_EQ(f.tracks.at(tl1).name, n1);
    EXPECT_EQ(f.tracks.at(tl2).name, n2);
#if defined(_MSC_VER) && !defined(__clang__)
    EXPECT_EQ(n1, "sitetest::lambdas::<lambda_1>::operator ()");
    EXPECT_EQ(n2, "sitetest::lambdas::<lambda_2>::operator ()");
#else
    if (line1 > 0) {
        EXPECT_NE(line1, line2);
        EXPECT_EQ(n1, "sitetest::lambdas::<lambda:" + std::to_string(line1) + ">");
        EXPECT_EQ(n2, "sitetest::lambdas::<lambda:" + std::to_string(line2) + ">");
    }
#endif
}

// TracedPromise flows: creation, await through the awaited coroutine's completion
TEST(Coro, TracedPromiseFlowsCreationAwaitThroughTheAwaitedCoroutinesCompletion) {
    ensure_init();
    svkt::register_thread("flow main");
    const uint64_t main_track = svkt::detail::current_track();
    uint64_t parent_track = 0, child_track = 0;
    std::atomic<bool> done{false};
    std::optional<sitetest::T> parent;
    {
        Pool pool(2);
        {
            SVKT_ZONE("flow_spawn");
            parent.emplace(sitetest::flow_parent(pool, &parent_track, &child_track, &done));
        }
        {
            SVKT_ZONE("flow_start");
            parent->start();  // runs until the child hops to the pool
        }
        for (int i = 0; i < 2000 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ASSERT_TRUE(done.load());
    }  // pool threads joined: the parent is at its final suspend point
    parent.reset();
    // creator -> waker -> first slice: a lazy coroutine created here, noted by another thread, started here
    uint64_t lazy_track = 0, waker_track = 0;
    {
        std::optional<sitetest::T> lazy;
        {
            SVKT_ZONE("cw_create");
            lazy.emplace(sitetest::alpha(&lazy_track));
        }
        std::thread([&] {
            svkt::register_thread("flow waker");
            waker_track = svkt::detail::current_track();
            SVKT_ZONE("cw_wake");
            SVKT_NOTE_WAKE(lazy->get(), "post");  // note_wake() with the application's own name for the point
        }).join();
        lazy->start();
    }
    File f = save_and_load("coro_flows.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    ASSERT_TRUE(is_fiber(f, parent_track));
    ASSERT_TRUE(is_fiber(f, child_track));
    ASSERT_TRUE(is_fiber(f, lazy_track));
    EXPECT_EQ(f.tracks.at(child_track).parent, parent_track);

    const FlowChain* parent_created = nullptr;
    const FlowChain* child_created = nullptr;
    const FlowChain* awaited = nullptr;
    const FlowChain* child_woken = nullptr;
    const FlowChain* lazy_created = nullptr;
    const auto chains = flow_chains(f);
    for (const auto& kv : chains) {
        const FlowChain& c = kv.second;
        if (!c.begin || !c.end) continue;
        EXPECT_EQ(c.begins, 1);
        EXPECT_EQ(c.ends, 1);
        if (c.end->track == parent_track && c.begin->track == main_track) parent_created = &c;
        else if (c.end->track == parent_track && c.begin->track == parent_track) awaited = &c;
        else if (c.end->track == child_track && c.begin->track == parent_track) child_created = &c;
        else if (c.end->track == child_track) child_woken = &c;
        else if (c.end->track == lazy_track) lazy_created = &c;
    }
    // the parent: created in "flow_spawn" on the main thread, first slice in its lifetime zone
    ASSERT_TRUE(parent_created);
    EXPECT_TRUE(parent_created->steps.empty());
    EXPECT_EQ(bound_zone(f, parent_created->begin), "flow_spawn");
    EXPECT_EQ(parent_created->end->depth, 0);
    EXPECT_EQ(zone_at(f, parent_track, 0, parent_created->end->t), lifetime_zone(f, parent_track));
    // the child: created by the parent in "fp_create"
    ASSERT_TRUE(child_created);
    EXPECT_TRUE(child_created->steps.empty());
    EXPECT_EQ(bound_zone(f, child_created->begin), "fp_create");
    EXPECT_EQ(child_created->end->depth, 0);
    // the await: co_await in "fp_await" -> the child's completion (in its lifetime zone) -> the resumption, in
    // "fp_await" again
    ASSERT_TRUE(awaited);
    ASSERT_EQ(awaited->steps.size(), 1);
    EXPECT_EQ(bound_zone(f, awaited->begin), "fp_await");
    EXPECT_EQ(awaited->steps[0]->track, child_track);
    EXPECT_EQ(awaited->steps[0]->depth, 0);
    EXPECT_EQ(zone_at(f, child_track, 0, awaited->steps[0]->t), lifetime_zone(f, child_track));
    EXPECT_EQ(bound_zone(f, awaited->end), "fp_await");
    EXPECT_LE(awaited->begin->t, awaited->steps[0]->t);
    EXPECT_LE(awaited->steps[0]->t, awaited->end->t);
    // the child's hop: an arrow of its own from the posting thread (no flow was pending in the child)
    ASSERT_TRUE(child_woken);
    EXPECT_FALSE(is_fiber(f, child_woken->begin->track));
    EXPECT_TRUE(child_woken->steps.empty());
    // creator -> waker -> first slice
    ASSERT_TRUE(lazy_created);
    EXPECT_EQ(lazy_created->begin->track, main_track);
    EXPECT_EQ(bound_zone(f, lazy_created->begin), "cw_create");
    ASSERT_EQ(lazy_created->steps.size(), 1);
    EXPECT_EQ(lazy_created->steps[0]->track, waker_track);
    EXPECT_EQ(bound_zone(f, lazy_created->steps[0]), "cw_wake");
    EXPECT_EQ(lazy_created->end->depth, 0);
    // Every point says what it is: the Flow record's name is the name of its source location (PROTOCOL 5.1).
    auto name = [&](const FlowRec* r) { return f.str(r->name_id); };
    EXPECT_EQ(name(parent_created->begin), "create");
    EXPECT_EQ(name(parent_created->end), "resume");
    EXPECT_EQ(name(child_created->begin), "create");
    EXPECT_EQ(name(awaited->begin), "await");
    EXPECT_EQ(name(awaited->steps[0]), "done");
    EXPECT_EQ(name(awaited->end), "resume");
    EXPECT_EQ(name(child_woken->begin), "wake");
    EXPECT_EQ(name(child_woken->end), "resume");
    EXPECT_EQ(name(lazy_created->begin), "create");
    EXPECT_EQ(name(lazy_created->steps[0]), "post");          // SVKT_NOTE_WAKE
    for (const auto& fl : f.flows) EXPECT_NE(fl.name_id, 0);  // (only the coroutine support records flows here)
}

// TracedPromise flows: suspension flows (opt-in) and the switches
TEST(Coro, TracedPromiseFlowsSuspensionFlowsOptInAndTheSwitches) {
    ensure_init();
    svkt::register_thread("flow main 2");
    const uint64_t main_track = svkt::detail::current_track();
    Event ev;
    uint64_t waits_track = 0, quiet_track = 0;
    {
        auto w = sitetest::waits_twice(ev, &waits_track);
        w.start();  // suspends at the first co_await
        ASSERT_TRUE(ev.waiter);
        std::exchange(ev.waiter, {}).resume();  // resumed without a note: the arrow stays on the fiber
        ASSERT_TRUE(ev.waiter);
        {
            SVKT_ZONE("sw_wake");
            svkt::coro::note_wake(w.get());  // the waker becomes a step
        }
        std::exchange(ev.waiter, {}).resume();
        EXPECT_TRUE(w.get().done());
    }
    {
        SVKT_ZONE("quiet_all");
        auto q = sitetest::quiet_parent(&quiet_track);
        q.start();
        EXPECT_TRUE(q.get().done());
    }
    // a wake-up noted before the coroutine suspends: the suspension joins that flow instead of beginning one
    uint64_t early_track = 0;
    {
        Event ev2;
        sitetest::FTask<sitetest::SuspendFlows>::handle self;
        auto n = sitetest::noted_early(ev2, &early_track, &self);
        self = n.get();
        n.start();
        ASSERT_TRUE(ev2.waiter);
        std::exchange(ev2.waiter, {}).resume();
        EXPECT_TRUE(n.get().done());
    }
    // a wait that is over before the awaited coroutine completes: its completion is no step of the flow
    uint64_t peeker_track = 0, peeked_track = 0;
    {
        auto other = sitetest::alpha(&peeked_track);
        auto p = sitetest::peeker(other.get(), &peeker_track);
        p.start();  // co_await Peek: begins the await flow, does not suspend
        EXPECT_TRUE(p.get().done());
        other.start();  // completes afterwards
        EXPECT_TRUE(other.get().done());
    }
    File f = save_and_load("coro_flows2.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    ASSERT_TRUE(is_fiber(f, waits_track));
    ASSERT_TRUE(is_fiber(f, quiet_track));
    ASSERT_TRUE(is_fiber(f, early_track));
    ASSERT_TRUE(is_fiber(f, peeker_track));
    ASSERT_TRUE(is_fiber(f, peeked_track));
    size_t early = 0, peeks = 0;
    for (const auto& kv : flow_chains(f)) {
        const FlowChain& c = kv.second;
        for (const FlowRec* s : c.steps) EXPECT_NE(s->track, peeked_track);  // no "done" step of the peeked coroutine
        if (!c.begin) continue;
        if (c.begin->track == early_track) {
            // begun by the note inside the coroutine, a step at the suspension point, ended by the resumption
            ++early;
            EXPECT_EQ(c.begins, 1);
            ASSERT_EQ(c.steps.size(), 1);
            EXPECT_EQ(c.steps[0]->track, early_track);
            EXPECT_EQ(bound_zone(f, c.steps[0]), "ne_zone");
            ASSERT_TRUE(c.end);
            EXPECT_EQ(c.end->track, early_track);
        } else if (c.begin->track == peeker_track) {
            ++peeks;
            EXPECT_EQ(bound_zone(f, c.begin), "pk_zone");
            EXPECT_TRUE(c.steps.empty());
            ASSERT_TRUE(c.end);
            EXPECT_EQ(bound_zone(f, c.end), "pk_zone");
        }
    }
    EXPECT_EQ(early, 1);
    EXPECT_EQ(peeks, 1);
    size_t plain = 0, with_waker = 0;
    for (const auto& kv : flow_chains(f)) {
        const FlowChain& c = kv.second;
        if (!c.begin || c.begin->track != waits_track) continue;
        ASSERT_TRUE(c.end);
        EXPECT_EQ(c.end->track, waits_track);
        EXPECT_EQ(bound_zone(f, c.begin), "sw_zone");
        EXPECT_EQ(bound_zone(f, c.end), "sw_zone");
        EXPECT_EQ(f.str(c.begin->name_id), "suspend");
        EXPECT_EQ(f.str(c.end->name_id), "resume");
        EXPECT_LE(c.begin->t, c.end->t);
        if (c.steps.empty()) {
            ++plain;
        } else {
            ASSERT_EQ(c.steps.size(), 1);
            EXPECT_EQ(c.steps[0]->track, main_track);
            EXPECT_EQ(bound_zone(f, c.steps[0]), "sw_wake");
            ++with_waker;
        }
    }
    EXPECT_EQ(plain, 1);
    EXPECT_EQ(with_waker, 1);
    // svkt_flow_create = false, svkt_flow_await = false: a parent awaiting its child records no flow at all
    const Zone* all = nullptr;
    for (const auto& z : f.zones)
        if (f.name_of(z) == "quiet_all") all = &z;
    ASSERT_TRUE(all);
    ASSERT_EQ(zones_named(f, "quiet_zone").size(), 1);
    for (const auto& fl : f.flows) EXPECT_FALSE((fl.t >= all->t0 && fl.t <= all->t1));
}
