// Internal core state of the instrumentation library: shared chunk pool + tiers (DESIGN
// 1.2/1.3/1.5), thread table, fiber table, source-location table, service thread.
//
// ---------------------------------------------------------------------------------------
// Concurrency overview
// ---------------------------------------------------------------------------------------
// * Global mutex `Global::mu` ("pool lock") guards: the free-chunk stack, every tier FIFO
//   (intrusive list via ChunkHdr::prev/next), tier counts, chunk state/tier/owner_track/
//   close_seq transitions, pin increments, each slot's `chunk` index and metadata (name,
//   state, track), the exited-slot queue and the graveyard. Application threads hold it for
//   O(1) work only. Bulk users (service thread, snapshots, streamer, track lookups) must keep
//   every hold bounded independently of the pool size: walks over FIFOs / tables are done in
//   batches (a few hundred entries) and a batch ends early when PoolMutex::app_waiting().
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
// * Fiber table entries: claimed by CAS on `state`; metadata guarded by a per-entry seqlock.
// ---------------------------------------------------------------------------------------
#pragma once

#include "clock.hpp"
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
inline constexpr int kSlotBits = 20;  // thread track id = (generation << 20) | slot
inline constexpr uint32_t kMaxThreadsLimit = 1u << kSlotBits;
inline constexpr uint32_t kFiberProbe = 64;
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
// (lock()), and bulk users (lock_bulk(), BulkLock) give way while any application thread is
// waiting. Application-thread critical sections are O(1). Fairness at acquisition does not bound
// how long a bulk user *holds* the lock: bulk users walk large structures in bounded batches and
// stop a batch early when app_waiting() (see above).
//
// Waiting policy (both kinds of users): spin with pause for a short, bounded time (the holds
// are short, so the lock is normally released within that time), then block on the mutex. The
// blocked thread is woken directly by the unlock. Waiters never yield the CPU in a loop: on
// Windows std::this_thread::yield() (SwitchToThread) hands the processor to any ready thread on
// it for up to a whole quantum. Under CPU contention (CPU-bound application threads, few cores)
// a yielding waiter came back only after tens of milliseconds, and the yielding also took CPU
// from the lock holder and from the service thread.
//  * Application threads (lock()): spin kAppSpinNs, then block.
//  * Bulk users (lock_bulk()): do not take the lock while an application thread waits (and
//    spin meanwhile) for at most kBulkCourtesyNs, then compete normally (block). Their batches
//    end early while app_waiting(), so a waiting application thread gets the lock after at most
//    one short batch.
// ---------------------------------------------------------------------------------------
inline void cpu_relax() noexcept {
#if SVKT_HAVE_RDTSC
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

class PoolMutex {
public:
    static constexpr uint64_t kAppSpinNs = 50'000;         // pause-spin phase of lock(), then block
    static constexpr uint64_t kBulkCourtesyNs = 100'000;  // lock_bulk() gives way to app waiters this long

    void lock() noexcept {
        if (m_.try_lock()) return;
        waiters_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t t0 = clk::monotonic_ns();
        for (uint32_t i = 1;; ++i) {
            cpu_relax();
            if (m_.try_lock()) break;
            if ((i & 31u) == 0 && clk::monotonic_ns() - t0 >= kAppSpinNs) {
                m_.lock();
                break;
            }
        }
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }
    bool try_lock() noexcept { return m_.try_lock(); }
    void unlock() noexcept { m_.unlock(); }
    void lock_bulk() noexcept {
        uint64_t t0 = 0;
        for (uint32_t i = 1;; ++i) {
            if (waiters_.load(std::memory_order_relaxed) == 0 && m_.try_lock()) return;
            cpu_relax();
            if ((i & 31u) == 0) {
                const uint64_t now = clk::monotonic_ns();
                if (!t0) {
                    t0 = now;
                } else if (now - t0 >= kBulkCourtesyNs) {
                    m_.lock();
                    return;
                }
            }
        }
    }
    // True while an application thread waits in lock(). Bulk holders poll it to end a batch early.
    bool app_waiting() const noexcept { return waiters_.load(std::memory_order_relaxed) != 0; }
    // fork() child: the threads counted in waiters_ do not exist there.
    void reset_waiters_after_fork() noexcept { waiters_.store(0, std::memory_order_relaxed); }

private:
    std::mutex m_;
    std::atomic<uint32_t> waiters_{0};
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
    std::atomic<uint64_t> track{0};
    OpenEntry* open = nullptr;
    uint32_t open_cap = 0;
    // Fibers: flow id of a pending wake-up (coro::note_wake), consumed by the next resumption.
    std::atomic<uint64_t> wake_flow{0};
};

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

struct ChunkHdr {
    std::atomic<uint32_t> committed{0};   // published bytes
    std::atomic<uint32_t> pins{0};        // readers copying this chunk
    std::atomic<uint32_t> generation{0};  // incremented on every recycle
    ChunkState state = ChunkState::Free;  // pool lock
    uint8_t tier = 0;                     // pool lock
    uint32_t prev = kNone, next = kNone;  // FIFO links (pool lock)
    uint64_t owner_track = 0;             // single-source chunks: source thread track; 0 for demotion chunks
    uint64_t close_seq = 0;               // completion sequence number (FIFO order across tiers)
    uint32_t nrec = 0;                    // records in the chunk (valid once closed)
    uint8_t levels = 0;                   // bit L set if a record of level L is present (valid once closed)
    uint64_t t_first = 0, t_last = 0;     // end-time range of the records (valid once closed)
};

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
    uint8_t* data = nullptr;                    // current chunk's data (nullptr = none)
    std::atomic<uint32_t>* committed = nullptr; // current chunk's committed counter
    uint32_t write_off = 0;
    uint32_t cap = 0;
    uint64_t seq = 0;                           // last assigned record sequence number
    uint32_t chunk_nrec = 0;                    // records in the current chunk
    uint32_t last_rec_off = 0;                  // offset of the last record in the current chunk
    uint8_t chunk_levels = 0;                   // level mask of the current chunk
    uint8_t in_write = 0;                       // reentrancy guard
    Context* cur = nullptr;                     // current context (thread ctx or entered fiber)
    uint32_t ctx_sp = 0;
    struct CtxFrame {
        Context* prev;
        Context* fiber;
        uint64_t fiber_track;
        uint64_t t_enter;
        uint32_t depth;
    } ctx_stack[kCtxStackDepth];
    uint64_t flow_local = 0;    // never reset on slot reuse (flow ids stay unique)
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
    uint32_t chunk = kNone;  // current chunk index (written by owner under pool lock)
    uint64_t os_tid = 0;
    uint64_t t_create = 0;
    uint64_t t_exit = 0;
    uint32_t name_version = 0;
    char name[64] = {};
    // ---- thread context ----
    Context ctx;
    OpenEntry open[kOpenStackDepth];
};

struct GraveEntry {
    uint64_t track = 0;
    uint64_t os_tid = 0;
    uint64_t t_create = 0;
    uint64_t t_exit = 0;
    char name[64] = {};
};

// ---------------------------------------------------------------------------------------
// Fiber table
// ---------------------------------------------------------------------------------------
enum FiberEntryState : uint32_t { FiberFree = 0, FiberAlive = 1, FiberEnded = 2, FiberClaiming = 3 };

struct alignas(64) FiberEntry {
    std::atomic<uint32_t> state{FiberFree};
    std::atomic<uint32_t> meta_seq{0};  // seqlock for the metadata below
    std::atomic<uint64_t> track{0};
    std::atomic<uint64_t> parent{0};
    std::atomic<uint64_t> t_create{0};
    std::atomic<uint64_t> t_end{0};
    std::atomic<uint64_t> name_words[6];  // 47 bytes + NUL, stored as words (race-free seqlock reads)
    Context ctx;
    OpenEntry open[kOpenStackDepth];
};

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
    uint32_t budget = 1;     // chunks
    uint8_t min_level = 0;
    // pool lock:
    uint32_t head = kNone, tail = kNone;  // FIFO (head = oldest)
    uint32_t fifo_count = 0;
    uint32_t count = 0;      // chunks attributed to this tier (FIFO + writing (tier 0) + demotion chunk)
    uint32_t demo = kNone;   // demotion chunk (tiers >= 1); swapped under pool lock + mu
    // close_seq of the newest chunk recycled out of FIFO order (an older one was pinned and
    // skipped): the chunks of this FIFO closed before it are followed by a hole, see take_snapshot.
    uint64_t gap_seq = 0;
    // Chunks ever removed from the FIFO (recycled or moved on). Written under the pool lock, read
    // anywhere (snapshot staleness checks).
    std::atomic<uint64_t> removed{0};
    // mu:
    uint32_t demo_off = 0;
    std::mutex mu;           // serializes writers of the demotion chunk
};

struct Global {
    Config cfg;  // immutable after init(), except min_level (written under the init mutex only)
    // cfg.min_level as read by svkt::min_level() without the init mutex.
    std::atomic<uint8_t> min_level_pub{0};
    std::string process_name, host_name, clock_domain;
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
    uint32_t* free_stack = nullptr;
    uint32_t free_count = 0;
    std::atomic<uint32_t> free_count_pub{0};
    uint32_t reserve = 0;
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
    GraveEntry* grave = nullptr;   // ring of metadata of threads whose slot was reused
    uint32_t grave_cap = 0, grave_head = 0, grave_count = 0;
    std::atomic<uint32_t> active_threads{0};
    // Incremented (under the pool lock) whenever a slot becomes reusable: a thread that found the
    // table full retries attaching once this changed (TlsNoSlot).
    std::atomic<uint32_t> slot_epoch{0};

    // fibers
    FiberEntry* fibers = nullptr;
    uint32_t max_fibers = 0;
    std::atomic<uint64_t> next_fiber_block{1};
    std::atomic<uint32_t> alive_fibers{0};

    LocTable locs;
    uint32_t overflow_loc = 0;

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

    clk::ClockLog clock_log;

    // service thread
    std::thread service;
    std::mutex svc_mu;
    std::condition_variable svc_cv;
    bool svc_wake = false;       // svc_mu
    bool svc_stop = false;       // svc_mu
    std::atomic<bool> svc_wake_hint{false};
    std::atomic<bool> svc_running{false};
    std::atomic<bool> svc_paused{false};  // tests: suspend background demotion
    std::atomic<bool> svc_stop_claimed{false};  // one caller of stop_service() joins/detaches
    std::atomic<bool> server_started{false};
};

// Never destroyed. nullptr until the first successful init().
extern std::atomic<Global*> g_global;
// Recording gate: an event of level L is recorded iff L >= g_gate. 0xFF = inactive.
extern std::atomic<uint8_t> g_gate;
extern std::atomic<bool> g_process_exiting;

inline Global* G() noexcept { return g_global.load(std::memory_order_acquire); }

inline uint64_t make_thread_track(uint32_t slot, uint32_t gen) noexcept {
    return (static_cast<uint64_t>(gen) << kSlotBits) | slot;
}
inline bool is_fiber_track(uint64_t track) noexcept { return (track & kFiberTrackBit) != 0; }

// ---- pool primitives (pool lock held = *_locked) ----
uint8_t* chunk_data(const Global& g, uint32_t idx) noexcept;
uint32_t pop_free_locked(Global& g) noexcept;
void push_free_locked(Global& g, uint32_t idx) noexcept;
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
    uint32_t name_version = 0;
    std::string name;
};
TrackInfo lookup_track(Global& g, uint64_t track);

// ---- locs ----
// Registers a source location (strings copied into the arena). Thread-safe. Returns the loc id
// (never 0 once initialized; the overflow loc when the table is full), 0 before init().
uint32_t register_loc(const char* name, const char* function, const char* file, uint32_t line, uint32_t color,
                      uint8_t level) noexcept;
bool get_loc(const Global& g, uint32_t id, LocEntry& out) noexcept;

// ---- misc ----
uint64_t now() noexcept;
void wake_service(Global& g) noexcept;
ThreadSlot* current_slot() noexcept;  // attaches the calling thread if needed; nullptr if impossible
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

// ---- diagnostics ----
struct SlowPathStats {
    uint64_t switches, self_recycles, chunks_dropped, over_100us;
    double max_switch_ns;
};
SlowPathStats slow_path_stats() noexcept;
void reset_slow_path_stats() noexcept;

// ---- test / internal hooks ----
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
