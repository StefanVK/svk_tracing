// Out-of-line parts of include/svkt/coro.hpp: waker flows and the lifetime-zone location.
#include <svkt/coro.hpp>

#include "core.hpp"

namespace svkt::detail {

constinit SourceLoc g_coro_lifetime_loc{"coroutine", "", "svkt/coro.hpp", 0, 0, Level::Normal};

namespace {
constinit SourceLoc g_wake_loc{"wake", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_resume_loc{"resume", "", "svkt/coro.hpp", 0, 0, Level::Normal};
}  // namespace

void fiber_note_wake(Fiber& fiber) noexcept {
    Context* c = fiber.context();
    if (!c || !svkt::is_active()) return;
    const uint64_t id = svkt::new_flow_id();
    // standalone flow begin, bound to the poster's innermost open zone
    flow(g_wake_loc, static_cast<uint8_t>(proto::FlowPhase::Begin), id);
    // Published with release: the resumer (another thread) acquires it in fiber_resumed().
    c->wake_flow.store(id, std::memory_order_release);
}

void fiber_resumed(Fiber& fiber) noexcept {
    Context* c = fiber.context();
    if (!c) return;
    // Plain load first: the common case (no pending wake-up) costs no atomic RMW.
    if (c->wake_flow.load(std::memory_order_relaxed) == 0) return;
    const uint64_t id = c->wake_flow.exchange(0, std::memory_order_acq_rel);
    // the fiber is entered on this thread: the flow end binds to its innermost zone
    if (id) flow(g_resume_loc, static_cast<uint8_t>(proto::FlowPhase::End), id);
}

}  // namespace svkt::detail
