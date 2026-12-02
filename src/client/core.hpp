// Internal core state of the instrumentation library: shared chunk pool + tiers (DESIGN
// 1.2/1.3/1.5), thread table, fiber table, source-location table, service thread.
//
// ---------------------------------------------------------------------------------------
// Concurrency overview
// ---------------------------------------------------------------------------------------
// * Global mutex `Global::mu` ("pool lock") guards: every tier FIFO (intrusive list via
//   ChunkHdr::prev/next), tier counts other than the tier-0 increments of make_writing(), chunk
//   state/tier/owner_track/close_seq transitions of chunks nobody owns exclusively, pin
//   increments, slot metadata (name, state, track, t_create), the exited-slot queue and the
//   graveyard. Application threads hold it for O(1) work only (plus the closed-list drain, see
//   below). Bulk users (service thread, snapshots, streamer, track lookups) must keep every hold
//   bounded independently of the pool size: walks over FIFOs / tables are done in batches (a few
//   hundred entries) and a batch ends early when PoolMutex::app_waiting(). See PoolMutex for the
//   latency rules (R1: nobody parks on it in bulk paths; app chunk switches never wait for it).
// * Lock-free chunk handoff (DESIGN 1.3). Free chunks are a Treiber stack (Global::fl.free_head,
//   ABA-tagged, linked by ChunkHdr::link): writers pop without the lock. A writer closes its chunk
//   by pushing it onto the closed list (Global::fl.closed_head, also via ChunkHdr::link), then
//   un-publishes ThreadSlot::chunk; every pool-lock acquisition first drains the closed list into
//   the tier-0 FIFO in push order (PoolMutex acquire hook, drain_closed_locked), so every holder
//   sees exactly the closes linearized before its acquisition. A writer initialises a popped chunk
//   (make_writing) without the lock: owner_track, then state = Writing (release), then
//   ThreadSlot::chunk (release). Listers of writing chunks load ThreadSlot::chunk (acquire) and
//   list it only if state == Writing and owner_track == the slot's track (a slot may still name a
//   chunk its owner has just closed and that was recycled and re-opened by another writer).
//   Invariant G: a chunk's generation is bumped only under the pool lock (or by its exclusive
//   owner) before it is pushed onto the free stack, so pin_chunk()'s generation check under the
//   lock never pins a chunk re-opened since the listing.
//   Seq floor: before each closed-list push the writer stores its current seq into
//   ThreadSlot::seq_floor (release; reset to 0 at attach, under the lock). A holder that loads it
//   (acquire) knows every record up to it is committed, and every later record is in the writing
//   chunk or in a chunk its drain has not taken yet (the push's release CAS continues the release
//   sequence the drain's acquire exchange reads), i.e. one that gets a later close_seq
//   (Streamer::start, DESIGN 1.3 "Chunk switch").
// * Thread exit hand-off (DESIGN 1.2): a thread that exits while the pool lock stays busy for
//   kAppLockSpinNs pushes its slot onto Global::fl.exit_pending_head (release CAS, push only); the
//   acquire hook takes the whole list (acquire exchange, drain_exits_locked) BEFORE draining the
//   closed list, and retires each slot like the owner would have (t_exit sampled then, under the
//   lock, as the owner does after taking it). So every holder sees a slot Exited only after the
//   owner's last write (records, seq, seq floor, its chunk on the closed list and, through the
//   drain that follows, in the tier-0 FIFO), and with a t_exit later than any earlier hold's now().
// * Hot path (owner thread, no lock): appends a record at ThreadSlot::write_off inside its
//   current chunk and publishes it with `committed.store(release)`. Bytes below `committed`
//   are never modified again until the chunk is recycled.
// * Readers (snapshot, streamer) pin a chunk under the pool lock (pins++, generation check),
//   copy [0, committed.load(acquire)) without the lock and unpin (atomic decrement, no lock).
//   A pinned chunk is never reused while being copied: the recyclers that hand a chunk out for
//   reuse only take chunks with pins == 0, except the service thread demoting a pinned FIFO head
//   (reading it is fine), which then parks the chunk in the limbo list (Global::limbo_head, bytes
//   and committed kept) until its pins drop to 0; a thread closing an empty chunk only frees it if
//   pins == 0 (all checked under the pool lock).
// * Records enter tier k+1 in tier k's FIFO order: demotion (copy or whole move) only takes the
//   FIFO head. Pure discards may skip a pinned head; TierState::gap_seq records that.
// * Demotion out of tier k (recycling) appends qualifying records to tier k+1's demotion chunk
//   under `TierState::mu` of tier k+1. Lock order: tier mutexes in increasing tier order, the
//   pool lock innermost (never held while acquiring a tier mutex).
// * Open-zone stacks: per context, written by the thread that may mutate the context, read by
//   snapshots under per-entry seqlocks (OpenEntry version odd = write in progress) and a context
//   seqlock for owner changes (Context::seq).
// * Fiber table entries: claimed by CAS on their state (dense array Global::fiber_state);
//   metadata guarded by a per-entry seqlock. A fiber track id carries its table slot.
// ---------------------------------------------------------------------------------------
#pragma once

#include "clock.hpp"
#include "platform.hpp"
#include "record.hpp"

#include <svkt/svkt.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // structure was padded due to alignment specifier
#endif

namespace svkt::detail {

inline constexpr uint32_t kOpenStackDepth = 64;
inline constexpr uint32_t kMaxTiers = 8;
inline constexpr uint32_t kCtxStackDepth = 16;
inline constexpr uint32_t kNone = 0xFFFFFFFFu;
inline constexpr uint64_t kFiberTrackBit = 1ull << 62;
// Fiber track id = kFiberTrackBit | kFiberAsyncBit (async zones only) | (id mod 2^39) << kFiberSlotBits |
// fiber-table slot (DESIGN 1.2/1.8). kFiberNoSlot: the fiber has no table entry (table full of alive
// fibers). Bit 63 is always 0; the id wraps after 2^39 creations, (id, slot) pairs repeat only then.
// The async bit gives the track kind (TrackDef: Async instead of Fiber) wherever only the track id is at
// hand (table entry, FiberEnd record, snapshot merge, live caches) without storing it anywhere else.
inline constexpr uint64_t kFiberAsyncBit = 1ull << 61;
inline constexpr int kFiberSlotBits = 22;
inline constexpr uint64_t kFiberSlotMask = (1ull << kFiberSlotBits) - 1;
inline constexpr uint32_t kFiberNoSlot = static_cast<uint32_t>(kFiberSlotMask);
inline constexpr int kFiberIdBits = 39;
inline constexpr uint64_t kFiberIdMask = (1ull << kFiberIdBits) - 1;
static_assert(kFiberSlotBits + kFiberIdBits == 61, "fiber id + slot must fill bits 0..60");
static_assert(((kFiberIdMask << kFiberSlotBits) & kFiberAsyncBit) == 0, "the async bit is not an id bit");
// Fiber::create scans at most this many consecutive table states for a free entry (next-fit from the
// thread's block position); fails over to an untracked fiber in O(1) when every entry is alive.
inline constexpr uint32_t kFiberClaimScan = 16384;
inline constexpr int kSlotBits = 20;  // thread track id = (generation << 20) | slot
inline constexpr uint32_t kMaxThreadsLimit = 1u << kSlotBits;
inline constexpr uint32_t kMaxMessageBytes = 1024;

// Hot-path helpers are force-inlined: MSVC's inliner otherwise leaves open_push/begin_on/
// end_common/emit as calls (plus a CRT memcpy for the record body), which costs ~30% per zone.
// Cold paths (chunk switch, loc registration) are kept out of line so the inlined code stays small.
#if defined(_MSC_VER) && !defined(__clang__)
#define SVKT_HOT_INLINE __forceinline
#define SVKT_NOINLINE __declspec(noinline)
#else
#define SVKT_HOT_INLINE inline __attribute__((always_inline))
#define SVKT_NOINLINE __attribute__((noinline))
#endif

// ---------------------------------------------------------------------------------------
// Pool lock. std::mutex (SRW lock / futex) is not fair: a "bulk" user that re-acquires it in a
// tight loop (service thread demoting thousands of chunks, a snapshot pinning every chunk) can
// starve an application thread waiting for it. Application threads therefore announce themselves
// (waiters_), and bulk users (lock_bulk(), BulkLock) give way while any application thread is
// waiting. Fairness at acquisition does not bound how long a bulk user *holds* the lock: bulk
// users walk large structures in bounded batches and stop a batch early when app_waiting().
//
// Latency rules (DESIGN 1.3). Measured under CPU oversubscription: holders descheduled for tens of
// milliseconds, parked waiters losing the lock again and again to barging threads after their
// wake-up, and the wake-up syscall itself handing the waker's CPU to the woken thread.
//  * Application threads never wait for the pool lock on the chunk-switch path. The common switch
//    takes no lock at all (lock-free free stack and closed list); a switch that must recycle
//    (free stack empty) uses try_lock_until() with a total spin budget per switch and drops the
//    event when it cannot get the lock, then backs off (rule R2, core.cpp).
//  * R1: no thread ever parks in the kernel on this lock in lock_bulk() / lock_urgent(), nor on a
//    tier mutex (polite_lock()): they spin briefly, then sleep-poll (pool_bulk_sleep()). So an
//    unlock by an application thread is a plain atomic release with no wake-up syscall. Only
//    lock() may still park after kAppSpinNs of spinning: the thread attach (explicit:
//    register_thread, current_slot; and by default the implicit one at a thread's first event,
//    Fiber creation / entry, new_flow_id), flush_current_thread (tests) and fork. With
//    g_attach_never_waits the implicit attach uses try_lock_until() instead and drops with backoff;
//    ~Fiber's attach always does. set_thread_name and thread exit use try_lock_until() and degrade
//    (deferred rename, exit hand-off; core.cpp).
//  * Every successful acquisition runs the acquire hook first (Global: drains the closed list into
//    the tier-0 FIFO), so every holder sees the chunks closed before its acquisition.
//  * Waiters never yield the CPU in a loop: on Windows std::this_thread::yield() (SwitchToThread)
//    hands the processor to any ready thread on it for up to a whole quantum.
// ---------------------------------------------------------------------------------------
inline void cpu_relax() noexcept {
#if SVKT_HAVE_RDTSC
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

// Sleep step of a bulk user polling for a lock (core.cpp): the calling thread's registered sleeper
// (the service thread: its high-resolution timer, ~200 us), else std::this_thread::sleep_for(200 us)
// (about 0.25 ms on Linux, 1 to 15.6 ms on Windows; only reached once the holder has kept the lock
// for longer than the spin phase, i.e. it was descheduled).
void pool_bulk_sleep() noexcept;

class PoolMutex {
public:
    static constexpr uint64_t kAppSpinNs = 50'000;        // pause-spin phase of lock(), then park
    static constexpr uint64_t kBulkCourtesyNs = 100'000;  // lock_bulk() gives way to app waiters this long
    static constexpr uint64_t kBulkSpinNs = 50'000;       // then spins this long, then sleep-polls

    // Rare paths (thread attach unless g_attach_never_waits, fork, tests): spin, then park.
    void lock() noexcept {
        if (m_.try_lock()) return acquired();
        waiters_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t t0 = clk::monotonic_ns();
        for (uint32_t i = 1;; ++i) {
            cpu_relax();
            if (m_.try_lock()) break;
            if ((i & 31u) == 0 && clk::monotonic_ns() - t0 >= kAppSpinNs) {
                parks_.fetch_add(1, std::memory_order_relaxed);
                m_.lock();
                break;
            }
        }
        waiters_.fetch_sub(1, std::memory_order_relaxed);
        acquired();
    }
    bool try_lock() noexcept {
        if (!m_.try_lock()) return false;
        acquired();
        return true;
    }
    // Application threads on the chunk-switch path: pause-spin until the lock is free or the
    // deadline (clk::monotonic_ns) has passed; never parks, sleeps or yields. Exactly one try if
    // the deadline has passed already. Announces itself like lock(), so bulk users give way and
    // end their batches early.
    bool try_lock_until(uint64_t deadline_ns) noexcept {
        if (m_.try_lock()) {
            acquired();
            return true;
        }
        if (clk::monotonic_ns() >= deadline_ns) return false;
        waiters_.fetch_add(1, std::memory_order_relaxed);
        bool ok = false;
        for (uint32_t i = 1;; ++i) {
            cpu_relax();
            if (m_.try_lock()) {
                ok = true;
                break;
            }
            if ((i & 15u) == 0 && clk::monotonic_ns() >= deadline_ns) break;
        }
        waiters_.fetch_sub(1, std::memory_order_relaxed);
        if (ok) acquired();
        return ok;
    }
    void unlock() noexcept { m_.unlock(); }
    // Bulk users (service, snapshot, streamer, lookups): give way to waiting application threads
    // for up to kBulkCourtesyNs, then spin kBulkSpinNs, then sleep-poll. Never parks (R1).
    void lock_bulk() noexcept {
        uint64_t t0 = 0;
        for (uint32_t i = 1;; ++i) {
            if (waiters_.load(std::memory_order_relaxed) == 0 && m_.try_lock()) return acquired();
            cpu_relax();
            if ((i & 31u) == 0) {
                const uint64_t now = clk::monotonic_ns();
                if (!t0) {
                    t0 = now;
                } else if (now - t0 >= kBulkCourtesyNs) {
                    poll_lock(now + kBulkSpinNs);
                    return acquired();
                }
            }
        }
    }
    // A bulk user that must not be starved by other bulk users (a snapshot listing a tier while it
    // holds that tier's mutex): announces itself as a waiter (other bulk users end their batches
    // and give way), spins kBulkSpinNs, then sleep-polls. Never parks (R1).
    void lock_urgent() noexcept {
        if (m_.try_lock()) return acquired();
        waiters_.fetch_add(1, std::memory_order_relaxed);
        poll_lock(clk::monotonic_ns() + kBulkSpinNs);
        waiters_.fetch_sub(1, std::memory_order_relaxed);
        acquired();
    }
    // True while an application thread (or lock_urgent()) waits. Bulk holders poll it to end a
    // batch early.
    bool app_waiting() const noexcept { return waiters_.load(std::memory_order_relaxed) != 0; }
    // fork() child: the threads counted in waiters_ do not exist there.
    void reset_waiters_after_fork() noexcept { waiters_.store(0, std::memory_order_relaxed); }
    // Runs after every successful acquisition, before the caller's critical section. Set once in
    // init(), before the lock is shared with other threads; must not allocate or block.
    void set_acquire_hook(void (*fn)(void*) noexcept, void* ctx) noexcept {
        hook_ = fn;
        hook_ctx_ = ctx;
    }
    // Diagnostics (tests): parks in lock(); sleep steps of bulk users.
    uint64_t parks() const noexcept { return parks_.load(std::memory_order_relaxed); }
    uint64_t bulk_sleeps() const noexcept { return bulk_sleeps_.load(std::memory_order_relaxed); }

private:
    void acquired() noexcept {
        if (hook_) hook_(hook_ctx_);
    }
    // Spins with try_lock until spin_deadline, then sleep-polls. Returns with the mutex held
    // (the caller runs the hook).
    void poll_lock(uint64_t spin_deadline) noexcept {
        for (uint32_t i = 1;; ++i) {
            if (m_.try_lock()) return;
            cpu_relax();
            if ((i & 15u) == 0 && clk::monotonic_ns() >= spin_deadline) break;
        }
        for (;;) {
            if (m_.try_lock()) return;
            bulk_sleeps_.fetch_add(1, std::memory_order_relaxed);
            pool_bulk_sleep();
        }
    }
    std::mutex m_;
    std::atomic<uint32_t> waiters_{0};
    void (*hook_)(void*) noexcept = nullptr;
    void* hook_ctx_ = nullptr;
    std::atomic<uint64_t> parks_{0};
    std::atomic<uint64_t> bulk_sleeps_{0};
};

class BulkLock {
public:
    explicit BulkLock(PoolMutex& m) noexcept : m_(m) { m_.lock_bulk(); }
    ~BulkLock() { m_.unlock(); }
    BulkLock(const BulkLock&) = delete;
    BulkLock& operator=(const BulkLock&) = delete;

private:
    PoolMutex& m_;
};

// Acquires a tier mutex without ever parking (R1): the service thread and snapshots. Spins
// PoolMutex::kBulkSpinNs, then sleep-polls (pool_bulk_sleep()). Application threads only try_lock()
// tier mutexes. Pair with std::adopt_lock.
inline void polite_lock(std::mutex& m) noexcept {
    if (m.try_lock()) return;
    const uint64_t deadline = clk::monotonic_ns() + PoolMutex::kBulkSpinNs;
    for (uint32_t i = 1;; ++i) {
        cpu_relax();
        if (m.try_lock()) return;
        if ((i & 15u) == 0 && clk::monotonic_ns() >= deadline) break;
    }
    while (!m.try_lock()) pool_bulk_sleep();
}

// ---------------------------------------------------------------------------------------
// Execution contexts (thread or fiber): depth counter + open-zone stack.
// ---------------------------------------------------------------------------------------
// Open-stack entry. loc_level = loc_id (bits 0..31) | level << 32 (bits 32..33) | version << 34
// (bits 34..63): the version is a per-entry seqlock (odd = the entry is being written), so a
// reader validates each entry on its own and the outer entries of a deep stack stay readable
// while inner zones churn (DESIGN 1.4). loc_id 0 = fiber slice marker (skipped by readers).
// t_begin bit 63 (kOpenXEnd) marks a zone that ended in another context (CROSS_CONTEXT): readers
// skip it and the owner pops it off its stack at its next zone begin or fiber entry (standalone
// flows bind past it).
struct OpenEntry {
    std::atomic<uint64_t> loc_level{0};
    std::atomic<uint64_t> t_begin{0};
};
inline constexpr uint32_t kOpenVerShift = 34;
inline constexpr uint64_t kOpenVerMask = (1ull << (64 - kOpenVerShift)) - 1;
inline constexpr uint64_t kOpenPayloadMask = (1ull << kOpenVerShift) - 1;
inline constexpr uint64_t kOpenXEnd = 1ull << 63;

enum class CtxKind : uint8_t { Thread = 0, Fiber = 1 };

struct Context {
    std::atomic<uint32_t> depth{0};
    std::atomic<uint32_t> seq{0};    // seqlock over (depth, track) for ctx_reset() only
    std::atomic<uint32_t> owner{0};  // fiber: thread slot index + 1 holding it (fiber_enter), 0 = none
    CtxKind kind = CtxKind::Thread;
    // Fibers: bit L is set once a record of level L referencing this fiber was recorded (records on
    // its track, FiberSlices). ~Fiber writes its FiberEnd metadata record at the highest such level
    // (none if 0). Set with fetch_or (fiber_saw): SVKT_FIBER_ZONE from several threads at once is
    // supported, a lost bit could leave a record without metadata in a longer-lived tier.
    std::atomic<uint8_t> levels_seen{0};
    std::atomic<uint64_t> track{0};
    OpenEntry* open = nullptr;
    uint32_t open_cap = 0;
    // Fibers: the pending flow, ended by the next entry (0 = none). Begun by coro::note_wake() or by a
    // TracedPromise (creation, await, suspension: coro.cpp); a note_wake() while it is pending adds a step.
    std::atomic<uint64_t> wake_flow{0};
};

// Notes that a record of `level` referencing fiber context c is being recorded (Context::levels_seen).
// Only a load + test inline; the RMW (out of line) runs at most 4 times per fiber lifetime.
SVKT_NOINLINE void fiber_saw_slow(Context* c, uint8_t bit) noexcept;
inline void fiber_saw(Context* c, uint8_t level) noexcept {
    const uint8_t b = static_cast<uint8_t>(1u << (level & 3u));
    if (!(c->levels_seen.load(std::memory_order_relaxed) & b)) [[unlikely]]
        fiber_saw_slow(c, b);
}

// Writer side of the open stack: writes the entry for depth d inside the entry's seqlock write
// section and sets depth = d + 1. Thread contexts have a single writer (the owner thread). Fiber
// contexts may be written by several threads at once (SVKT_FIBER_ZONE from any thread): the write
// section is claimed with a CAS on the entry's version, and a writer that loses the race leaves
// the entry alone (that zone is then not reported as open; depth itself is not synchronized
// between concurrent writers - documented as undefined). Never leaves an entry odd. Zone end only
// assigns depth (outside the seqlock): a reader may then report a just-closed zone as open,
// which consumers handle (an OpenZone is superseded by the Zone with the same
// track/depth/t_begin).
SVKT_HOT_INLINE void open_push(Context* c, uint32_t d, uint32_t loc, uint8_t level, uint64_t t) noexcept {
    if (d < c->open_cap) {
        OpenEntry& e = c->open[d];
        const uint64_t cur = e.loc_level.load(std::memory_order_relaxed);
        const uint64_t ver = ((cur >> kOpenVerShift) | 1u) & kOpenVerMask;  // odd
        const uint64_t payload = static_cast<uint64_t>(loc) | (static_cast<uint64_t>(level & 3u) << 32);
        const uint64_t busy = payload | (ver << kOpenVerShift);
        if (c->kind == CtxKind::Thread) {
            e.loc_level.store(busy, std::memory_order_relaxed);
        } else {
            uint64_t expected = cur;
            if (((cur >> kOpenVerShift) & 1u) ||
                !e.loc_level.compare_exchange_strong(expected, busy, std::memory_order_relaxed)) {
                c->depth.store(d + 1, std::memory_order_relaxed);
                return;
            }
        }
        std::atomic_thread_fence(std::memory_order_release);
        e.t_begin.store(t, std::memory_order_relaxed);
        c->depth.store(d + 1, std::memory_order_relaxed);
        e.loc_level.store(payload | (((ver + 1) & kOpenVerMask) << kOpenVerShift), std::memory_order_release);
        return;
    }
    c->depth.store(d + 1, std::memory_order_relaxed);
}

// Depth for the next zone begin on c: pops the zones on top of the stack that ended in another
// context (marked kOpenXEnd by end_common), so a CROSS_CONTEXT end does not leave the owner one
// level deeper for good. Owner side (the thread that may mutate c).
SVKT_HOT_INLINE uint32_t open_pop_xended(const Context* c, uint32_t d) noexcept {
    while (d > 0 && d <= c->open_cap && (c->open[d - 1].t_begin.load(std::memory_order_relaxed) & kOpenXEnd)) --d;
    return d;
}

// Resets a context for a new owner (thread-slot reuse, fiber-entry reuse) inside a seqlock write
// section: a concurrent read_open_zones() never pairs the previous owner's depth / entries with the
// new track (it retries). The caller is the only writer (slot under the pool lock, fiber entry
// in state FiberClaiming). Always leaves seq even.
inline void ctx_reset(Context* c, uint64_t track) noexcept {
    uint32_t s = c->seq.load(std::memory_order_relaxed);
    s += s & 1u;
    c->seq.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    c->depth.store(0, std::memory_order_relaxed);
    c->owner.store(0, std::memory_order_relaxed);
    c->wake_flow.store(0, std::memory_order_relaxed);
    c->levels_seen.store(0, std::memory_order_relaxed);
    c->track.store(track, std::memory_order_relaxed);
    c->seq.store(s + 2, std::memory_order_release);
}

struct OpenZoneInfo {
    uint64_t track;
    uint64_t t_begin;
    uint32_t loc;
    uint16_t depth;
    uint8_t level;
};
// Reader side: appends the open zones of c (outermost first). Every zone open during the whole
// call is reported (entries are validated one by one, no allocation inside a read window); zones
// opened or closed meanwhile may or may not be. Returns false (nothing appended) only if the
// context was reset for a new owner during every retry.
bool read_open_zones(const Context* c, std::vector<OpenZoneInfo>& out);

// ---------------------------------------------------------------------------------------
// Chunk pool
// ---------------------------------------------------------------------------------------
enum class ChunkState : uint8_t { Free = 0, Writing = 1, Demotion = 2, Closed = 3, Recycling = 4 };

// One cache line per chunk header (64 B, array 64-aligned).
struct alignas(64) ChunkHdr {
    std::atomic<uint32_t> committed{0};   // published bytes
    std::atomic<uint32_t> pins{0};        // readers copying this chunk
    std::atomic<uint32_t> generation{0};  // incremented on every recycle (invariant G, see top)
    std::atomic<uint32_t> link{kNone};    // free stack OR closed list link (never both)
    // Pool lock, except Free -> Writing by the writer that popped the chunk (make_writing,
    // release) while nobody else can reach it through a list.
    std::atomic<ChunkState> state{ChunkState::Free};
    uint8_t tier = 0;    // pool lock (or exclusive owner)
    uint8_t levels = 0;  // bit L set if a record of level L is present (valid once closed)
    uint8_t pad_ = 0;
    uint32_t prev = kNone, next = kNone;  // FIFO links (pool lock)
    uint32_t nrec = 0;                    // records in the chunk (valid once closed)
    // Single-source chunks: source thread track; 0 for demotion chunks. Atomic (relaxed): listers
    // validate it against a concurrent unlocked make_writing().
    std::atomic<uint64_t> owner_track{0};
    uint64_t close_seq = 0;            // completion sequence number (FIFO order across tiers)
    uint64_t t_first = 0, t_last = 0;  // end-time range of the records (valid once closed)
};
static_assert(sizeof(ChunkHdr) == 64, "ChunkHdr must stay one cache line");

struct TierCov {
    std::atomic<uint64_t> discarded{0};
    std::atomic<uint64_t> t_first{~0ull};
    std::atomic<uint64_t> t_last{0};
};

// ---------------------------------------------------------------------------------------
// Thread table
// ---------------------------------------------------------------------------------------
enum class SlotState : uint32_t { Unused = 0, Active = 1, Exited = 2 };

struct alignas(64) ThreadSlot {
    // ---- owner-only hot fields ----
    uint8_t* data = nullptr;                     // current chunk's data (nullptr = none)
    std::atomic<uint32_t>* committed = nullptr;  // current chunk's committed counter
    uint32_t write_off = 0;
    uint32_t cap = 0;
    uint64_t seq = 0;           // last assigned record sequence number
    uint32_t chunk_nrec = 0;    // records in the current chunk
    uint32_t last_rec_off = 0;  // offset of the last record in the current chunk
    uint8_t chunk_levels = 0;   // level mask of the current chunk
    uint8_t in_write = 0;       // reentrancy guard
    // A set_thread_name() found the pool lock busy: the name (tls_pending_name) is applied at the
    // owner's next chunk switch or at its exit. Owner only, except after the exit hand-off (below).
    uint8_t name_pending = 0;
    Context* cur = nullptr;  // current context (thread ctx or entered fiber)
    uint32_t ctx_sp = 0;
    struct CtxFrame {
        Context* prev;
        Context* fiber;
        uint64_t fiber_track;
        uint64_t t_enter;
        uint32_t depth;
    } ctx_stack[kCtxStackDepth];
    uint64_t flow_local = 0;  // never reset on slot reuse (flow ids stay unique)
    uint64_t fiber_next = 0, fiber_end = 0;
    // ---- counters: owner writes (load+store), others read relaxed ----
    std::atomic<uint64_t> n_written{0};
    std::atomic<uint64_t> n_dropped_no_chunk{0};
    std::atomic<uint64_t> n_dropped_reentrant{0};
    // Set when the thread-exit hook value of this slot was consumed without the thread exiting
    // (Windows: the Win32 fiber holding the FLS value was deleted, possibly by another thread).
    // The owner re-arms the hook at its next chunk switch.
    std::atomic<bool> exit_hook_lost{false};
    // ---- demotion bookkeeping per tier (written by recyclers) ----
    TierCov cov[kMaxTiers];
    // Newest end time of this thread's records that aged out of the last tier (normally oldest
    // first; an out-of-order drop behind a pinned head counts too, conservatively): TierCoverage
    // ranges are clipped to start after it, so none covers time whose records are gone.
    std::atomic<uint64_t> t_lost{0};
    // ---- metadata (pool lock) ----
    uint32_t index = 0;
    uint32_t generation = 0;
    std::atomic<SlotState> state{SlotState::Unused};
    // Current chunk index. Owner writes (release, after initialising the chunk); listers load it
    // (acquire) and validate it against the chunk header (see top).
    std::atomic<uint32_t> chunk{kNone};
    // Seq floor (DESIGN 1.3 "Chunk switch", 1.7 "History on connect"): the owner's seq when it last
    // closed a chunk, stored (release) by close_writing() BEFORE the closed-list push; 0 at attach
    // (pool lock). Every record with a higher seq is in the writing chunk or in a chunk the loading
    // holder's drain has not taken yet, so a consumer that loads it (acquire, under the pool lock)
    // at or after the hold in which it read Global::close_seq knows all of them get a close_seq
    // above the value read (see top).
    std::atomic<uint64_t> seq_floor{0};
    uint64_t os_tid = 0;
    // Attach time (pool lock; read atomically by snapshots to clamp coverage of a reused slot).
    std::atomic<uint64_t> t_create{0};
    // Exit time, always sampled under the pool lock (by the owner after it got the lock, or by the
    // holder that retires a handed-off slot): Streamer::start relies on that order.
    uint64_t t_exit = 0;
    uint32_t name_version = 0;
    char name[64] = {};
    // Owner only (not metadata): fiber-table slot where the current fiber id block (fiber_next ..
    // fiber_end) starts its next-fit claims (Fiber::create). Cold; fills what was padding.
    uint32_t fiber_slot_base = 0;
    // ---- exit hand-off (DESIGN 1.2 "Thread exit"): an exiting owner that cannot get the pool lock
    // within kAppLockSpinNs writes exit_name (if name_pending), then pushes the slot onto
    // Global::fl.exit_pending_head (release); the next pool-lock holder takes the list (acquire),
    // stamps t_exit and retires the slot (drain_exits_locked). Nobody else touches these fields.
    std::atomic<uint32_t> exit_link{kNone};
    char exit_name[64] = {};
    // ---- thread context ----
    Context ctx;
    OpenEntry open[kOpenStackDepth];
};

struct GraveEntry {
    uint64_t track = 0;
    uint64_t os_tid = 0;
    uint64_t t_create = 0;
    uint64_t t_exit = 0;
    uint64_t final_seq = 0;  // the thread's last record seq (40 bits): the streamer bounds its exit gap with it
    char name[64] = {};
};

// ---------------------------------------------------------------------------------------
// Fiber table
// ---------------------------------------------------------------------------------------
// Entry states live in the dense array Global::fiber_state (a claim scan reads 16 per cache line).
enum FiberEntryState : uint32_t { FiberFree = 0, FiberAlive = 1, FiberEnded = 2, FiberClaiming = 3 };

struct alignas(64) FiberEntry {
    std::atomic<uint32_t> meta_seq{0};  // seqlock for the metadata below
    std::atomic<uint64_t> track{0};
    std::atomic<uint64_t> parent{0};
    std::atomic<uint64_t> t_create{0};
    std::atomic<uint64_t> t_end{0};
    std::atomic<uint64_t> name_words[6];  // 47 bytes + NUL, stored as words (race-free seqlock reads)
    Context ctx;
    OpenEntry open[kOpenStackDepth];
};

// Context of an untracked fiber (no table entry: every entry alive), taken from a side pool that is
// allocated at init() and never freed while the library state lives, like the table: a zone, a
// context-stack frame or a stale pointer that outlives its Fiber never points into freed memory (the
// track comparison of end_common() / fiber_leave_scope() protects a reused one). No open-zone stack.
// One cache line each: SVKT_FIBER_ZONE may write two of them from different threads at once. Claimed by
// CAS on Global::untracked_state (FiberFree -> FiberClaiming -> FiberAlive, back to FiberFree at ~Fiber).
struct alignas(64) UntrackedCtx {
    Context ctx;
};
// Size of the side pool: max_fibers / 4, at least this many. A Fiber created while both the table and
// the pool are full is inert (records nothing, counted in Global::fibers_inert).
inline constexpr uint32_t kUntrackedMin = 64;

// ---------------------------------------------------------------------------------------
// Source locations
// ---------------------------------------------------------------------------------------
struct LocEntry {
    const char* name;
    const char* function;
    const char* file;
    uint32_t line;
    uint32_t color;
    uint8_t level;
};

struct LocTable {
    std::mutex mu;
    LocEntry* entries = nullptr;
    uint32_t cap = 0;
    std::atomic<uint32_t> count{0};  // entries [0, count) are immutable once published
    char* arena = nullptr;
    size_t arena_cap = 0;
    size_t arena_used = 0;
};

// ---------------------------------------------------------------------------------------
// Tiers
// ---------------------------------------------------------------------------------------
struct TierState {
    uint32_t budget = 1;  // chunks
    uint8_t min_level = 0;
    // pool lock:
    uint32_t head = kNone, tail = kNone;  // FIFO (head = oldest)
    uint32_t fifo_count = 0;
    // Chunks attributed to this tier (FIFO + demotion chunk; tier 0: + closed list + writing).
    // Pool lock, except tier-0 increments by make_writing() (relaxed RMW).
    std::atomic<uint32_t> count{0};
    uint32_t demo = kNone;  // demotion chunk (tiers >= 1); swapped under pool lock + mu
    // close_seq of the newest chunk recycled out of FIFO order (an older one was pinned and
    // skipped): the chunks of this FIFO closed before it are followed by a hole, see take_snapshot.
    uint64_t gap_seq = 0;
    // Chunks ever removed from the FIFO (recycled or moved on). Written under the pool lock, read
    // anywhere (snapshot staleness checks).
    std::atomic<uint64_t> removed{0};
    // mu:
    uint32_t demo_off = 0;
    std::mutex mu;  // serializes writers of the demotion chunk
};

// A library thread that polls on its own timer and is told to stop with a flag (the service and the
// metrics thread). Started under init_mutex(); stopped by shutdown() and the atexit handler, of which
// exactly one joins or detaches it (lib_thread_stop). Part of Global, so never destroyed in an
// executable.
struct LibThread {
    std::thread th;
    std::mutex mu;
    bool stop = false;       // mu
    os::ServiceTimer timer;  // closed only with Global (release_global)
    std::atomic<bool> running{false};
    std::atomic<bool> stop_claimed{false};  // one caller of lib_thread_stop() joins/detaches
};

struct Global {
    Config cfg;  // immutable after init(), except min_level (written under the init mutex only)
    // cfg.min_level as read by svkt::min_level() without the init mutex.
    std::atomic<uint8_t> min_level_pub{0};
    std::string process_name, host_name, clock_domain;
    std::vector<std::pair<std::string, std::string>> system_info;  // SystemInfo message (PROTOCOL 4), set at init
    uint64_t instance_id = 0;
    double ns_per_tick = 1.0;
    bool using_tsc = false;
    bool memory_locked = false;

    // pool
    uint8_t* pool = nullptr;
    size_t pool_bytes = 0;
    uint32_t chunk_size = 0;
    uint32_t nchunks = 0;
    ChunkHdr* chunks = nullptr;
    PoolMutex mu;  // pool lock (see PoolMutex)
    // Lock-free chunk handoff (see top), on its own cache line: RMW'd by every chunk switch.
    struct alignas(64) FreeLists {
        // Free chunks: Treiber stack of ChunkHdr::link, (ABA tag << 32) | index; index kNone =
        // empty. The 32-bit tag changes on every push and pop: an ABA failure needs a popper
        // suspended between its load and its CAS across 2^32 stack operations.
        std::atomic<uint64_t> free_head{kNone};
        std::atomic<uint32_t> free_count{0};  // approximate (never below the true count at rest)
        // Chunks closed by their writers without the lock (LIFO via ChunkHdr::link); drained into
        // the tier-0 FIFO in push order by every pool-lock acquisition.
        std::atomic<uint32_t> closed_head{kNone};
        // Slots of threads that exited while the pool lock was busy (Treiber list through
        // ThreadSlot::exit_link, push only; taken whole by the acquire hook, drain_exits_locked).
        // Next to closed_head: the hook loads both on every acquisition, from this one line.
        std::atomic<uint32_t> exit_pending_head{kNone};
    } fl;
    static_assert(sizeof(FreeLists) == 64, "the lock-free handoff heads share one cache line");
    uint32_t reserve = 0;
    // Extra free chunks the service keeps beyond `reserve` (dynamic, from the peak chunk rate and
    // the service's own wake-up lateness); taken from tier 0's budget. Service writes, relaxed.
    std::atomic<uint32_t> headroom{0};
    // Chunks recycled while a reader still had them pinned (state Recycling, linked by
    // ChunkHdr::next, pool lock): freed by release_limbo_locked() once pins == 0.
    uint32_t limbo_head = kNone;
    uint32_t ntiers = 0;
    TierState tiers[kMaxTiers];
    uint64_t close_seq = 0;

    // threads
    ThreadSlot* slots = nullptr;
    uint32_t max_threads = 0;
    uint32_t next_unused = 0;
    uint32_t* exited_q = nullptr;  // ring of exited slot indices (reuse order)
    uint32_t exited_head = 0, exited_count = 0;
    GraveEntry* grave = nullptr;  // ring of metadata of threads whose slot was reused
    uint32_t grave_cap = 0, grave_head = 0, grave_count = 0;
    uint64_t grave_total = 0;  // burials so far (entry n is grave[n % grave_cap] until overwritten)
    std::atomic<uint32_t> active_threads{0};
    // Incremented (under the pool lock) whenever a slot becomes reusable: a thread that found the
    // table full retries attaching once this changed (TlsNoSlot).
    std::atomic<uint32_t> slot_epoch{0};
    // (the exit hand-off list head is fl.exit_pending_head)

    // fibers
    FiberEntry* fibers = nullptr;
    std::atomic<uint32_t>* fiber_state = nullptr;  // [max_fibers] FiberEntryState of fibers[i]
    uint32_t max_fibers = 0;
    std::atomic<uint64_t> next_fiber_block{1};
    // Next-fit position of fiber-table claims (advanced by 64 per id block): entries are reused in
    // roughly creation order, an ended entry survives about max_fibers / creation rate.
    std::atomic<uint64_t> fiber_cursor{0};
    std::atomic<uint32_t> alive_fibers{0};
    // Fibers alive without a table entry (track slot kFiberNoSlot): +1 at create, -1 at ~Fiber. Each holds
    // one context of the side pool below.
    std::atomic<uint32_t> untracked_fibers{0};
    UntrackedCtx* untracked = nullptr;                 // [untracked_cap] side pool (see UntrackedCtx)
    std::atomic<uint32_t>* untracked_state = nullptr;  // [untracked_cap] FiberFree / FiberClaiming / FiberAlive
    uint32_t untracked_cap = 0;
    std::atomic<uint64_t> untracked_cursor{0};  // next-fit position of side-pool claims
    // Fibers created while the table and the side pool were both full: inert (no track, nothing recorded).
    std::atomic<uint64_t> fibers_inert{0};
    // FiberEnd records that could not be written (no thread slot, no chunk, reentrancy).
    std::atomic<uint64_t> fiber_meta_lost{0};

    LocTable locs;
    uint32_t overflow_loc = 0;
    // Location of an event whose site was used for the first time by a recording signal handler that
    // interrupted a location registration on its own thread (LocTableLock): not cached in the site.
    uint32_t reentrant_loc = 0;

    // global counters (slow paths)
    std::atomic<uint64_t> events_demoted{0};
    std::atomic<uint64_t> events_discarded{0};
    std::atomic<uint64_t> dropped_no_slot{0};
    std::atomic<uint64_t> chunks_dropped{0};  // chunks discarded without demotion (overload fallback)
    // Chunks taken for recycling (state Recycling) whose records are still being copied into the
    // next tier / accounted. O(1) replacement for scanning the chunk headers: a reader that must
    // see demoted records in the next tier waits until this is 0 (acquire).
    std::atomic<uint32_t> recycles_in_flight{0};
    // slow-path diagnostics (updated once per chunk switch)
    std::atomic<uint64_t> switch_count{0};
    std::atomic<uint64_t> switch_self_recycle{0};  // reserve was empty: the app thread recycled
    std::atomic<uint64_t> switch_max_ticks{0};
    std::atomic<uint64_t> switch_over_100us{0};
    std::atomic<uint64_t> switch_lock_timeouts{0};  // Try acquisitions of the pool lock that failed
    std::atomic<uint64_t> switch_backoff_drops{0};  // events dropped without trying (R2 backoff)
    std::atomic<uint64_t> cov_unlocked_updates{0};  // discard ranges applied without the pool lock
    std::atomic<uint64_t> events_lost_demote{0};    // qualifying records lost mid-demotion
    std::atomic<uint32_t> drain_max{0};             // longest closed-list drain (chunks)
    // Recycles whose per-thread bookkeeping (TierCoverage discard ranges / t_lost of multi-source
    // chunks) runs outside the pool lock: registered under the lock in the same hold as the take,
    // unregistered (release) once applied. Snapshots read them instead of waiting for the recycle.
    struct PendingRecycle {
        std::atomic<uint32_t> active{0};  // 1 while the bookkeeping is pending
        uint32_t tier = 0;                // tier the chunk left
        uint8_t lost = 0;     // 1: records lost (left the retained history), 0: discarded on entry to tier+1
        uint64_t t_last = 0;  // newest end time in the chunk
    };
    static constexpr uint32_t kPendingCap = 64;
    PendingRecycle pending[kPendingCap];
    std::atomic<uint32_t> pending_overflow{0};  // recycles that found the table full (in flight)
    clk::ClockLog clock_log;

    // service thread
    LibThread svc;
    // Set by writers when the free stack runs low (no syscall: writers never wake the service, it
    // polls with an adaptive period on os::ServiceTimer).
    std::atomic<bool> svc_need{false};
    std::atomic<uint64_t> svc_passes{0};  // service loop iterations (diagnostics / tests)
    std::atomic<bool> svc_paused{false};  // tests: suspend background demotion
    // process metrics thread (metrics.cpp; DESIGN 1.11): records like an application thread
    LibThread metrics;
    std::atomic<bool> server_started{false};
};

// Never destroyed. nullptr until the first successful init().
extern std::atomic<Global*> g_global;
// Recording gate: an event of level L is recorded iff L >= g_gate. 0xFF = inactive.
extern std::atomic<uint8_t> g_gate;
extern std::atomic<bool> g_process_exiting;

inline Global* G() noexcept { return g_global.load(std::memory_order_acquire); }

// Wipes (auth::wipe) the fixed user name, password and token of an authentication configuration.
void wipe_fixed_credentials(AuthConfig& a) noexcept;

// Application entries of the SystemInfo message (svkt::set_system_info, PROTOCOL 4). Process-global, set before or
// after init() from any thread, read by the server thread and saves; never destroyed (like Global).
struct AppInfo {
    std::mutex mu;
    std::vector<std::pair<std::string, std::string>> entries;  // in first-set order
    std::atomic<uint64_t> version{0};                          // bumped on every change (under mu)
    static constexpr size_t kMaxEntries = 128;                 // + the machine keys <= the reader's 256
};
AppInfo& app_info();
// The SystemInfo entries to send: the machine's (Global::system_info) then the application's. *version (if given)
// is the AppInfo version they correspond to.
std::vector<std::pair<std::string, std::string>> system_info_entries(const Global& g, uint64_t* version = nullptr);

inline uint64_t make_thread_track(uint32_t slot, uint32_t gen) noexcept {
    return (static_cast<uint64_t>(gen) << kSlotBits) | slot;
}
inline bool is_fiber_track(uint64_t track) noexcept { return (track & kFiberTrackBit) != 0; }

// ---- pool primitives (pool lock held = *_locked) ----
uint8_t* chunk_data(const Global& g, uint32_t idx) noexcept;
uint32_t pop_free(Global& g) noexcept;  // lock-free; kNone if empty
// Lock-free push of a chunk the caller owns exclusively and whose header is reset (state Free,
// owner_track 0, committed 0). No generation bump: only for a chunk whose current generation was
// never published (popped / recycled by the caller and not handed out). Otherwise push_free_locked.
void free_push(Global& g, uint32_t idx) noexcept;
void push_free_locked(Global& g, uint32_t idx) noexcept;
// PoolMutex acquire hook: moves the closed list into the tier-0 FIFO (push order). O(chunks closed
// since the previous acquisition).
void drain_closed_locked(Global& g) noexcept;
// PoolMutex acquire hook, before drain_closed_locked: retires the slots handed off by threads that
// exited while the lock was busy (Global::fl.exit_pending_head), in hand-off order, with t_exit =
// now() under the lock. One relaxed load when there are none.
void drain_exits_locked(Global& g) noexcept;
void fifo_push_locked(Global& g, uint32_t tier, uint32_t idx) noexcept;
void fifo_unlink_locked(Global& g, uint32_t tier, uint32_t idx) noexcept;
// Lock policy for recycling: the service thread blocks on tier mutexes, application threads only
// try them (they never wait behind a concurrent demotion).
enum class Wait : uint8_t { Block, Try };
enum class ReclaimResult : uint8_t { Failed, Moved, Freed, Deferred };
// One recycling step on the oldest unpinned closed chunk of `tier`:
//  * Moved: every record qualifies for tier+1 (ChunkHdr::levels) -> the chunk moved whole to the
//    tier+1 FIFO (O(1), keeps its generation and data).
//  * Freed: qualifying records were copied into tier+1's demotion chunk; or no record qualifies
//    (or it is the last tier) and the chunk was discarded without taking the tier+1 mutex (O(1)
//    for single-source chunks). *freed receives the chunk, owned by the caller (in no list, state
//    Recycling, committed 0, new generation).
//  * Deferred (Wait::Block only): the FIFO head was pinned by a reader; its records were demoted
//    or discarded like for Freed, but the chunk went to the limbo list (reused once unpinned).
//  * Failed: nothing to recycle, or (Wait::Try) the tier+1 mutex was busy / the head pinned.
ReclaimResult reclaim_step(Global& g, uint32_t tier, Wait w, uint32_t* freed) noexcept;
// Gets a chunk for a writer feeding `min_tier`: a free chunk, or one recycled from an
// over-budget tier >= min_tier (highest first), the oldest of min_tier, or the last tier.
// With Wait::Try it never blocks on a tier mutex and finally falls back to reclaim_drop().
uint32_t obtain_chunk(Global& g, uint32_t min_tier, Wait w) noexcept;
// Discards the oldest unpinned chunk of the highest non-empty tier >= min_tier without demotion.
uint32_t reclaim_drop(Global& g, uint32_t min_tier) noexcept;
// One pass of background maintenance: brings every tier back within budget.
void maintain_tiers(Global& g) noexcept;

// State of a chunk captured at pin time.
struct ChunkInfo {
    uint64_t owner_track = 0;  // source thread for records without HAS_SRC (0: demotion chunk)
    uint64_t close_seq = 0;    // completion sequence (0 while writing / demotion chunk open)
    uint8_t tier = 0;
    ChunkState state = ChunkState::Free;
};
// Pins chunk idx if it still has generation `gen` (and is not free/recycling). Returns false if
// it was recycled meanwhile. While pinned the chunk is never recycled (it may still be moved
// whole to the next tier, which does not change its bytes); its bytes below `committed` are
// immutable. Pair with unpin_chunk().
bool pin_chunk(Global& g, uint32_t idx, uint32_t gen, ChunkInfo* info = nullptr) noexcept;
inline void unpin_chunk(Global& g, uint32_t idx) noexcept {
    g.chunks[idx].pins.fetch_sub(1, std::memory_order_acq_rel);
}

// ---- track metadata ----
struct TrackInfo {
    bool known = false;
    proto::TrackKind kind = proto::TrackKind::Thread;
    uint64_t os_tid = 0;
    uint64_t parent = 0;
    uint64_t t_create = 0;
    bool ended = false;
    uint64_t t_end = 0;
    // Exited threads (thread table or graveyard): the last record seq (40 bits) is known.
    bool final_known = false;
    uint64_t final_seq = 0;
    uint32_t name_version = 0;
    // Fibers: the table entry was being rewritten during the read (FiberRead::Busy): alive, name not
    // read (a caller with an older name keeps it).
    bool busy = false;
    std::string name;
};
TrackInfo lookup_track(Global& g, uint64_t track);

// ---- fiber metadata (DESIGN 1.8) ----
// Consistent copy of one fiber-table entry.
struct FiberMetaRead {
    uint64_t track = 0, parent = 0, t_create = 0, t_end = 0;
    bool alive = false;
    bool busy = false;  // Busy read: only track is valid (the fiber is alive)
    char name[49] = {};
};
enum class FiberRead : uint8_t { Absent, Ok, Busy };
// Absent: free or being claimed. Ok: seqlock-validated copy (alive = state Alive and no t_end).
// Busy: the entry is Alive but its metadata was being rewritten during every attempt (set_name in a
// loop on a preempted owner): out.track is valid, the fiber is ALIVE, the rest is not. With may_yield
// the reader yields while a write is in progress (non-application threads only).
FiberRead read_fiber_entry(Global& g, uint32_t idx, FiberMetaRead& out, bool may_yield = true) noexcept;
// FiberEnd record (record.hpp) of a fiber being destroyed (~Fiber): written by the destroying thread at
// the highest level recorded on the fiber; nothing if it has no records or recording is inactive.
void emit_fiber_end(Global& g, Context* c, uint32_t entry, uint64_t track, uint64_t t_end) noexcept;
inline uint32_t fiber_track_slot(uint64_t track) noexcept { return static_cast<uint32_t>(track & kFiberSlotMask); }
inline uint64_t fiber_track_id(uint64_t track) noexcept { return (track >> kFiberSlotBits) & kFiberIdMask; }
// Wire kind of a fiber track id (is_fiber_track): Async for the fiber of an svkt::AsyncZone.
inline proto::TrackKind fiber_track_kind(uint64_t track) noexcept {
    return (track & kFiberAsyncBit) ? proto::TrackKind::Async : proto::TrackKind::Fiber;
}

// ---- locs ----
// Registers a source location (strings copied into the arena). Thread-safe. Returns the loc id
// (never 0 once initialized; the overflow loc when the table is full), 0 before init().
uint32_t register_loc(const char* name, const char* function, const char* file, uint32_t line, uint32_t color,
                      uint8_t level) noexcept;
// The same for a caller that holds g.locs.mu (coro.cpp: a coroutine site and its location are made together).
uint32_t register_loc_nolock(Global& g, const char* name, const char* function, const char* file, uint32_t line,
                             uint32_t color, uint8_t level) noexcept;
bool get_loc(const Global& g, uint32_t id, LocEntry& out) noexcept;
// Set while the calling thread holds LocTable::mu through LocTableLock (DESIGN 1.3 "Reentrancy"). A
// recording signal handler that interrupts the registration and needs a location itself must not lock
// the non-recursive mutex again: it records under Global::reentrant_loc instead. Trivial (thread_local
// rule, DESIGN 1.2).
inline thread_local uint8_t tl_loc_reg = 0;
// LocTable::mu for the location registrations (loc_id_slow, register_loc, coro_site): flags the thread
// (tl_loc_reg) around the lock. Callers check tl_loc_reg first and never nest it.
class LocTableLock {
public:
    explicit LocTableLock(LocTable& t) : mu_(t.mu) {
        tl_loc_reg = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        mu_.lock();
    }
    ~LocTableLock() {
        mu_.unlock();
        std::atomic_signal_fence(std::memory_order_seq_cst);
        tl_loc_reg = 0;
    }
    LocTableLock(const LocTableLock&) = delete;
    LocTableLock& operator=(const LocTableLock&) = delete;

private:
    std::mutex& mu_;
};

// ---- misc ----
uint64_t now() noexcept;
void wake_service(Global& g) noexcept;
// Attaches the calling thread if needed, waiting for the pool lock like register_thread() (tests,
// tools; also with g_attach_never_waits set); nullptr if impossible.
ThreadSlot* current_slot() noexcept;
// Called by ~Fiber: if the fiber is still entered on the calling thread (e.g. a coroutine whose
// exception escaped through unhandled_exception() is destroyed), it is left so that the thread
// never keeps a pointer to the dead context. A fiber entered on another thread cannot be repaired
// (destroying it there is a usage error, like destroying a mutex locked by another thread).
void fiber_destroyed(Context* c) noexcept;

// Records of at most this many bytes are demoted by an application thread that has to recycle a
// chunk itself (reserve exhausted). Larger chunks are left to the service thread; the application
// thread drops the oldest chunk of the highest tier instead (bounded work per chunk switch,
// independent of Config::chunk_size).
inline constexpr uint32_t kAppDemoteMaxBytes = 64u * 1024u;
// Total time an application thread may spin for the pool lock during one chunk switch (only when
// the free stack is empty). It never parks on it: past the deadline every acquisition is a single
// try; a failed one makes the recycling step fail (the event is dropped if no chunk is obtained).
// A copy step whose demotion-chunk handoff fails gets one more such budget per switch.
inline constexpr uint64_t kAppLockSpinNs = 50'000;
// R2: after a failed Try acquisition a thread only pops lock-free (else drops at once) until its
// backoff expires; the backoff doubles per consecutive failing switch within these bounds.
inline constexpr uint64_t kAppBackoffMinNs = 200'000;
inline constexpr uint64_t kAppBackoffMaxNs = 2'000'000;
// Service-thread polling period while chunks are being used / upper bound when idle.
inline constexpr uint32_t kSvcActivePollUs = 1000;
inline constexpr uint32_t kSvcIdlePollUs = 16000;
// Sleep step of the service thread while it polls for a busy lock (pool_bulk_sleep()).
inline constexpr uint32_t kSvcLockSleepUs = 200;

// ---- diagnostics ----
struct SlowPathStats {
    uint64_t switches, self_recycles, chunks_dropped, over_100us;
    double max_switch_ns;
    uint64_t lock_timeouts;       // pool-lock Try acquisitions that failed (switch path)
    uint64_t backoff_drops;       // events dropped during an R2 backoff without trying
    uint64_t cov_unlocked;        // discard ranges applied without the pool lock
    uint64_t events_lost_demote;  // qualifying records lost mid-demotion (also in events_discarded)
    uint32_t drain_max;           // longest closed-list drain (chunks in one acquisition)
    uint32_t headroom;            // current dynamic free-chunk headroom
};
SlowPathStats slow_path_stats() noexcept;
// Zeroes the counters above while the service thread runs (it treats a counter below its last
// reading as restarted from 0, so its chunk-rate estimate is not disturbed).
void reset_slow_path_stats() noexcept;

// ---- test / internal hooks ----
// Cold-path hooks for tests (nullptr / 0 in production; read with one relaxed/acquire load on slow
// paths only, never on the hot path).
// Every event dropped at a chunk switch (kind 0, seq = the sequence number it consumed), every
// qualifying record lost mid-demotion (kind 1, the record's seq) and every record of a chunk dropped
// without demotion (kind 2, reclaim_drop): src = source thread track.
inline std::atomic<void (*)(uint64_t src, uint64_t seq, int kind)> g_loss_test_hook{nullptr};
// close_writing(): between the closed-list push and the unpublish of ThreadSlot::chunk.
inline std::atomic<void (*)(uint32_t idx)> g_close_test_hook{nullptr};
// loc_id_slow(): while it holds LocTable::mu, before it registers the site.
inline std::atomic<void (*)()> g_loc_reg_test_hook{nullptr};
// A recycler right after taking a chunk whose bookkeeping runs outside the pool lock (registered
// in Global::pending), before that bookkeeping.
inline std::atomic<void (*)(uint32_t idx)> g_recycle_test_hook{nullptr};
// Application-thread (Wait::Try) pool-lock acquisitions forced to fail, by site (TrySite bits).
// TrySiteDiscardFlushDeep: discard ranges on entry to tier 2 or later (also TrySiteDiscardFlush).
enum TrySite : uint32_t {
    TrySiteRecycle = 1,
    TrySiteDiscardFlush = 2,
    TrySiteDemoChunk = 4,
    TrySiteDiscardFlushDeep = 8
};
inline std::atomic<uint32_t> g_try_fail_mask{0};
// First init(): called once the pool and every table are allocated, before the Global is published.
// A hook that throws makes init() fail there (as if an allocation had thrown).
inline std::atomic<void (*)(void* pool, size_t pool_bytes)> g_init_test_hook{nullptr};
// Opt-in: the implicit thread attach (first event of a thread, Fiber creation / entry, new_flow_id)
// never waits for a busy pool lock. Read with one relaxed load in the attach slow path only.
//  * false (default): it waits (PoolMutex::lock(): 50 us of spinning, then it may park), so a
//    thread's first event is never lost to lock contention.
//  * true: it spins at most kAppLockSpinNs; if the lock stays busy the event is dropped (counted in
//    events_dropped_no_chunk, but no seq is consumed: the thread has no track, so no Dropped range
//    reports it) and the thread backs off like R2 (kAppBackoffMinNs doubling to kAppBackoffMaxNs),
//    making one single try_lock per event inside the window. Cost (measured): under 16x parallel
//    test load 40 of 192 runs of the test_api case 'many short-lived threads' lost whole threads
//    (0 of 192 when waiting); under TSan the test_server case 'slow consumer' lost 12-492 records
//    per writer that the stream neither delivered nor reported (6 of 6 runs; 0 of 3 when waiting).
// register_thread() and current_slot() always wait; ~Fiber's attach never waits, whatever the
// switch (DESIGN 1.8 invariant 3: a static Fiber destroyed at DLL detach must not park on a lock
// whose holder was killed).
inline std::atomic<bool> g_attach_never_waits{false};

// Library-thread side of LibThread: waits about `us` microseconds on its timer, then returns false if
// the thread was told to stop (it then clears `running` and must return).
bool lib_thread_wait(LibThread& lt, uint32_t us) noexcept;
// Body of the process metrics thread (metrics.cpp).
void metrics_main(Global* g);

// Suspends/resumes background tier maintenance (tests use this for deterministic checks).
void service_pause(bool paused) noexcept;
// Runs one maintenance pass synchronously on the calling thread.
void service_run_once() noexcept;
// Closes the calling thread's current chunk (pushes it to tier 0) so the next event starts a
// new chunk. Used by tests.
void flush_current_thread() noexcept;

}  // namespace svkt::detail

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
