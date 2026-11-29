// Out-of-line parts of include/svkt/coro.hpp: flows into a fiber's next entry (wake-ups, TracedPromise
// creation / await / suspension flows), the lifetime-zone location and the coroutine site table.
#include <svkt/coro.hpp>

#include <svkt/func_name.hpp>

#include "core.hpp"

namespace svkt::detail {

constinit SourceLoc g_coro_lifetime_loc{"coroutine", "", "svkt/coro.hpp", 0, 0, Level::Normal};

namespace {
constinit SourceLoc g_wake_loc{"wake", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_resume_loc{"resume", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_create_loc{"create", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_await_loc{"await", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_suspend_loc{"suspend", "", "svkt/coro.hpp", 0, 0, Level::Normal};
constinit SourceLoc g_done_loc{"done", "", "svkt/coro.hpp", 0, 0, Level::Normal};
}  // namespace

// A fiber has at most one pending flow (Context::wake_flow): the flow that its next entry ends. Whoever finds the
// slot empty begins the flow (a TracedPromise coroutine was created or is about to suspend, or a note_wake());
// everybody else until that entry adds a step to it. The slot is claimed with a compare-exchange, so two threads
// that find it empty at the same time (two wakers, or a waker and the coroutine suspending) still make one flow:
// no begin is left without an end.
namespace {

// Flows are Normal: nothing is recorded, and no id is taken, while the runtime level is above it (or the library
// is inactive: the gate is then 0xFF).
inline bool flows_on() noexcept {
    return static_cast<uint8_t>(Level::Normal) >= g_gate.load(std::memory_order_relaxed);
}

// Records a point of the fiber's pending flow in the calling context's innermost zone: the begin of a new flow
// if none was pending, else a step of the pending one. Returns the flow's id.
uint64_t flow_into(Context* c, const SourceLoc& loc) noexcept {
    // Acquire: pairs with the release of whoever began the pending flow.
    uint64_t id = c->wake_flow.load(std::memory_order_acquire);
    bool begun = false;
    if (id == 0) {
        const uint64_t fresh = svkt::new_flow_id();
        // Published before the begin is recorded (release: the entry that ends the flow may be on another
        // thread). That entry cannot come first in any correct use: the caller either is inside the fiber, or
        // has not handed the coroutine to anyone yet (its creator; a poster before it posts).
        begun = c->wake_flow.compare_exchange_strong(id, fresh, std::memory_order_acq_rel, std::memory_order_acquire);
        if (begun) id = fresh;
    }
    // An entry that takes the flow between the load and a step leaves a step recorded after the end, which
    // consumers order by phase (PROTOCOL 5.4).
    flow(loc, static_cast<uint8_t>(begun ? proto::FlowPhase::Begin : proto::FlowPhase::Step), id);
    return id;
}

}  // namespace

void fiber_note_wake(Fiber& fiber) noexcept { fiber_note_wake(fiber, g_wake_loc); }

void fiber_note_wake(Fiber& fiber, const SourceLoc& loc) noexcept {
    Context* c = fiber.context();
    if (!c || !flows_on()) return;
    flow_into(c, loc);
}

void fiber_resumed(Fiber& fiber) noexcept {
    Context* c = fiber.context();
    if (!c) return;
    // Plain load first: the common case (no pending flow) costs no atomic RMW.
    if (c->wake_flow.load(std::memory_order_relaxed) == 0) return;
    const uint64_t id = c->wake_flow.exchange(0, std::memory_order_acq_rel);
    // the fiber is entered on this thread: the flow end binds to its innermost zone
    if (id) flow(g_resume_loc, static_cast<uint8_t>(proto::FlowPhase::End), id);
}

uint64_t fiber_flow_begin(Fiber& fiber, uint8_t kind, std::atomic<uint64_t>* also) noexcept {
    Context* c = fiber.context();
    if (!c || !flows_on()) return 0;
    // Bound to the innermost open zone of the calling context: the creator's (kind 0: the fiber is not entered
    // yet), or the fiber's own at the suspension point (kinds 1 and 2: the caller is inside the fiber). A
    // wake-up that was noted while the coroutine was still running is already pending: the suspension point
    // then becomes a step of that flow.
    const uint64_t id = flow_into(c, kind == 0 ? g_create_loc : kind == 1 ? g_await_loc : g_suspend_loc);
    // Release: the awaited coroutine may complete on another thread (TracedPromiseBase::svkt_finish loads it
    // with acquire).
    if (also) also->store(id, std::memory_order_release);
    return id;
}

void fiber_flow_done(uint64_t id) noexcept { flow(g_done_loc, static_cast<uint8_t>(proto::FlowPhase::Step), id); }

// ---------------------------------------------------------------------------------------
// Coroutine sites: one entry per coroutine function that called svkt_set_site().
// ---------------------------------------------------------------------------------------
// Insert-only: entries are filled in order and never change once an index slot refers to them, so readers take
// no lock. Static storage (zero-initialized, pages are touched as entries are used): nothing to allocate on the
// coroutine-creation path and nothing to release. The key is the identity of the std::source_location (addresses
// of its strings, and the line): the strings are read once, when the entry is made, and copied into the location
// table, so an entry never refers to a module that was unloaded since. (A module loaded later at the same address
// with another function at the same address and line would get the old name.)
namespace {

struct SiteEntry {
    CoroSite site;
    const char* function;
    const char* file;
    uint32_t line;
};

constexpr uint32_t kSiteCap = 4096;
constexpr uint32_t kSiteIndexSize = 8192;  // power of two, at most half full
constinit SiteEntry g_sites[kSiteCap]{};
constinit std::atomic<uint16_t> g_site_index[kSiteIndexSize]{};  // entry number + 1, 0 = empty
uint32_t g_site_count = 0;                                       // under LocTable::mu
// Set once the table is full: further coroutine functions get no site, without taking the mutex each time.
constinit std::atomic<bool> g_sites_full{false};
static_assert(kSiteCap < 0xFFFF && kSiteCap * 2 <= kSiteIndexSize && (kSiteIndexSize & (kSiteIndexSize - 1)) == 0);

inline uint32_t site_hash(const char* function, uint32_t line) noexcept {
    const uint64_t h =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(function)) ^ (uint64_t{line} << 48)) * 0x9E3779B97F4A7C15ull;
    return static_cast<uint32_t>(h >> 40) & (kSiteIndexSize - 1);
}

// Entry for the key, or nullptr with `slot` at the empty index slot where the probe ended.
inline const SiteEntry* site_find(const char* function, const char* file, uint32_t line, uint32_t& slot) noexcept {
    for (uint32_t i = site_hash(function, line);; i = (i + 1) & (kSiteIndexSize - 1)) {
        // Acquire: pairs with the release store that publishes a completely written entry.
        const uint16_t n = g_site_index[i].load(std::memory_order_acquire);
        if (n == 0) {
            slot = i;
            return nullptr;
        }
        const SiteEntry& e = g_sites[n - 1];
        if (e.function == function && e.line == line && e.file == file) return &e;
    }
}

}  // namespace

const CoroSite* coro_site(const char* function, const char* file, uint32_t line) noexcept {
    // No function name: the compiler did not evaluate the location in the coroutine (coro.hpp).
    if (!function || !function[0]) return nullptr;
    if (!file) file = "";
    uint32_t slot;
    if (const SiteEntry* e = site_find(function, file, line, slot)) return &e->site;

    // First coroutine of this function. Like the first use of any source location, this takes the location
    // table's mutex and copies the strings.
    Global* g = G();
    // (tl_loc_reg: called from a signal handler that interrupted a registration on this thread)
    if (!g || !svkt::is_active() || g_sites_full.load(std::memory_order_relaxed) || tl_loc_reg) return nullptr;
    LocTableLock lk(g->locs);
    if (const SiteEntry* e = site_find(function, file, line, slot)) return &e->site;  // lost a race
    if (g_site_count >= kSiteCap) {
        g_sites_full.store(true, std::memory_order_relaxed);
        return nullptr;
    }
    SiteEntry& e = g_sites[g_site_count];
    // The lifetime zone is named in full (a location name has room); the fiber gets the first 47 bytes, and a
    // consumer that finds the fiber's name to be the beginning of the zone's takes the zone's (DESIGN 1.8).
    char full[256];
    const size_t len = coroutine_name(function, line, full, sizeof(full) - 1);
    full[len] = '\0';
    const size_t n = utf8_fit(std::string_view(full, len), sizeof(e.site.name) - 1);
    std::memcpy(e.site.name, full, n);
    e.site.name[n] = '\0';
    const uint32_t id = register_loc_nolock(*g, full, function, file, line, 0, static_cast<uint8_t>(Level::Normal));
    // The id is preset, so the location is never registered through these pointers.
    e.site.loc.name = e.site.name;
    e.site.loc.function = "";
    e.site.loc.file = "";
    e.site.loc.line = line;
    e.site.loc.level = Level::Normal;
    e.site.loc.id.store(id, std::memory_order_relaxed);
    e.function = function;
    e.file = file;
    e.line = line;
    ++g_site_count;
    g_site_index[slot].store(static_cast<uint16_t>(g_site_count), std::memory_order_release);
    return &e.site;
}

}  // namespace svkt::detail
