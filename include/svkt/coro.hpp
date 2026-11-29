// SVKT - C++20 coroutine support (DESIGN 1.8).
//
// Baseline (any coroutine library): declare an svkt::Fiber in the coroutine body and record with
// SVKT_FIBER_ZONE(fiber, "name"), see svkt.hpp. This header adds:
//
//  * svkt::FiberScope: manual RAII enter/leave of a fiber on the current thread. While entered,
//    ordinary SVKT_ZONE / SVKT_INSTANT / ... (also in synchronous callees) record on the fiber's
//    track, and the thread's track receives a FiberSlice for the interval. Must be destroyed on
//    the thread that created it and must NOT span a co_await.
//
//  * svkt::coro::TracedPromise<Derived>: optional automatic mode for coroutine types you own.
//    Derive your promise_type from it (CRTP). It owns a Fiber, wraps every co_await (via
//    await_transform), the initial/final suspend points and co_yield, so the fiber is entered on
//    every resumption and left at every suspension, whichever thread resumes it. It also records
//    one zone spanning the coroutine's lifetime on its fiber track (visible as an open zone while
//    the coroutine is suspended).
//
//      struct Task { struct promise_type : svkt::coro::TracedPromise<promise_type> {
//          static constexpr const char* svkt_name = "fetch";        // optional fiber/zone name
//          Task get_return_object();
//          void return_void() {}  void unhandled_exception();
//          // optional hooks (defaults: std::suspend_always for both):
//          std::suspend_always svkt_initial_suspend() noexcept { return {}; }
//          FinalAwaiter svkt_final_suspend() noexcept { return {}; }
//          // co_yield support: Awaiter svkt_yield_value(T v);
//          // custom await_transform: decltype(auto) svkt_await_transform(X&& x);
//      }; ... };
//
//    Do not define initial_suspend / final_suspend / await_transform / yield_value yourself;
//    use the svkt_* hooks instead (the mixin wraps their results).
//    Rename at runtime from inside the coroutine: co_await svkt::coro::rename{"conn 17"};
//
//    One promise type for many coroutine functions (a generic Task<T>): name each coroutine after
//    its function instead of the promise type by handing the mixin the coroutine's source location.
//    A defaulted svkt::coro::Site argument of get_return_object() is evaluated in the coroutine:
//
//          Task get_return_object(svkt::coro::Site site = {}) {
//              svkt_set_site(site);  // before the coroutine first runs
//              return Task(std::coroutine_handle<promise_type>::from_promise(*this));
//          }
//
//    svkt::coro::Site is the coroutine's std::source_location (one converts to it implicitly); use
//    it instead of a defaulted std::source_location::current() argument, which g++ 13 rejects at
//    -O0 ("taking address of an immediate function", GCC PR 110855).
//    The fiber track and the lifetime zone are then named with the short function name
//    ("Net::Gateway::fetch", shortened the same way as the viewer shortens fiber names), and the
//    lifetime zone carries the full
//    signature and, where the compiler reports them, file and line. The zone has the whole name;
//    the fiber track its first 47 bytes (the viewer shows and groups by the zone's name then).
//    A lambda coroutine is named after the function around it and its line, "fn::<lambda:31>",
//    by g++ and clang (the lambda's first line with clang, its last with g++; their own text
//    repeats the parameter list of fn, and clang's is the same for every lambda in fn), and
//    "fn::<lambda_1>::operator ()" by MSVC, which numbers them. What compilers report (measured):
//    g++ 11 and clang 18 function, file and line; MSVC 19.5x the same in get_return_object() but
//    only the function in a promise constructor's default argument; MSVC 19.3x only the function;
//    clang 15 nothing (the call is ignored and svkt_name stays). The line is the one the compiler
//    assigns to the implicit call: the function's closing brace (g++, MSVC) or its name (clang).
//    The location must not be captured in a base class or an implicit constructor: it then names
//    the promise type. Sites are kept in a fixed table (4096 coroutine functions per process;
//    further ones keep svkt_name).
//
//    Flows recorded by the mixin (arrows in the viewer; each is a begin and an end Flow record,
//    plus one per step):
//      - creation: from the zone in which the coroutine was created (its creator's current zone)
//        to the coroutine's first slice. Switch off: static constexpr bool svkt_flow_create = false;
//      - await ("A waits for B"): when the awaiter of a co_await names the coroutine it waits for,
//        from the co_await in A, through B's completion (its final suspend), to A's resumption.
//        The awaiter names it with a member returning B's typed handle:
//            std::coroutine_handle<promise_type> svkt_awaited() const noexcept { return h; }
//        (an awaiter without it, or of an untraced coroutine, records nothing). The mixin calls it
//        right before the awaiter's await_suspend() and, if A did suspend, right before its
//        await_resume(), and writes a flow id into B's promise both times: B's frame must be alive
//        then (as it is for an awaiter that reads B's result in await_resume()), so do not add the
//        member for coroutines that destroy themselves when they complete. If A is destroyed
//        while it waits, B's completion is the last point of the arrow.
//        Switch off: static constexpr bool svkt_flow_await = false;
//      - suspension (off by default): static constexpr bool svkt_flow_suspend = true; begins a flow
//        at every other suspension point too (co_await of an event, a timer, the scheduler,
//        co_yield); it ends at the resumption. Without a note_wake() from the resumer this arrow
//        stays on the fiber's own track.
//    A note_wake() while one of these flows is on its way into the coroutine adds the waker as a
//    step instead of beginning an arrow of its own: creator -> waker -> first slice,
//    co_await -> waker -> resumption.
//
//    Compile-time switches: everything TracedPromise records is Normal level, so like the SVKT_*
//    macros it compiles out in translation units built with SVKT_ENABLED=0 or
//    SVKT_MIN_COMPILE_LEVEL > 1: TracedPromise<D> is then BasicTracedPromise<D, false>, which
//    only forwards the svkt_* hooks (no fiber, nothing recorded; svkt_fiber() does not exist,
//    note_wake(handle) is a no-op). FiberScope, like Fiber and Zone, is explicit API and stays
//    functional (guard it yourself, or use SVKT_FIBER_ZONE, if it must vanish too).
//    The two settings give YOUR promise_type a different base and layout under the same name, so
//    every translation unit that uses a TracedPromise-derived type (typically a Task<T> in a shared
//    header) must agree on SVKT_ENABLED and on the side of SVKT_MIN_COMPILE_LEVEL (<= 1 or > 1):
//    set them project-wide. Mixing them violates the ODR and corrupts memory (an awaiter compiled
//    in a stripped TU writes the continuation where the instrumented frame keeps its Fiber).
//
//  * svkt::coro::note_wake(fiber_or_handle): executors call it when posting a coroutine for
//    resumption (before handing the handle to another thread): it records a flow begin in the
//    poster's current zone and stores the id in the fiber; the next *entry* of the fiber (a
//    FiberScope, or a TracedPromise resumption) consumes it and records the matching flow end on
//    the fiber, so the viewer draws an arrow from waker to wakee. If a flow is already pending in
//    the fiber (an earlier note_wake(), or a TracedPromise flow, see above), the poster's zone
//    becomes a step of that flow instead. Recording with SVKT_FIBER_ZONE
//    without entering the fiber does not consume it: call note_wake() only for a continuation
//    that will enter the fiber, otherwise the arrow stays open until a later entry (or forever).
//    With FiberScope, leave the fiber before the continuation can run: call note_wake() inside the
//    scope (the arrow then starts on the fiber track), end the scope, then post. A fiber is
//    entered on one thread at a time, so a continuation that another thread starts while the
//    poster is still inside its scope does not enter (FiberScope::entered() == false): it records
//    on that thread's track and the pending wake-up is not consumed. TracedPromise already works
//    this way (leave protocol below).
//    The point is named "wake" in viewers. SVKT_NOTE_WAKE(fiber_or_handle, "post") (end of this
//    header) is the same call with a name of the application's own, e.g. "post" for a hand-over
//    to another scheduler.
//
// Leave protocol of the wrappers (normative, DESIGN 1.8): in await_suspend the fiber is left
// first (FiberSlice recorded, the thread's previous context restored, ownership released), then
// the inner await_suspend(h) is called and its result returned unchanged; nothing of the frame
// is touched afterwards (another thread may already have resumed or destroyed it). The fiber is
// re-entered only in await_resume; if the inner await_suspend throws, it is re-entered and the
// exception rethrown.
//
// The header compiles without exception support (-fno-exceptions; MSVC without /EHsc): the
// wrappers then call the inner await_suspend without a try block.
#pragma once

#include <svkt/svkt.hpp>

#include <cassert>
#include <coroutine>
#include <atomic>
#include <cstring>
#include <memory>
#include <source_location>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace svkt {

namespace detail {
// Implemented in src/client/coro.cpp.
// Records a flow begin in the calling context's innermost zone and stores the id in the fiber
// as the fiber's pending flow. If the fiber already has a pending flow, a step of that flow is
// recorded instead and it stays pending.
void fiber_note_wake(Fiber& fiber) noexcept;
// The same, the point recorded at `loc` (its name is the point's name instead of "wake"): SVKT_NOTE_WAKE.
void fiber_note_wake(Fiber& fiber, const SourceLoc& loc) noexcept;
// Called right after a successful fiber_enter(): records the flow end of the pending flow.
void fiber_resumed(Fiber& fiber) noexcept;
// TracedPromise flows. fiber_flow_begin() records a flow begin in the calling context's innermost
// zone and makes it the fiber's pending flow (ended by its next entry); if a flow is pending
// already (a wake-up noted early), it records a step of that one instead. Returns the flow's id
// (0: nothing recorded) and also stores it in *also if given. kind: 0 creation (called by the
// creator), 1 await, 2 suspension (both called inside the fiber). fiber_flow_done() records a
// step of flow `id` in the calling context.
uint64_t fiber_flow_begin(Fiber& fiber, uint8_t kind, std::atomic<uint64_t>* also) noexcept;
void fiber_flow_done(uint64_t id) noexcept;
// Static location of the lifetime zones of coroutines without a site.
extern SourceLoc g_coro_lifetime_loc;
// One coroutine function: the location of its lifetime zones (registered when the site is made,
// so the strings of the std::source_location are not read again) and its fiber name. Sites live in
// a fixed table inside the library.
struct CoroSite {
    SourceLoc loc{nullptr, nullptr, nullptr, 0, 0, Level::Detail};
    char name[48]{};
};
// Site of the coroutine function with this std::source_location (keyed by the addresses of the
// strings and the line). nullptr: no function name, the library is not active, or the table is full.
const CoroSite* coro_site(const char* function, const char* file, uint32_t line) noexcept;
}  // namespace detail

// Manual enter/leave of a fiber on the current thread (see the header comment).
// The layout and the stores do not depend on NDEBUG (only the assert does), so translation units
// compiled with and without NDEBUG can share this inline class.
// The Fiber may be destroyed inside the scope (~Fiber leaves it): the scope then leaves nothing,
// so an enclosing entered fiber stays entered. The scope leaves its own fiber by identity: a fiber
// still entered above it when it ends (a TracedPromise coroutine resumed inside the scope whose
// exception escaped through a rethrowing unhandled_exception()) is left first.
class FiberScope {
public:
    explicit FiberScope(Fiber& fiber) noexcept
        : entered_(detail::fiber_enter(fiber)), thread_(std::this_thread::get_id()), track_(fiber.track_id()) {
        if (entered_) detail::fiber_resumed(fiber);
    }
    ~FiberScope() {
        assert(thread_ == std::this_thread::get_id() &&
               "svkt::FiberScope destroyed on another thread (spanned a co_await?)");
        if (entered_) detail::fiber_leave_to(track_);
    }
    FiberScope(const FiberScope&) = delete;
    FiberScope& operator=(const FiberScope&) = delete;
    // false if the fiber could not be entered (held by another thread, library inactive, ...);
    // events then record on the thread's own track.
    bool entered() const noexcept { return entered_; }

private:
    bool entered_;
    std::thread::id thread_;
    uint64_t track_;  // the fiber's (a destroyed Fiber cannot be asked any more)
};

namespace coro {

// co_await svkt::coro::rename{"name"} inside a TracedPromise coroutine renames its fiber track
// (and lifetime zone). Never suspends.
struct rename {
    std::string_view name;
};

inline void note_wake(Fiber& fiber) noexcept { svkt::detail::fiber_note_wake(fiber); }
// With the source location of the point (what SVKT_NOTE_WAKE passes).
inline void note_wake(Fiber& fiber, const SourceLoc& loc) noexcept { svkt::detail::fiber_note_wake(fiber, loc); }

namespace detail {

// Awaiter of an awaitable expression, as the compiler would obtain it: member operator co_await,
// else free operator co_await (ADL), else the expression itself.
template <class T>
decltype(auto) get_awaiter(T&& t) {
    if constexpr (requires { static_cast<T&&>(t).operator co_await(); }) {
        return static_cast<T&&>(t).operator co_await();
    } else if constexpr (requires { operator co_await(static_cast<T&&>(t)); }) {
        return operator co_await(static_cast<T&&>(t));
    } else {
        return static_cast<T&&>(t);
    }
}

}  // namespace detail

// Source location of a coroutine function, for svkt_set_site(): a defaulted `svkt::coro::Site site = {}`
// argument of get_return_object() captures the coroutine's location (header comment). A std::source_location
// converts to it implicitly. Holds the addresses of the location's strings (static storage), not copies.
class Site {
public:
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
    // g++ 13 rejects std::source_location::current() in this default argument at -O0 (GCC PR 110855): the
    // builtin that current() wraps is not consteval and gives the same strings and line.
    Site(decltype(__builtin_source_location()) loc = __builtin_source_location()) noexcept
        : function_(loc->_M_function_name), file_(loc->_M_file_name), line_(loc->_M_line) {}
    Site(const std::source_location& loc) noexcept
        : function_(loc.function_name()), file_(loc.file_name()), line_(loc.line()) {}
#else
    Site(const std::source_location& loc = std::source_location::current()) noexcept
        : function_(loc.function_name()), file_(loc.file_name()), line_(loc.line()) {}
#endif
    const char* function_name() const noexcept { return function_; }
    const char* file_name() const noexcept { return file_; }
    uint32_t line() const noexcept { return line_; }

private:
    const char* function_;
    const char* file_;
    uint32_t line_;
};

// Non-template part of the mixin: the fiber, the "entered on this thread" flag and the lifetime
// zone. All members are only touched by the thread currently running the coroutine, except
// done_flow_ (stored by the thread on which another coroutine starts to wait for this one).
class TracedPromiseBase {
public:
    Fiber& svkt_fiber() noexcept { return fiber_; }
    bool svkt_entered() const noexcept { return entered_; }

    // Enters the fiber on the calling thread (idempotent). First entry also begins the lifetime
    // zone. Used by the awaiter wrappers.
    void svkt_enter() noexcept {
        if (entered_) return;
        entered_ = svkt::detail::fiber_enter(fiber_);
        if (!life_begun_) {
            life_begun_ = true;
            svkt::detail::zone_begin_fiber(life_, *life_loc_, fiber_);
        }
        if (entered_) svkt::detail::fiber_resumed(fiber_);
    }
    // Leaves the fiber (records the FiberSlice, restores the thread's previous context). By identity
    // (fiber_leave_to): a fiber left entered above this one (a coroutine resumed from here whose
    // exception escaped through a rethrowing unhandled_exception(), its frame still alive) is left
    // first, so this coroutine really leaves the thread and can be entered again elsewhere.
    void svkt_leave() noexcept {
        if (!entered_) return;
        entered_ = false;
        svkt::detail::fiber_leave_to(fiber_.track_id());
    }
    // At the final suspend point: ends the lifetime zone and leaves for good. A coroutine that
    // waits for this one (svkt_flow_await) gets a step of its flow in the lifetime zone first.
    void svkt_finish() noexcept {
        if (entered_) {
            if (const uint64_t id = done_flow_.load(std::memory_order_acquire)) svkt::detail::fiber_flow_done(id);
        }
        end_life();
        svkt_leave();
    }
    void svkt_rename(std::string_view name) noexcept {
        fiber_.set_name(name);
        set_name_buf(name);
    }
    // Names the fiber and its lifetime zone after the coroutine function at `loc` (header comment).
    // Call it before the coroutine first runs: in get_return_object() or the promise constructor.
    // Calls after it first ran, and locations without a function name, change nothing.
    void svkt_set_site(const Site& loc) noexcept {
        if (life_begun_) return;
        const svkt::detail::CoroSite* const site =
            svkt::detail::coro_site(loc.function_name(), loc.file_name(), loc.line());
        if (!site) return;
        fiber_.set_name(site->name);
        life_loc_ = &site->loc;
        name_[0] = '\0';  // the zone takes its name from the site
    }
    // Called inside the coroutine right before it suspends (by the awaiter wrappers): begins the
    // flow that its next resumption ends. svkt_flow_await: the coroutine waits for `awaited`, whose
    // completion becomes a step of the flow; returns the flow's id (0: none).
    uint64_t svkt_flow_await(TracedPromiseBase& awaited) noexcept {
        return entered_ ? svkt::detail::fiber_flow_begin(fiber_, 1, &awaited.done_flow_) : 0;
    }
    void svkt_flow_suspend() noexcept {
        if (entered_) svkt::detail::fiber_flow_begin(fiber_, 2, nullptr);
    }
    // Called on the coroutine that was awaited with flow `id`, when the waiting coroutine continues
    // (resumed, or not suspended after all): a completion after this is not a step of that flow any
    // more (the waiter may have been resumed by something else). Load and store, not a
    // compare-exchange: a second waiter that registers in between loses its step, nothing else.
    void svkt_flow_await_over(uint64_t id) noexcept {
        if (done_flow_.load(std::memory_order_relaxed) == id) done_flow_.store(0, std::memory_order_relaxed);
    }

protected:
    // create_flow: record the creation flow (the constructor runs in the creator's context).
    TracedPromiseBase(std::string_view name, bool create_flow) noexcept : fiber_(name) {
        set_name_buf(name);
        life_.ctx = nullptr;
        if (create_flow) svkt::detail::fiber_flow_begin(fiber_, 0, nullptr);
    }
    // Destroyed without passing final_suspend: suspended at another point (cancellation), or the
    // body's exception escaped through a rethrowing unhandled_exception() (the coroutine then
    // counts as suspended at its final point, but final_suspend() is never evaluated, so the
    // fiber may still be entered on the thread that ran it). The lifetime zone ends here, and
    // ~Fiber (member, destroyed right after) leaves the fiber if it is still entered on the
    // calling thread. Until then the escaped fiber stays entered on that thread: events of the
    // code that caught the exception record on its track, up to the next leave of an enclosing
    // FiberScope or TracedPromise there (its next suspension), which leaves the escaped fiber too
    // (fiber_leave_to). Destroying such a frame on another thread than the one the exception
    // escaped on, while that thread has not left the fiber, cannot be repaired: do not.
    ~TracedPromiseBase() { end_life(); }

public:
    TracedPromiseBase(const TracedPromiseBase&) = delete;
    TracedPromiseBase& operator=(const TracedPromiseBase&) = delete;

private:
    void end_life() noexcept {
        if (life_begun_ && life_.ctx) {
            svkt::detail::Payload p;
            if (name_[0]) svkt::detail::pl_name(p, std::string_view(name_));
            svkt::detail::zone_end_payload(life_, p);
            life_.ctx = nullptr;
        }
    }

    void set_name_buf(std::string_view name) noexcept {
        const size_t n = svkt::detail::utf8_fit(name, sizeof(name_) - 1);
        if (n) std::memcpy(name_, name.data(), n);
        name_[n] = '\0';
    }

    Fiber fiber_;
    svkt::detail::ZoneState life_;
    const SourceLoc* life_loc_ = &svkt::detail::g_coro_lifetime_loc;
    // Flow of a coroutine waiting for this one (0 = none): a step is recorded at completion.
    std::atomic<uint64_t> done_flow_{0};
    bool entered_ = false;
    bool life_begun_ = false;
    char name_[48];  // runtime name of the lifetime zone ("" = the name of *life_loc_)
};

// Base of BasicTracedPromise<D, false> (compiled-out TracedPromise): the TracedPromiseBase
// interface that coroutine and executor code calls, without a fiber, all no-ops.
class TracedPromiseOff {
public:
    bool svkt_entered() const noexcept { return false; }
    void svkt_enter() noexcept {}
    void svkt_leave() noexcept {}
    void svkt_finish() noexcept {}
    void svkt_rename(std::string_view) noexcept {}
    void svkt_set_site(const Site&) noexcept {}
};

// note_wake for coroutines whose promise derives from TracedPromise.
template <class P>
    requires std::is_base_of_v<TracedPromiseBase, P>
inline void note_wake(std::coroutine_handle<P> h) noexcept {
    svkt::detail::fiber_note_wake(static_cast<TracedPromiseBase&>(h.promise()).svkt_fiber());
}
template <class P>
    requires std::is_base_of_v<TracedPromiseOff, P>
inline void note_wake(std::coroutine_handle<P>) noexcept {}
template <class P>
    requires std::is_base_of_v<TracedPromiseBase, P>
inline void note_wake(std::coroutine_handle<P> h, const SourceLoc& loc) noexcept {
    svkt::detail::fiber_note_wake(static_cast<TracedPromiseBase&>(h.promise()).svkt_fiber(), loc);
}
template <class P>
    requires std::is_base_of_v<TracedPromiseOff, P>
inline void note_wake(std::coroutine_handle<P>, const SourceLoc&) noexcept {}

namespace detail {

// Flows begun at a suspension point (TracedAwaiter's Flows argument).
inline constexpr unsigned kFlowAwait = 1, kFlowSuspend = 2;

// The traced coroutine an awaiter waits for: the promise of its svkt_awaited() handle, or nullptr
// (no such member, a null handle, or a promise that is not traced). Every branch returns on its own:
// a return after the if-constexpr chain is unreachable code to MSVC /Od /W4 (C4702).
template <class A>
TracedPromiseBase* awaited_promise(A& aw) noexcept {
    if constexpr (requires { aw.svkt_awaited(); }) {
        static_assert(
            requires { aw.svkt_awaited().promise(); },
            "svkt_awaited() must return the typed std::coroutine_handle<promise_type> of the awaited coroutine");
        using P = std::remove_cvref_t<decltype(aw.svkt_awaited().promise())>;
        if constexpr (std::is_base_of_v<TracedPromiseBase, P>) {
            const auto h = aw.svkt_awaited();
            return h ? static_cast<TracedPromiseBase*>(std::addressof(h.promise())) : nullptr;
        } else {
            return nullptr;
        }
    } else {
        return nullptr;
    }
}

// Wraps the awaiter of one co_await / co_yield / initial suspend. Src is the awaitable as passed
// (T& / T&& of an expression that lives for the whole co_await full-expression, or an owned T),
// Aw the awaiter obtained from it (a reference into src for plain awaiters). Flows: which flows
// begin when this awaiter suspends the coroutine (kFlowAwait, kFlowSuspend).
template <class Src, unsigned Flows>
class TracedAwaiter {
public:
    using Aw = decltype(get_awaiter(std::declval<Src&&>()));

    TracedAwaiter(Src&& src, TracedPromiseBase* p)
        : src_(static_cast<Src&&>(src)), aw_(get_awaiter(static_cast<Src&&>(src_))), p_(p) {}
    TracedAwaiter(const TracedAwaiter&) = delete;
    TracedAwaiter& operator=(const TracedAwaiter&) = delete;

    bool await_ready() { return static_cast<bool>(aw_.await_ready()); }

    template <class P>
    decltype(auto) await_suspend(std::coroutine_handle<P> h) {
        TracedPromiseBase* const p = p_;  // local copy: *this may be gone after (2)
        // (0) a flow that starts at this suspension point is recorded on the fiber, before it is
        // left. It stays pending until the next entry, also when (2) throws or does not suspend.
        if constexpr ((Flows & kFlowAwait) != 0) {
            if (TracedPromiseBase* const awaited = awaited_promise(aw_)) {
                await_flow_ = p->svkt_flow_await(*awaited);
            } else {
                if constexpr ((Flows & kFlowSuspend) != 0) p->svkt_flow_suspend();
            }
        } else if constexpr ((Flows & kFlowSuspend) != 0) {
            p->svkt_flow_suspend();
        }
        // (1) leave first: slice end, previous context restored, ownership released.
        p->svkt_leave();
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
            return inner_suspend(h);
        } catch (...) {
            // (5) the coroutine was not suspended (so this awaiter is intact): it continues on this
            // thread with the exception
            p->svkt_enter();
            await_over();
            throw;
        }
#else
        return inner_suspend(h);  // no exceptions: (5) cannot happen
#endif
    }

    decltype(auto) await_resume() {
        p_->svkt_enter();  // (4) re-enter (idempotent: await_ready() == true never left)
        await_over();
        return aw_.await_resume();
    }

private:
    // (2) inner await_suspend; (3) its result is returned unchanged and nothing of the frame (this
    // awaiter, the promise) is touched afterwards.
    template <class P>
    decltype(auto) inner_suspend(std::coroutine_handle<P> h) {
        using R = decltype(aw_.await_suspend(h));
        if constexpr (std::is_void_v<R>) {
            aw_.await_suspend(h);
            return;
        } else {
            return aw_.await_suspend(h);
        }
    }

    // The wait of an await flow is over: the awaited coroutine forgets the flow (it may complete
    // later, when this coroutine was resumed by something else or did not suspend).
    void await_over() noexcept {
        if constexpr ((Flows & kFlowAwait) != 0) {
            if (await_flow_ == 0) return;
            if (TracedPromiseBase* const awaited = awaited_promise(aw_)) awaited->svkt_flow_await_over(await_flow_);
            await_flow_ = 0;
        }
    }

    Src src_;
    Aw aw_;
    TracedPromiseBase* p_;
    uint64_t await_flow_ = 0;  // id of the await flow begun at this suspension (0: none)
};

// final_suspend wrapper: the coroutine body is finished, so the lifetime zone is closed and the
// fiber left before the final awaiter runs (it may destroy the frame or transfer elsewhere).
template <class A>
class FinalAwaiter {
public:
    FinalAwaiter(A&& a, TracedPromiseBase* p) noexcept : aw_(static_cast<A&&>(a)), p_(p) {}
    bool await_ready() noexcept {
        p_->svkt_finish();
        return static_cast<bool>(aw_.await_ready());
    }
    template <class P>
    decltype(auto) await_suspend(std::coroutine_handle<P> h) noexcept {
        return aw_.await_suspend(h);
    }
    decltype(auto) await_resume() noexcept { return aw_.await_resume(); }

private:
    A aw_;
    TracedPromiseBase* p_;
};

template <class D>
constexpr const char* promise_name() {
    if constexpr (requires { D::svkt_name; }) return D::svkt_name;
    else return "coroutine";
}
// Flow switches of a promise type (header comment).
template <class D>
constexpr bool flow_create() {
    if constexpr (requires { D::svkt_flow_create; }) return D::svkt_flow_create;
    else return true;
}
template <class D>
constexpr unsigned suspend_flows() {
    unsigned f = kFlowAwait;
    if constexpr (requires { D::svkt_flow_await; }) f = D::svkt_flow_await ? kFlowAwait : 0u;
    if constexpr (requires { D::svkt_flow_suspend; }) f |= D::svkt_flow_suspend ? kFlowSuspend : 0u;
    return f;
}

}  // namespace detail

// On = true: instrumented (see the header comment); On = false: compiled out.
template <class Derived, bool On>
class BasicTracedPromise;

template <class Derived>
class BasicTracedPromise<Derived, true> : public TracedPromiseBase {
public:
    BasicTracedPromise() noexcept
        : TracedPromiseBase(detail::promise_name<Derived>(), detail::flow_create<Derived>()) {}

    auto initial_suspend() {
        using A = decltype(derived().svkt_initial_suspend());
        return detail::TracedAwaiter<A, 0u>(derived().svkt_initial_suspend(), this);
    }

    auto final_suspend() noexcept {
        using A = decltype(derived().svkt_final_suspend());
        static_assert(!std::is_reference_v<A>, "svkt_final_suspend() must return the awaiter by value");
        return detail::FinalAwaiter<A>(derived().svkt_final_suspend(), this);
    }

    std::suspend_never await_transform(coro::rename r) noexcept {
        svkt_rename(r.name);
        return {};
    }

    template <class T>
    auto await_transform(T&& expr) {
        if constexpr (requires { derived().svkt_await_transform(static_cast<T&&>(expr)); }) {
            using S = decltype(derived().svkt_await_transform(static_cast<T&&>(expr)));
            return detail::TracedAwaiter<S, detail::suspend_flows<Derived>()>(
                derived().svkt_await_transform(static_cast<T&&>(expr)), this);
        } else {
            return detail::TracedAwaiter<T&&, detail::suspend_flows<Derived>()>(static_cast<T&&>(expr), this);
        }
    }

    template <class T>
    auto yield_value(T&& value) {
        using S = decltype(derived().svkt_yield_value(static_cast<T&&>(value)));
        return detail::TracedAwaiter<S, detail::suspend_flows<Derived>() & detail::kFlowSuspend>(
            derived().svkt_yield_value(static_cast<T&&>(value)), this);
    }

    // Default hooks (hidden by Derived's own definitions).
    std::suspend_always svkt_initial_suspend() noexcept { return {}; }
    std::suspend_always svkt_final_suspend() noexcept { return {}; }

private:
    Derived& derived() noexcept { return static_cast<Derived&>(*this); }
};

template <class Derived>
class BasicTracedPromise<Derived, false> : public TracedPromiseOff {
public:
    decltype(auto) initial_suspend() { return derived().svkt_initial_suspend(); }

    auto final_suspend() noexcept {
        using A = decltype(derived().svkt_final_suspend());
        static_assert(!std::is_reference_v<A>, "svkt_final_suspend() must return the awaiter by value");
        return derived().svkt_final_suspend();
    }

    std::suspend_never await_transform(coro::rename) noexcept { return {}; }

    // The awaitable is passed through unchanged (a reference to the operand, which lives until
    // the end of the co_await full-expression).
    template <class T>
    decltype(auto) await_transform(T&& expr) {
        if constexpr (requires { derived().svkt_await_transform(static_cast<T&&>(expr)); }) {
            return derived().svkt_await_transform(static_cast<T&&>(expr));
        } else {
            return static_cast<T&&>(expr);
        }
    }

    template <class T>
    decltype(auto) yield_value(T&& value) {
        return derived().svkt_yield_value(static_cast<T&&>(value));
    }

    std::suspend_always svkt_initial_suspend() noexcept { return {}; }
    std::suspend_always svkt_final_suspend() noexcept { return {}; }

private:
    Derived& derived() noexcept { return static_cast<Derived&>(*this); }
};

// Whether TracedPromise instruments coroutines in this translation unit (see the header comment).
// Selected through an alias declaration, so svkt's own classes are never defined differently in
// two translation units. A promise_type derived from TracedPromise is: all translation units that
// share such a type must use the same setting (header comment).
#define SVKT_CORO_ON_ \
    ((SVKT_ENABLED) != 0 && ::svkt::detail::level_ge(static_cast<int>(::svkt::Level::Normal), SVKT_MIN_COMPILE_LEVEL))

template <class Derived>
using TracedPromise = BasicTracedPromise<Derived, SVKT_CORO_ON_>;

}  // namespace coro
}  // namespace svkt

// SVKT_NOTE_WAKE(fiber_or_handle, "post"): svkt::coro::note_wake() with a name for the point (a string literal)
// instead of "wake": what the hand-over is, e.g. "post" where a coroutine is given to another scheduler. Viewers
// show the name next to the point. Compiled out like the other macros (SVKT_ENABLED=0, SVKT_MIN_COMPILE_LEVEL above
// Normal: the arguments are not evaluated). The macro's name is provisional.
#if SVKT_ENABLED
#define SVKT_NOTE_WAKE(target, name)                                   \
    do {                                                               \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {         \
            SVKT_LOC_(svkt_wake_loc_, name, ::svkt::Level::Normal, 0); \
            ::svkt::coro::note_wake((target), svkt_wake_loc_);         \
        }                                                              \
    } while (0)
#else
#define SVKT_NOTE_WAKE(target, name) SVKT_DISCARD_(target, name)
#endif
