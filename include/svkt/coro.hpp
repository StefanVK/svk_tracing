// SVKT — C++20 coroutine support (DESIGN 1.8).
//
// Baseline (any coroutine library): declare an svkt::Fiber in the coroutine body and record with
// SVKT_FIBER_ZONE(fiber, "name") — see svkt.hpp. This header adds:
//
//  * svkt::FiberScope — manual RAII enter/leave of a fiber on the current thread. While entered,
//    ordinary SVKT_ZONE / SVKT_INSTANT / ... (also in synchronous callees) record on the fiber's
//    track, and the thread's track receives a FiberSlice for the interval. Must be destroyed on
//    the thread that created it and must NOT span a co_await.
//
//  * svkt::coro::TracedPromise<Derived> — optional automatic mode for coroutine types you own.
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
//  * svkt::coro::note_wake(fiber_or_handle) — executors call it when posting a coroutine for
//    resumption (before handing the handle to another thread): it records a flow begin in the
//    poster's current zone and stores the id in the fiber; the next *entry* of the fiber (a
//    FiberScope, or a TracedPromise resumption) consumes it and records the matching flow end on
//    the fiber, so the viewer draws an arrow from waker to wakee. Recording with SVKT_FIBER_ZONE
//    without entering the fiber does not consume it: call note_wake() only for a continuation
//    that will enter the fiber, otherwise the arrow stays open until a later entry (or forever).
//    With FiberScope, leave the fiber before the continuation can run: call note_wake() inside the
//    scope (the arrow then starts on the fiber track), end the scope, then post. A fiber is
//    entered on one thread at a time, so a continuation that another thread starts while the
//    poster is still inside its scope does not enter (FiberScope::entered() == false): it records
//    on that thread's track and the pending wake-up is not consumed. TracedPromise already works
//    this way (leave protocol below).
//
// Leave protocol of the wrappers (normative, DESIGN 1.8): in await_suspend the fiber is left
// first (FiberSlice recorded, the thread's previous context restored, ownership released), then
// the inner await_suspend(h) is called and its result returned unchanged; nothing of the frame
// is touched afterwards (another thread may already have resumed or destroyed it). The fiber is
// re-entered only in await_resume; if the inner await_suspend throws, it is re-entered and the
// exception rethrown.
#pragma once

#include <svkt/svkt.hpp>

#include <cassert>
#include <coroutine>
#include <cstring>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace svkt {

namespace detail {
// Implemented in src/client/coro.cpp.
// Records a flow begin in the calling context's innermost zone and stores the id in the fiber
// (replacing a pending, not yet consumed one).
void fiber_note_wake(Fiber& fiber) noexcept;
// Called right after a successful fiber_enter(): records the flow end of a pending wake-up.
void fiber_resumed(Fiber& fiber) noexcept;
// Static location of coroutine lifetime zones.
extern SourceLoc g_coro_lifetime_loc;
}  // namespace detail

// Manual enter/leave of a fiber on the current thread (see the header comment).
// The layout and the stores do not depend on NDEBUG (only the assert does), so translation units
// compiled with and without NDEBUG can share this inline class.
// The Fiber may be destroyed inside the scope (~Fiber leaves it): the scope then leaves nothing,
// so an enclosing entered fiber stays entered.
class FiberScope {
public:
    explicit FiberScope(Fiber& fiber) noexcept
        : entered_(detail::fiber_enter(fiber)), thread_(std::this_thread::get_id()), track_(fiber.track_id()) {
        if (entered_) detail::fiber_resumed(fiber);
    }
    ~FiberScope() {
        assert(thread_ == std::this_thread::get_id() &&
               "svkt::FiberScope destroyed on another thread (spanned a co_await?)");
        if (entered_) detail::fiber_leave_scope(track_);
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

// Non-template part of the mixin: the fiber, the "entered on this thread" flag and the lifetime
// zone. All members are only touched by the thread currently running the coroutine.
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
            svkt::detail::zone_begin_fiber(life_, svkt::detail::g_coro_lifetime_loc, fiber_);
        }
        if (entered_) svkt::detail::fiber_resumed(fiber_);
    }
    // Leaves the fiber (records the FiberSlice, restores the thread's previous context).
    void svkt_leave() noexcept {
        if (!entered_) return;
        entered_ = false;
        svkt::detail::fiber_leave();
    }
    // At the final suspend point: ends the lifetime zone and leaves for good.
    void svkt_finish() noexcept {
        end_life();
        svkt_leave();
    }
    void svkt_rename(std::string_view name) noexcept {
        fiber_.set_name(name);
        set_name_buf(name);
    }

protected:
    explicit TracedPromiseBase(std::string_view name) noexcept : fiber_(name) {
        set_name_buf(name);
        life_.ctx = nullptr;
    }
    // Destroyed without passing final_suspend: suspended at another point (cancellation), or the
    // body's exception escaped through a rethrowing unhandled_exception() (the coroutine then
    // counts as suspended at its final point, but final_suspend() is never evaluated, so the
    // fiber may still be entered on the thread that ran it). The lifetime zone ends here, and
    // ~Fiber (member, destroyed right after) leaves the fiber if it is still entered on the
    // calling thread. Destroying such a frame on another thread than the one the exception
    // escaped on, while that thread has not left the fiber, cannot be repaired: do not.
    ~TracedPromiseBase() { end_life(); }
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
    bool entered_ = false;
    bool life_begun_ = false;
    char name_[48];
};

// Base of BasicTracedPromise<D, false> (compiled-out TracedPromise): the TracedPromiseBase
// interface without a fiber, all no-ops.
class TracedPromiseOff {
public:
    bool svkt_entered() const noexcept { return false; }
    void svkt_enter() noexcept {}
    void svkt_leave() noexcept {}
    void svkt_finish() noexcept {}
    void svkt_rename(std::string_view) noexcept {}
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

namespace detail {

// Wraps the awaiter of one co_await / co_yield / initial suspend. Src is the awaitable as passed
// (T& / T&& of an expression that lives for the whole co_await full-expression, or an owned T),
// Aw the awaiter obtained from it (a reference into src for plain awaiters).
template <class Src>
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
        // (1) leave first: slice end, previous context restored, ownership released.
        TracedPromiseBase* const p = p_;  // local copy: *this may be gone after (2)
        p->svkt_leave();
        using R = decltype(aw_.await_suspend(h));
        try {
            // (2) inner await_suspend; (3) its result is returned unchanged and nothing of the
            // frame (this awaiter, the promise) is touched afterwards.
            if constexpr (std::is_void_v<R>) {
                aw_.await_suspend(h);
                return;
            } else {
                return aw_.await_suspend(h);
            }
        } catch (...) {
            // (5) the coroutine was not suspended: it continues on this thread with the exception
            p->svkt_enter();
            throw;
        }
    }

    decltype(auto) await_resume() {
        p_->svkt_enter();  // (4) re-enter (idempotent: await_ready() == true never left)
        return aw_.await_resume();
    }

private:
    Src src_;
    Aw aw_;
    TracedPromiseBase* p_;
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

}  // namespace detail

// On = true: instrumented (see the header comment); On = false: compiled out.
template <class Derived, bool On>
class BasicTracedPromise;

template <class Derived>
class BasicTracedPromise<Derived, true> : public TracedPromiseBase {
public:
    BasicTracedPromise() noexcept : TracedPromiseBase(detail::promise_name<Derived>()) {}

    auto initial_suspend() {
        using A = decltype(derived().svkt_initial_suspend());
        return detail::TracedAwaiter<A>(derived().svkt_initial_suspend(), this);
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
            return detail::TracedAwaiter<S>(derived().svkt_await_transform(static_cast<T&&>(expr)), this);
        } else {
            return detail::TracedAwaiter<T&&>(static_cast<T&&>(expr), this);
        }
    }

    template <class T>
    auto yield_value(T&& value) {
        using S = decltype(derived().svkt_yield_value(static_cast<T&&>(value)));
        return detail::TracedAwaiter<S>(derived().svkt_yield_value(static_cast<T&&>(value)), this);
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
