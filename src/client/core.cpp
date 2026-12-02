// Core of the instrumentation library: init/shutdown, thread table + TLS state machine,
// hot-path record writing, shared chunk pool with tiers and demotion, fibers, source
// locations, service thread, statistics. See core.hpp for the concurrency overview.
#include "core.hpp"

#include "platform.hpp"
#include "server_hook.hpp"

#include <svkt/auth.hpp>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#if !defined(_WIN32)
#include <pthread.h>
#endif

#if defined(_MSC_VER)
#pragma warning(disable : 4324)  // structure was padded due to alignment specifier
#endif

namespace svkt::detail {

std::atomic<Global*> g_global{nullptr};
std::atomic<uint8_t> g_gate{0xFF};
std::atomic<bool> g_process_exiting{false};

AppInfo& app_info() {
    // Never destroyed: the server thread may read it during exit (a Windows DLL unload leaks these few bytes).
    static AppInfo* const ai = new AppInfo;
    return *ai;
}

std::vector<std::pair<std::string, std::string>> system_info_entries(const Global& g, uint64_t* version) {
    std::vector<std::pair<std::string, std::string>> out = g.system_info;
    AppInfo& ai = app_info();
    std::lock_guard<std::mutex> lk(ai.mu);
    out.insert(out.end(), ai.entries.begin(), ai.entries.end());
    if (version) *version = ai.version.load(std::memory_order_relaxed);
    return out;
}

namespace {

// ---------------------------------------------------------------------------------------
// Thread-local state: trivially constructible/destructible (DESIGN 1.2).
// ---------------------------------------------------------------------------------------
enum TlsState : uint8_t { TlsUninit = 0, TlsAttaching = 1, TlsActive = 2, TlsDead = 3, TlsNoSlot = 4 };
struct Tls {
    ThreadSlot* slot;
    uint8_t state;
    uint32_t noslot_epoch;  // TlsNoSlot: Global::slot_epoch when the table was found full
};
constinit thread_local Tls tls{nullptr, TlsUninit, 0};
constinit thread_local char tls_pending_name[64] = {};
// Chunk-switch state of an application thread (trivially typed; DESIGN 1.3).
struct TlsApp {
    uint64_t deadline;       // spin deadline of this switch's Try acquisitions (clk::monotonic_ns)
    uint64_t backoff_until;  // R2: single tries only (no spinning) before this (clk::monotonic_ns)
    uint64_t backoff;        // current backoff (ns), 0 = none
    bool copied;             // this switch started its one copying step (reclaim_step phase 2)
    bool lock_failed;        // a Try acquisition failed during this switch
    bool extra_used;         // the copy step's one extra spin budget was used (append_demoted)
    bool in_backoff;         // R2: this switch runs inside the backoff window (single tries only)
};
constinit thread_local TlsApp tls_app{0, 0, 0, false, false, false, false};
// Lock-polling sleeper of the calling thread (the service thread registers its timer).
constinit thread_local os::ServiceTimer* tls_sleeper = nullptr;

inline void bump(std::atomic<uint64_t>& c) noexcept {
    // single writer (the owner thread): plain load + store, no RMW
    c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

std::mutex& init_mutex() {
    static std::mutex* m = new std::mutex;  // never destroyed
    return *m;
}

void copy_name(char (&dst)[64], std::string_view s) noexcept {
    size_t n = proto::Writer::utf8_truncate_len(s, 63);
    if (n) std::memcpy(dst, s.data(), n);
    dst[n] = '\0';
}

void atomic_min(std::atomic<uint64_t>& a, uint64_t v) noexcept {
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
void atomic_max(std::atomic<uint64_t>& a, uint64_t v) noexcept {
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

}  // namespace

uint64_t now() noexcept { return clk::ticks(); }

void pool_bulk_sleep() noexcept {
    if (os::ServiceTimer* t = tls_sleeper) t->sleep_us(kSvcLockSleepUs);
    else std::this_thread::sleep_for(std::chrono::microseconds(kSvcLockSleepUs));
}

uint8_t* chunk_data(const Global& g, uint32_t idx) noexcept { return g.pool + static_cast<size_t>(idx) * g.chunk_size; }

// ---------------------------------------------------------------------------------------
// Pool primitives
// ---------------------------------------------------------------------------------------
// Lock-free free stack (Treiber, ABA tag in the high 32 bits of free_head). Pop: any thread, no
// lock. The acquire CAS pairs with the release CAS of the push (and the pops in between continue
// its release sequence), so the popper sees the header reset and generation bump of the pusher.
uint32_t pop_free(Global& g) noexcept {
    uint64_t h = g.fl.free_head.load(std::memory_order_acquire);
    for (;;) {
        const uint32_t idx = static_cast<uint32_t>(h);
        if (idx == kNone) return kNone;
        const uint32_t nx = g.chunks[idx].link.load(std::memory_order_relaxed);
        const uint64_t nh = (((h >> 32) + 1) << 32) | nx;
        if (g.fl.free_head.compare_exchange_weak(h, nh, std::memory_order_acquire, std::memory_order_acquire)) {
            g.fl.free_count.fetch_sub(1, std::memory_order_relaxed);
            return idx;
        }
    }
}

// Pushes chunk idx (header already reset) onto the free stack. The count goes up first, so it
// never transiently drops below the number of chunks on the stack (no underflow in pop_free).
void free_push(Global& g, uint32_t idx) noexcept {
    g.fl.free_count.fetch_add(1, std::memory_order_relaxed);
    uint64_t h = g.fl.free_head.load(std::memory_order_relaxed);
    for (;;) {
        g.chunks[idx].link.store(static_cast<uint32_t>(h), std::memory_order_relaxed);
        const uint64_t nh = (((h >> 32) + 1) << 32) | idx;
        if (g.fl.free_head.compare_exchange_weak(h, nh, std::memory_order_release, std::memory_order_relaxed)) return;
    }
}

void push_free_locked(Global& g, uint32_t idx) noexcept {
    ChunkHdr& c = g.chunks[idx];
    c.state.store(ChunkState::Free, std::memory_order_relaxed);
    c.owner_track.store(0, std::memory_order_relaxed);
    c.prev = c.next = kNone;
    c.committed.store(0, std::memory_order_relaxed);
    // A new generation (invariant G: under the pool lock, before the push): listings taken before
    // cannot pin this chunk any more, even once a writer re-opens it without the lock.
    c.generation.fetch_add(1, std::memory_order_relaxed);
    free_push(g, idx);
}

void fifo_push_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    TierState& t = g.tiers[tier];
    ChunkHdr& c = g.chunks[idx];
    c.tier = static_cast<uint8_t>(tier);
    c.state.store(ChunkState::Closed, std::memory_order_relaxed);
    c.close_seq = ++g.close_seq;
    c.next = kNone;
    c.prev = t.tail;
    if (t.tail != kNone) g.chunks[t.tail].next = idx;
    else t.head = idx;
    t.tail = idx;
    ++t.fifo_count;
}

void fifo_unlink_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    TierState& t = g.tiers[tier];
    ChunkHdr& c = g.chunks[idx];
    if (c.prev != kNone) g.chunks[c.prev].next = c.next;
    else t.head = c.next;
    if (c.next != kNone) g.chunks[c.next].prev = c.prev;
    else t.tail = c.prev;
    c.prev = c.next = kNone;
    --t.fifo_count;
    t.removed.store(t.removed.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

namespace {

// Pool-lock guard whose acquisition policy follows the caller. Application threads (Wait::Try,
// chunk-switch recycling): try_lock_until() the switch's spin deadline, never park; the caller
// must check owns(). The service thread (Wait::Block): the polite bulk path (always owns).
class PoolGuard {
public:
    PoolGuard(Global& g, Wait w, uint32_t site = TrySiteRecycle) noexcept : m_(g.mu) {
        if (w == Wait::Block) {
            m_.lock_bulk();
            owns_ = true;
            return;
        }
        owns_ = !(g_try_fail_mask.load(std::memory_order_relaxed) & site) && m_.try_lock_until(tls_app.deadline);
        if (!owns_) {
            // (A failed single try inside the R2 backoff window is counted as a backoff drop.)
            if (!tls_app.in_backoff) g.switch_lock_timeouts.fetch_add(1, std::memory_order_relaxed);
            tls_app.lock_failed = true;
        }
    }
    ~PoolGuard() {
        if (owns_) m_.unlock();
    }
    bool owns() const noexcept { return owns_; }
    PoolGuard(const PoolGuard&) = delete;
    PoolGuard& operator=(const PoolGuard&) = delete;

private:
    PoolMutex& m_;
    bool owns_ = false;
};

// Effective budget of tier k: tier 0 lends the service's dynamic headroom to the free stack.
uint32_t tier_budget(const Global& g, uint32_t k) noexcept {
    const uint32_t b = g.tiers[k].budget;
    if (k != 0) return b;
    const uint32_t h = g.headroom.load(std::memory_order_relaxed);
    return h >= b / 2 ? b - b / 2 : b - h;
}
uint32_t tier_count(const Global& g, uint32_t k) noexcept { return g.tiers[k].count.load(std::memory_order_relaxed); }

// Oldest unpinned chunk of a tier FIFO (bounded walk), kNone if none. A pinned head (a reader is
// copying it, for microseconds) is skipped rather than waited for by the recycling paths that only
// discard (reclaim_step phase 1, reclaim_drop); discarding the chunk returned then leaves the head
// behind a hole, which note_recycle_locked() records. Demotion takes the head only (phase 2).
uint32_t oldest_unpinned_locked(Global& g, uint32_t tier) noexcept {
    uint32_t idx = g.tiers[tier].head;
    for (int steps = 0; idx != kNone && steps < 64; ++steps) {
        if (g.chunks[idx].pins.load(std::memory_order_acquire) == 0) return idx;
        idx = g.chunks[idx].next;
    }
    return kNone;
}

// Called before chunk idx is recycled out of tier's FIFO (its records demoted or discarded).
void note_recycle_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    TierState& T = g.tiers[tier];
    if (T.head != idx && g.chunks[idx].close_seq > T.gap_seq) T.gap_seq = g.chunks[idx].close_seq;
}

// Frees the limbo chunks no reader has pinned any more (pool lock held). The list holds at most
// one chunk per concurrent reader pin, so this is O(readers).
void release_limbo_locked(Global& g) noexcept {
    uint32_t* link = &g.limbo_head;
    while (*link != kNone) {
        const uint32_t idx = *link;
        ChunkHdr& c = g.chunks[idx];
        if (c.pins.load(std::memory_order_acquire) == 0) {
            *link = c.next;
            push_free_locked(g, idx);  // committed = 0, new generation
        } else {
            link = &c.next;
        }
    }
}

// Opens chunk idx for writing by t. The caller owns idx exclusively (just popped from the free
// stack, or recycled by itself): no lock. Order: header (owner_track first), then state = Writing
// (release), then ThreadSlot::chunk (release, last): a lister that loads the slot's chunk (acquire)
// and then sees state == Writing with t's track knows the chunk is t's writing chunk.
void make_writing(Global& g, ThreadSlot* t, uint32_t idx) noexcept {
    ChunkHdr& c = g.chunks[idx];
    c.owner_track.store(t->ctx.track.load(std::memory_order_relaxed), std::memory_order_relaxed);
    c.tier = 0;
    c.prev = c.next = kNone;
    c.levels = 0;
    c.nrec = 0;
    c.t_first = c.t_last = 0;
    c.committed.store(0, std::memory_order_relaxed);
    c.state.store(ChunkState::Writing, std::memory_order_release);
    g.tiers[0].count.fetch_add(1, std::memory_order_relaxed);
    t->data = chunk_data(g, idx);
    t->committed = &c.committed;
    t->write_off = 0;
    t->cap = g.chunk_size;
    t->chunk_levels = 0;
    t->chunk_nrec = 0;
    t->last_rec_off = 0;
    t->chunk.store(idx, std::memory_order_release);
}

void atomic_max32(std::atomic<uint32_t>& a, uint32_t v) noexcept {
    uint32_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

// Closes the thread's current chunk without the pool lock (owner thread; must run with
// t->in_write set, or after TlsDead: a recording signal handler must not re-enter it). The chunk
// goes onto the closed list; the next pool-lock acquisition moves it into the tier-0 FIFO
// (drain_closed_locked) in close order. It is pushed BEFORE ThreadSlot::chunk is un-published, so
// it is never in neither place (a lister that no longer sees it as writing finds it through the
// next drain; a fiber that migrated to another thread never shows a silent hole). Meanwhile the
// slot may name a chunk that was drained, recycled and re-opened by another writer: listers
// validate (see core.hpp).
void close_writing(Global& g, ThreadSlot* t) noexcept {
    const uint32_t idx = t->chunk.load(std::memory_order_relaxed);
    t->data = nullptr;
    t->committed = nullptr;
    t->write_off = 0;
    t->cap = 0;
    if (idx == kNone) return;
    ChunkHdr& c = g.chunks[idx];
    c.levels = t->chunk_levels;
    c.nrec = t->chunk_nrec;
    const uint32_t n = c.committed.load(std::memory_order_relaxed);
    if (n > 0) {
        // end-time range of the chunk from its first and last record (O(1))
        const uint64_t owner = c.owner_track.load(std::memory_order_relaxed);
        const uint8_t* p = chunk_data(g, idx);
        rec::View v;
        c.t_first = rec::decode(p, n, owner, v) ? rec::end_time(v) : 0;
        c.t_last = (t->last_rec_off < n && rec::decode(p + t->last_rec_off, n - t->last_rec_off, owner, v))
                       ? rec::end_time(v)
                       : c.t_first;
        if (c.t_last < c.t_first) c.t_last = c.t_first;
    }
    // Seq floor (DESIGN 1.3 "Chunk switch"): every record up to t->seq is committed; stored BEFORE
    // the push, so a pool-lock holder whose drain took this chunk loads at least this value (the
    // release CAS below continues the release sequence the drain's acquire exchange reads).
    t->seq_floor.store(t->seq, std::memory_order_release);
    uint32_t h = g.fl.closed_head.load(std::memory_order_relaxed);
    do {
        c.link.store(h, std::memory_order_relaxed);
    } while (!g.fl.closed_head.compare_exchange_weak(h, idx, std::memory_order_release, std::memory_order_relaxed));
    if (void (*hook)(uint32_t) = g_close_test_hook.load(std::memory_order_acquire)) hook(idx);
    t->chunk.store(kNone, std::memory_order_release);
}

}  // namespace

// PoolMutex acquire hook (pool lock held): the closed list -> tier-0 FIFO, in push order (the list
// is LIFO; every drain takes everything pushed before its exchange, so the FIFO order is the order
// of the pushes). An empty chunk is freed, unless a reader has pinned it (snapshot / streamer
// between pin_chunk() and its committed load): then it is closed like the others (a pinned chunk is
// never reused; it is recycled later at no cost, it holds no record).
void drain_closed_locked(Global& g) noexcept {
    if (g.fl.closed_head.load(std::memory_order_relaxed) == kNone) return;
    uint32_t idx = g.fl.closed_head.exchange(kNone, std::memory_order_acquire);
    uint32_t rev = kNone, n = 0;
    while (idx != kNone) {
        const uint32_t nx = g.chunks[idx].link.load(std::memory_order_relaxed);
        g.chunks[idx].link.store(rev, std::memory_order_relaxed);
        rev = idx;
        idx = nx;
        ++n;
    }
    for (idx = rev; idx != kNone;) {
        ChunkHdr& c = g.chunks[idx];
        const uint32_t nx = c.link.load(std::memory_order_relaxed);
        c.link.store(kNone, std::memory_order_relaxed);
        if (c.committed.load(std::memory_order_relaxed) == 0 && c.pins.load(std::memory_order_acquire) == 0) {
            g.tiers[0].count.fetch_sub(1, std::memory_order_relaxed);
            push_free_locked(g, idx);
        } else {
            fifo_push_locked(g, 0, idx);  // still attributed to tier 0
        }
        idx = nx;
    }
    atomic_max32(g.drain_max, n);
}

namespace {

// Closes tier j's demotion chunk into the tier FIFO (caller holds tiers[j].mu and the pool lock).
void close_demo_locked(Global& g, uint32_t j) noexcept {
    TierState& T = g.tiers[j];
    if (T.demo == kNone) return;
    if (T.demo_off == 0 && g.chunks[T.demo].pins.load(std::memory_order_acquire) == 0) {
        T.count.fetch_sub(1, std::memory_order_relaxed);
        push_free_locked(g, T.demo);
    } else {                             // (an empty pinned chunk is closed too: never reuse a pinned chunk)
        fifo_push_locked(g, j, T.demo);  // count unchanged: the demotion chunk is already attributed
    }
    T.demo = kNone;
    T.demo_off = 0;
}

// Mask of level bits below `min_level`.
inline uint8_t below_mask(uint8_t min_level) noexcept { return static_cast<uint8_t>((1u << min_level) - 1u); }

// Credits `count` records of thread track `src` discarded on entry to `tier` (TierCoverage).
// Normally under the pool lock: the slot cannot then be reused for another thread (attach_slow
// resets cov and stores the new track under the pool lock) between the track check and the update.
// An application thread that could not get the lock applies it anyway (never skip a discard range:
// that would lower the floor of the next-younger tier, an over-claim). Then a slot being reused at
// that very moment may get times older than its new thread's t_create, which snapshots clamp away.
void cov_add(Global& g, uint32_t tier, uint64_t src, uint64_t count, uint64_t t_first, uint64_t t_last) noexcept {
    if (!count || !src || is_fiber_track(src)) return;
    const uint32_t slot = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
    if (slot >= g.max_threads) return;
    ThreadSlot& s = g.slots[slot];
    if (s.ctx.track.load(std::memory_order_relaxed) != src) return;  // slot reused: that thread's coverage is gone
    TierCov& cv = s.cov[tier];
    cv.discarded.fetch_add(count, std::memory_order_relaxed);
    atomic_min(cv.t_first, t_first);
    atomic_max(cv.t_last, t_last);
}

// Records of thread track `src` up to end time t left the retained history (ThreadSlot::t_lost).
// With or without the pool lock (see cov_add: a reused slot only gets an older time than any of
// its own records, which has no effect).
void lost_add(Global& g, uint64_t src, uint64_t t) noexcept {
    if (!src || is_fiber_track(src)) return;
    const uint32_t slot = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
    if (slot >= g.max_threads) return;
    ThreadSlot& s = g.slots[slot];
    if (s.ctx.track.load(std::memory_order_relaxed) != src) return;
    atomic_max(s.t_lost, t);
}

// Discard bookkeeping for TierCoverage of a multi-source chunk, batched per source thread and
// applied under one pool-lock hold (see cov_add) at flush() or when the batch is full. An
// application thread that cannot get the lock in time applies it without (cov_unlocked_updates).
// tier == kNone: records that left the retained history (lost_add) instead.
struct DiscardAcc {
    struct Entry {
        uint64_t src, count, t_first, t_last;
    };
    static constexpr uint32_t kCap = 16;
    DiscardAcc(Global& gr, uint32_t tr, Wait wt) noexcept : g(gr), tier(tr), w(wt) {}
    Global& g;
    uint32_t tier;
    Wait w;
    Entry e[kCap];  // [0, n) valid
    uint32_t n = 0;
    void add(uint64_t s, uint64_t t) noexcept {
        if (!s || is_fiber_track(s)) return;
        Entry* p = (n && e[n - 1].src == s) ? &e[n - 1] : nullptr;
        for (uint32_t i = 0; !p && i < n; ++i)
            if (e[i].src == s) p = &e[i];
        if (!p) {
            if (n == kCap) flush();
            p = &e[n++];
            *p = Entry{s, 0, ~0ull, 0};
        }
        ++p->count;
        if (t < p->t_first) p->t_first = t;
        if (t > p->t_last) p->t_last = t;
    }
    void flush() noexcept {
        if (!n) return;
        PoolGuard lk(g, w, TrySiteDiscardFlush | (tier != kNone && tier >= 2 ? TrySiteDiscardFlushDeep : 0u));
        if (!lk.owns() && tier != kNone) g.cov_unlocked_updates.fetch_add(1, std::memory_order_relaxed);
        for (uint32_t i = 0; i < n; ++i) {
            if (tier == kNone) lost_add(g, e[i].src, e[i].t_last);
            else cov_add(g, tier, e[i].src, e[i].count, e[i].t_first, e[i].t_last);
        }
        n = 0;
    }
};

// One more spin budget (kAppLockSpinNs from now) for the copy step of this chunk switch, at most
// once per switch: a demotion-chunk handoff that fails mid-copy loses the rest of the chunk's
// qualifying records (a hole inside the next tier's history).
bool app_extra_budget() noexcept {
    if (tls_app.extra_used) return false;
    tls_app.extra_used = true;
    const uint64_t d = clk::monotonic_ns() + kAppLockSpinNs;
    if (d > tls_app.deadline) tls_app.deadline = d;
    return true;
}

// Appends a record (rewritten with HAS_SRC|HAS_TRACK) to tier j's demotion chunk.
// Caller holds g.tiers[j].mu. Returns false if no chunk could be obtained (or, Wait::Try, the pool
// lock to close / install the demotion chunk).
bool append_demoted(Global& g, uint32_t j, const rec::View& v, Wait w) noexcept {
    TierState& T = g.tiers[j];
    const bool had_src = (v.raw_flags & rec::kHasSrc) != 0;
    const bool had_track = (v.raw_flags & rec::kHasTrack) != 0;
    const uint32_t old_prefix = rec::kHeaderSize + (had_src ? 8u : 0u) + (had_track ? 8u : 0u);
    const uint32_t new_size = v.size - old_prefix + rec::kHeaderSize + 16u;
    if (new_size > rec::kMaxRecordSize || new_size > g.chunk_size) return false;

    if (T.demo == kNone || T.demo_off + new_size > g.chunk_size) {
        for (int attempt = 0;; ++attempt) {
            PoolGuard lk(g, w, TrySiteDemoChunk);
            if (lk.owns()) {
                close_demo_locked(g, j);
                break;
            }
            if (attempt > 0 || !app_extra_budget()) return false;
        }
        const uint32_t n = obtain_chunk(g, j, w);
        if (n == kNone) return false;
        ChunkHdr& c = g.chunks[n];
        for (int attempt = 0;; ++attempt) {
            PoolGuard lk(g, w, TrySiteDemoChunk);
            if (lk.owns()) {
                c.state.store(ChunkState::Demotion, std::memory_order_relaxed);
                c.tier = static_cast<uint8_t>(j);
                c.owner_track.store(0, std::memory_order_relaxed);
                c.prev = c.next = kNone;
                c.levels = 0;
                c.nrec = 0;
                c.t_first = ~0ull;
                c.t_last = 0;
                c.committed.store(0, std::memory_order_relaxed);
                T.demo = n;
                T.demo_off = 0;
                T.count.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (attempt > 0 || !app_extra_budget()) {
                // Give the chunk back without the lock. This thread owns it exclusively (popped
                // free, or recycled: committed 0, generation already bumped under the lock and
                // never published since), so it needs no new generation (invariant G).
                c.state.store(ChunkState::Free, std::memory_order_relaxed);
                c.owner_track.store(0, std::memory_order_relaxed);
                c.prev = c.next = kNone;
                c.committed.store(0, std::memory_order_relaxed);
                free_push(g, n);
                return false;
            }
        }
    }
    ChunkHdr& dc = g.chunks[T.demo];
    uint8_t* d = chunk_data(g, T.demo) + T.demo_off;
    rec::Header h;
    std::memcpy(&h, v.raw, sizeof h);
    h.size = static_cast<uint16_t>(new_size);
    h.flags = static_cast<uint16_t>(h.flags | rec::kHasSrc | rec::kHasTrack);
    std::memcpy(d, &h, sizeof h);
    std::memcpy(d + 16, &v.src, 8);
    std::memcpy(d + 24, &v.track, 8);
    std::memcpy(d + 32, v.raw + old_prefix, v.size - old_prefix);
    T.demo_off += new_size;
    dc.levels = static_cast<uint8_t>(dc.levels | (1u << v.level));
    ++dc.nrec;
    const uint64_t te = rec::end_time(v);
    if (te < dc.t_first) dc.t_first = te;
    if (te > dc.t_last) dc.t_last = te;
    dc.committed.store(T.demo_off, std::memory_order_release);
    return true;
}

// Copies the qualifying records of chunk idx (recycled out of tier k) into tier k+1's demotion
// chunk. Caller holds tiers[k+1].mu.
void demote_records(Global& g, uint32_t k, uint32_t idx, uint64_t owner, Wait w) noexcept {
    const uint8_t* p = chunk_data(g, idx);
    const uint32_t n = g.chunks[idx].committed.load(std::memory_order_acquire);
    const uint8_t min_level = g.tiers[k + 1].min_level;
    uint64_t demoted = 0, discarded = 0, lost_n = 0;
    rec::View v;
    DiscardAcc acc{g, k + 1, w};
    // Qualifying records that could not be appended (no chunk for tier k+1, overload) are lost,
    // not "discarded on entry to tier k+1": counting them as discards would let tier k+1's
    // coverage claim their time span as complete at its min_level (they go to t_lost instead).
    DiscardAcc lost{g, kNone, w};
    for (uint32_t off = 0; off < n;) {
        if (!rec::decode(p + off, n - off, owner, v)) break;
        off += v.size;
        if (v.level < min_level) {
            ++discarded;
            acc.add(v.src, rec::end_time(v));
        } else if (append_demoted(g, k + 1, v, w)) {
            ++demoted;
        } else {
            ++discarded;
            ++lost_n;
            lost.add(v.src, rec::end_time(v));
            if (void (*hook)(uint64_t, uint64_t, int) = g_loss_test_hook.load(std::memory_order_acquire))
                hook(v.src, v.seq, 1);
        }
    }
    acc.flush();
    lost.flush();
    if (lost_n) g.events_lost_demote.fetch_add(lost_n, std::memory_order_relaxed);
    if (demoted) g.events_demoted.fetch_add(demoted, std::memory_order_relaxed);
    if (discarded) g.events_discarded.fetch_add(discarded, std::memory_order_relaxed);
}

}  // namespace

namespace {

// Unlinks chunk idx from tier's FIFO for recycling (pool lock held).
void take_for_recycle_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    note_recycle_locked(g, tier, idx);
    fifo_unlink_locked(g, tier, idx);
    g.tiers[tier].count.fetch_sub(1, std::memory_order_relaxed);
    ChunkHdr& c = g.chunks[idx];
    c.state.store(ChunkState::Recycling, std::memory_order_relaxed);
    c.generation.fetch_add(1, std::memory_order_relaxed);  // readers can no longer pin it
    g.recycles_in_flight.fetch_add(1, std::memory_order_relaxed);
}

// Registers the pending per-thread bookkeeping of a multi-source chunk taken for recycling (pool
// lock held, same hold as the take): records out of `tier` up to t_last are lost (lost) or
// discarded on entry to tier+1. take_snapshot() reads the active entries instead of waiting for the
// recycle (Global::PendingRecycle). Returns the entry, or kNone if the table is full
// (pending_overflow: snapshots then wait for those, bounded).
uint32_t pending_add_locked(Global& g, uint32_t tier, bool lost, uint64_t t_last) noexcept {
    for (uint32_t i = 0; i < Global::kPendingCap; ++i) {
        Global::PendingRecycle& e = g.pending[i];
        if (e.active.load(std::memory_order_relaxed) != 0) continue;
        e.tier = tier;
        e.lost = lost ? 1 : 0;
        e.t_last = t_last;
        e.active.store(1, std::memory_order_relaxed);
        return i;
    }
    g.pending_overflow.fetch_add(1, std::memory_order_relaxed);
    return kNone;
}
// The bookkeeping registered by pending_add_locked() was applied (no lock needed).
void pending_done(Global& g, uint32_t i) noexcept {
    if (i == kNone) g.pending_overflow.fetch_sub(1, std::memory_order_release);
    else g.pending[i].active.store(0, std::memory_order_release);
}
void recycle_test_hook(uint32_t idx) noexcept {
    if (void (*hook)(uint32_t) = g_recycle_test_hook.load(std::memory_order_acquire)) hook(idx);
}

// End of a recycle started under the pool lock: the records were copied / accounted for.
void finish_recycle(Global& g, uint32_t idx) noexcept {
    g.chunks[idx].committed.store(0, std::memory_order_relaxed);
    g.recycles_in_flight.fetch_sub(1, std::memory_order_release);
}

// Discards a chunk none of whose records qualify for tier `next` (no tier lock needed). The
// coverage of single-source chunks was credited by the caller under the pool lock (O(1));
// demotion chunks (several sources) are scanned here. next == kNone: the chunk aged out of the
// last tier (ThreadSlot::t_lost).
void discard_unqualified(Global& g, uint32_t next, uint32_t idx, uint64_t owner, uint32_t nrec, Wait w) noexcept {
    if (owner == 0) {
        DiscardAcc acc{g, next, w};
        const uint8_t* p = chunk_data(g, idx);
        const uint32_t n = g.chunks[idx].committed.load(std::memory_order_acquire);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            if (!rec::decode(p + off, n - off, owner, v)) break;
            off += v.size;
            acc.add(v.src, rec::end_time(v));
        }
        acc.flush();
    }
    g.events_discarded.fetch_add(nrec, std::memory_order_relaxed);
}

}  // namespace

ReclaimResult reclaim_step(Global& g, uint32_t tier, Wait w, uint32_t* freed) noexcept {
    const bool has_next = tier + 1 < g.ntiers;
    const uint8_t next_min = has_next ? g.tiers[tier + 1].min_level : 0;

    // Phase 1 (pool lock only): the last tier, and chunks with no record qualifying for the next
    // tier, are recycled without touching the next tier, hence without its mutex.
    {
        uint32_t idx;
        uint64_t owner = 0;
        uint32_t nrec;
        bool unqualified = false;
        bool scan_lost = false;  // last tier, multi-source head: per-thread t_lost needs a scan
        bool pend_reg = false;   // multi-source bookkeeping after the take: registered pending
        uint32_t pend = kNone;
        {
            PoolGuard lk(g, w);
            if (!lk.owns()) return ReclaimResult::Failed;
            idx = oldest_unpinned_locked(g, tier);
            if (idx == kNone) return ReclaimResult::Failed;
            ChunkHdr& c = g.chunks[idx];
            nrec = c.nrec;
            unqualified = has_next && (c.levels & static_cast<uint8_t>(~below_mask(next_min))) == 0;
            const uint64_t c_owner = c.owner_track.load(std::memory_order_relaxed);
            const bool long_scan = c_owner == 0 && c.committed.load(std::memory_order_relaxed) > kAppDemoteMaxBytes;
            if (has_next && !unqualified) {
                idx = kNone;  // needs the next tier: phase 2
            } else if (w == Wait::Try && unqualified && long_scan) {
                return ReclaimResult::Failed;  // header scan too long for an application thread
            } else {
                owner = c_owner;
                if (unqualified) cov_add(g, tier + 1, owner, nrec, c.t_first, c.t_last);
                // Out of the last tier: the thread's history now starts after these records. Also
                // for an out-of-order recycle behind a pinned head: that leaves older records
                // retained, so this under-claims their coverage, but over-claiming (a range over
                // time whose newer records are gone) would be wrong once the head goes too.
                // An application thread skips the scan of a large demotion chunk (that thread's
                // coverage may then claim a little too much; never with the default chunk size).
                if (!has_next) {
                    if (owner) lost_add(g, owner, c.t_last);
                    else scan_lost = !(w == Wait::Try && long_scan);
                }
                if (owner == 0 && (unqualified || scan_lost)) {
                    pend = pending_add_locked(g, tier, !has_next, c.t_last);
                    pend_reg = true;
                }
                take_for_recycle_locked(g, tier, idx);
            }
        }
        if (idx != kNone) {
            if (pend_reg) recycle_test_hook(idx);
            if (unqualified) {
                discard_unqualified(g, tier + 1, idx, owner, nrec, w);
            } else {
                if (scan_lost) discard_unqualified(g, kNone, idx, 0, 0, w);
                g.events_discarded.fetch_add(nrec, std::memory_order_relaxed);  // oldest data of the last tier
            }
            if (pend_reg) pending_done(g, pend);
            finish_recycle(g, idx);
            *freed = idx;
            return ReclaimResult::Freed;
        }
    }

    // Phase 2: (some) records qualify for the next tier -> its mutex is needed.
    std::mutex& tm = g.tiers[tier + 1].mu;
    if (w == Wait::Try) {
        if (!tm.try_lock()) return ReclaimResult::Failed;
    } else {
        polite_lock(tm);  // R1: never parks (an application thread may hold it for its copy step)
    }
    std::unique_lock<std::mutex> tl(tm, std::adopt_lock);
    uint32_t idx;
    uint64_t owner;
    uint32_t nrec;
    bool unqualified;
    bool pinned = false;
    // Re-pick (the FIFO may have changed meanwhile), strictly the head: records enter tier+1 in
    // FIFO order only. Demoting or moving a younger chunk while a reader has the head pinned would
    // put its records into tier+1 before the head's, and tier+1 recycles (and snapshots age) by
    // chunk order, so a younger chunk's records could age out before older ones: a hole inside the
    // retained history. A pinned head is never waited for (the tier+1 mutex is held here, which
    // application threads try): moving it whole does not touch its bytes, and demoting it only
    // reads them, so the service thread demotes it at once and parks the chunk in the limbo list
    // until the reader unpins it (Deferred). Application threads need a chunk to write into, so
    // they fail instead (obtain_chunk falls back).
    {
        PoolGuard lk(g, w);
        if (!lk.owns()) return ReclaimResult::Failed;
        idx = g.tiers[tier].head;
        if (idx == kNone) return ReclaimResult::Failed;
        ChunkHdr& c = g.chunks[idx];
        pinned = c.pins.load(std::memory_order_acquire) != 0;
        nrec = c.nrec;
        const uint32_t used = c.committed.load(std::memory_order_relaxed);
        const TierState& next = g.tiers[tier + 1];
        // Whole-chunk move only for well-filled chunks, and only if the next tier's demotion chunk
        // (closed first, see below) is empty or well filled: sparse chunks (idle or short-lived
        // threads) are compacted into the demotion chunk instead, so the next tier's budget holds
        // records, not mostly-empty chunks.
        // (An application thread that may not copy this chunk moves it regardless of the latter.)
        const bool too_big_for_app = w == Wait::Try && used > kAppDemoteMaxBytes;
        const bool dense =
            used >= g.chunk_size - g.chunk_size / 4 &&
            (next.demo == kNone || next.demo_off == 0 || next.demo_off >= g.chunk_size / 2 || too_big_for_app);
        if ((c.levels & below_mask(next_min)) == 0 && dense) {
            // Every record qualifies for the next tier: move the chunk as a whole (O(1), no copy;
            // allowed while pinned: bytes, generation and owner are unchanged).
            // The next tier's demotion chunk holds older records, so it is closed first to keep
            // the FIFO in time order.
            close_demo_locked(g, tier + 1);
            fifo_unlink_locked(g, tier, idx);
            g.tiers[tier].count.fetch_sub(1, std::memory_order_relaxed);
            fifo_push_locked(g, tier + 1, idx);
            g.tiers[tier + 1].count.fetch_add(1, std::memory_order_relaxed);
            g.events_demoted.fetch_add(nrec, std::memory_order_relaxed);
            return ReclaimResult::Moved;
        }
        if (pinned && w == Wait::Try) return ReclaimResult::Failed;
        // An application thread copies (or scans) at most one chunk per chunk switch: the nested
        // recycling for the copy's destination chunk may only pop, move whole, discard
        // single-source chunks or drop (bounded work per switch).
        if (w == Wait::Try && tls_app.copied) return ReclaimResult::Failed;
        unqualified = (c.levels & static_cast<uint8_t>(~below_mask(next_min))) == 0;
        owner = c.owner_track.load(std::memory_order_relaxed);
        // Application threads (reserve exhausted) copy at most kAppDemoteMaxBytes per step: a
        // larger chunk is left to the service thread (the caller falls back to dropping).
        if (too_big_for_app && !(unqualified && owner != 0)) return ReclaimResult::Failed;
        if (unqualified) cov_add(g, tier + 1, owner, nrec, c.t_first, c.t_last);
        take_for_recycle_locked(g, tier, idx);
    }
    if (w == Wait::Try) tls_app.copied = true;
    // Scan + copy without the pool lock (bounded: one chunk; only reads the chunk). The discard
    // bookkeeping is applied before tiers[tier+1].mu is released (snapshot barrier).
    if (unqualified) discard_unqualified(g, tier + 1, idx, owner, nrec, w);
    else demote_records(g, tier, idx, owner, w);
    if (pinned) {
        // Records accounted; the bytes stay untouched until the reader is done with them.
        g.recycles_in_flight.fetch_sub(1, std::memory_order_release);
        PoolGuard lk(g, w);
        g.chunks[idx].next = g.limbo_head;
        g.limbo_head = idx;
        release_limbo_locked(g);  // (the reader may be done already)
        return ReclaimResult::Deferred;
    }
    finish_recycle(g, idx);
    *freed = idx;
    return ReclaimResult::Freed;
}

uint32_t obtain_chunk(Global& g, uint32_t min_tier, Wait w) noexcept {
    const uint32_t last = g.ntiers - 1;
    for (uint32_t attempt = 0; attempt < 2 * g.ntiers + 2; ++attempt) {
        uint32_t cand[kMaxTiers + 2];
        uint32_t nc = 0;
        {
            uint32_t f = pop_free(g);
            if (f != kNone) return f;
            PoolGuard lk(g, w);
            if (!lk.owns()) break;  // (Wait::Try) the lock holder is slow: drop instead, below
            if (g.limbo_head != kNone) release_limbo_locked(g);
            f = pop_free(g);
            if (f != kNone) return f;
            auto add = [&](uint32_t j) {
                for (uint32_t i = 0; i < nc; ++i)
                    if (cand[i] == j) return;
                if (oldest_unpinned_locked(g, j) != kNone) cand[nc++] = j;
            };
            // 1. over-budget tiers, highest first (the last tier is the cheapest: no demotion)
            for (uint32_t j = last + 1; j-- > min_tier;)
                if (tier_count(g, j) > tier_budget(g, j)) add(j);
            // 2. the oldest data of the tier being fed, 3. the last tier (never needs a tier lock)
            add(min_tier);
            add(last);
        }
        if (nc == 0) return kNone;
        bool progress = false;
        for (uint32_t i = 0; i < nc && !progress; ++i) {
            uint32_t idx = kNone;
            ReclaimResult r = reclaim_step(g, cand[i], w, &idx);
            if (r == ReclaimResult::Freed) return idx;
            if (r == ReclaimResult::Moved || r == ReclaimResult::Deferred) progress = true;  // re-evaluate budgets
        }
        if (!progress) break;
    }
    // Application threads (Wait::Try) must not wait behind a concurrent demotion: as a last
    // resort drop the oldest chunk of the highest non-empty tier without demoting it (the oldest
    // retained data), so the newest events are kept.
    if (w == Wait::Try) return reclaim_drop(g, min_tier);
    return kNone;
}

uint32_t reclaim_drop(Global& g, uint32_t min_tier) noexcept {
    uint32_t idx = kNone;
    uint32_t nrec = 0;
    uint64_t ho = 0;
    bool scan_lost = false;
    uint32_t pend = kNone;
    {
        PoolGuard lk(g, Wait::Try);
        if (!lk.owns()) return kNone;
        for (uint32_t j = g.ntiers; j-- > min_tier && idx == kNone;) {
            idx = oldest_unpinned_locked(g, j);
            if (idx == kNone) continue;
            // Lost from the retained history: aged out of the last tier, or (overload) dropped
            // from a younger tier with records that qualified for it. Either way the thread's
            // coverage must not claim this time any more (see reclaim_step phase 1).
            {
                const ChunkHdr& h = g.chunks[idx];
                ho = h.owner_track.load(std::memory_order_relaxed);
                if (ho) {
                    lost_add(g, ho, h.t_last);
                } else {
                    scan_lost = h.committed.load(std::memory_order_relaxed) <= kAppDemoteMaxBytes;
                    if (scan_lost) pend = pending_add_locked(g, j, true, h.t_last);
                }
            }
            note_recycle_locked(g, j, idx);
            fifo_unlink_locked(g, j, idx);
            g.tiers[j].count.fetch_sub(1, std::memory_order_relaxed);
            ChunkHdr& c = g.chunks[idx];
            c.state.store(ChunkState::Recycling, std::memory_order_relaxed);
            c.generation.fetch_add(1, std::memory_order_relaxed);
            g.recycles_in_flight.fetch_add(1, std::memory_order_relaxed);
            nrec = c.nrec;
        }
    }
    if (idx == kNone) return kNone;
    if (scan_lost) {
        recycle_test_hook(idx);
        discard_unqualified(g, kNone, idx, 0, 0, Wait::Try);
        pending_done(g, pend);
    }
    // Test accounting (kind 2): every dropped record by identity. This thread owns the chunk until
    // finish_recycle (taken under the pool lock, generation bumped: no new pins), so its bytes and
    // committed count are stable.
    if (void (*hook)(uint64_t, uint64_t, int) = g_loss_test_hook.load(std::memory_order_acquire)) {
        const uint8_t* p = chunk_data(g, idx);
        const uint32_t n = g.chunks[idx].committed.load(std::memory_order_acquire);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            if (!rec::decode(p + off, n - off, ho, v)) break;
            off += v.size;
            hook(v.src, v.seq, 2);
        }
    }
    g.events_discarded.fetch_add(nrec, std::memory_order_relaxed);
    g.chunks_dropped.fetch_add(1, std::memory_order_relaxed);
    finish_recycle(g, idx);
    return idx;
}

void maintain_tiers(Global& g) noexcept {
    uint32_t to_free = kNone;
    for (uint32_t k = 0; k < g.ntiers; ++k) {
        for (uint32_t guard = 0; guard < g.nchunks; ++guard) {
            {
                // one bulk acquisition: return the previously freed chunk + check the budget
                BulkLock lk(g.mu);
                if (to_free != kNone) {
                    push_free_locked(g, to_free);
                    to_free = kNone;
                }
                if (g.limbo_head != kNone) release_limbo_locked(g);
                if (tier_count(g, k) <= tier_budget(g, k)) break;
            }
            uint32_t idx = kNone;
            ReclaimResult r = reclaim_step(g, k, Wait::Block, &idx);
            if (r == ReclaimResult::Failed) break;
            if (r == ReclaimResult::Freed) to_free = idx;
        }
    }
    if (to_free != kNone) {
        BulkLock lk(g.mu);
        push_free_locked(g, to_free);
    }
}

bool pin_chunk(Global& g, uint32_t idx, uint32_t gen, ChunkInfo* info) noexcept {
    BulkLock lk(g.mu);
    ChunkHdr& c = g.chunks[idx];
    // Generation first (invariant G): a chunk re-opened since the listing has a new one, and its
    // other fields may be written without the lock by its new writer.
    if (c.generation.load(std::memory_order_relaxed) != gen) return false;
    const ChunkState st = c.state.load(std::memory_order_acquire);
    if (st == ChunkState::Free || st == ChunkState::Recycling) return false;
    c.pins.fetch_add(1, std::memory_order_acq_rel);
    if (info) {
        info->owner_track = c.owner_track.load(std::memory_order_relaxed);
        info->close_seq = (st == ChunkState::Closed) ? c.close_seq : 0;
        info->tier = c.tier;
        info->state = st;
    }
    return true;
}

// No system call: a wake-up (futex / event) can hand the caller's CPU to the woken service thread
// (above-normal priority) and leave the caller waiting for a whole scheduling round (measured:
// tens of milliseconds on Windows under CPU contention). The service thread polls svc_need.
void wake_service(Global& g) noexcept {
    if (!g.svc_need.load(std::memory_order_relaxed)) g.svc_need.store(true, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------
// Thread attach / exit
// ---------------------------------------------------------------------------------------
namespace {

void bury_locked(Global& g, ThreadSlot& s) noexcept {
    GraveEntry& e = g.grave[g.grave_head];
    e.track = s.ctx.track.load(std::memory_order_relaxed);
    e.os_tid = s.os_tid;
    e.t_create = s.t_create.load(std::memory_order_relaxed);
    e.t_exit = s.t_exit;
    // Owner-only state, readable here: the slot is Exited (the owner's last write preceded that mark, see
    // Streamer::scan_exits) and its new owner attaches only after this, in the same hold.
    e.final_seq = s.seq & rec::kSeqMask;
    std::memcpy(e.name, s.name, sizeof e.name);
    g.grave_head = (g.grave_head + 1) % g.grave_cap;
    if (g.grave_count < g.grave_cap) ++g.grave_count;
    ++g.grave_total;
}

// Renames slot t to `name` (pool lock held: lookup_track and bury_locked read the name under it).
void apply_name_locked(ThreadSlot& t, const char (&name)[64]) noexcept {
    std::memcpy(t.name, name, sizeof t.name);
    t.name[63] = '\0';
    ++t.name_version;
    t.name_pending = 0;
}

// Marks the slot of a thread that has exited Exited and queues it for reuse (pool lock held). The
// owner's last write (records, seq, the closed-list push of its chunk) happens before this: either
// the owner itself runs it, or it handed the slot off with a release push that the caller's drain
// took with an acquire exchange (Streamer::scan_exits relies on it).
void retire_slot_locked(Global& g, ThreadSlot& t, uint64_t t_exit) noexcept {
    t.t_exit = t_exit;
    t.state.store(SlotState::Exited, std::memory_order_relaxed);
    g.exited_q[(g.exited_head + g.exited_count) % g.max_threads] = t.index;
    ++g.exited_count;
    g.slot_epoch.fetch_add(1, std::memory_order_relaxed);
    g.active_threads.fetch_sub(1, std::memory_order_relaxed);
}

}  // namespace

void drain_exits_locked(Global& g) noexcept {
    if (g.fl.exit_pending_head.load(std::memory_order_relaxed) == kNone) return;
    // Acquire: pairs with the release CAS of every push taken here (pushes continue each other's
    // release sequence), so the exiting owners' writes (exit_name, records, seq) are visible.
    uint32_t h = g.fl.exit_pending_head.exchange(kNone, std::memory_order_acquire);
    // The exit time is sampled here, under the lock, not by the owner before its hand-off: so a
    // slot retired after an earlier hold (Streamer::start reads hist_ck_ and hist_start_ticks_ in
    // one hold) has a t_exit above that hold's now(), and one retired before it had its last chunk
    // drained before it. Later than the real exit by at most the time to the next acquisition.
    const uint64_t t_exit = now();
    uint32_t fifo = kNone;  // reversed: hand-off order (slot reuse order follows exit order)
    while (h != kNone) {
        ThreadSlot& s = g.slots[h];
        const uint32_t nx = s.exit_link.load(std::memory_order_relaxed);
        s.exit_link.store(fifo, std::memory_order_relaxed);
        fifo = h;
        h = nx;
    }
    while (fifo != kNone) {
        ThreadSlot& s = g.slots[fifo];
        fifo = s.exit_link.load(std::memory_order_relaxed);
        s.exit_link.store(kNone, std::memory_order_relaxed);
        if (s.name_pending) apply_name_locked(s, s.exit_name);
        retire_slot_locked(g, s, t_exit);
    }
}

namespace {

void on_thread_exit(void* v) {
    ThreadSlot* t = static_cast<ThreadSlot*>(v);
    if (!t) return;
    // Already retired (Windows: the FLS callback and the thread_local backstop may both run at
    // the exit of a thread; the service thread never holds a slot).
    if (tls.state == TlsDead) return;
    // The hook must only retire the calling thread's own slot. Windows: FLS callbacks also run
    // when a Win32 fiber holding the value is deleted (DeleteFiber), on the deleting thread, which
    // may be another thread while the owner keeps recording into its chunk; or on the owner while
    // it runs another fiber. In both cases the owner is alive: it re-arms the hook later.
    if (tls.slot != t || !os::thread_exit_hook_is_exit()) {
        t->exit_hook_lost.store(true, std::memory_order_relaxed);
        return;
    }
    tls.state = TlsDead;
    tls.slot = nullptr;
    Global* g = G();
    if (!g) return;
    // Release fibers this thread still holds (no records: the thread is going away).
    while (t->ctx_sp > 0) {
        --t->ctx_sp;
        if (Context* fc = t->ctx_stack[t->ctx_sp].fiber) fc->owner.store(0, std::memory_order_release);
    }
    t->cur = &t->ctx;
    if (g_process_exiting.load(std::memory_order_acquire)) return;
    // Lock-free (TlsDead is set: a recording signal handler cannot re-enter it).
    close_writing(*g, t);
    // Never waits for a busy pool lock (its holder may be descheduled, or during process teardown
    // killed while holding it): a bounded spin, then the slot is handed off to the next pool-lock
    // holder (drain_exits_locked), which retires it exactly as below.
    if (g->mu.try_lock_until(clk::monotonic_ns() + kAppLockSpinNs)) {
        std::lock_guard<PoolMutex> lk(g->mu, std::adopt_lock);
        if (t->name_pending) apply_name_locked(*t, tls_pending_name);
        retire_slot_locked(*g, *t, now());  // t_exit sampled under the lock (Streamer::start)
        return;
    }
    if (t->name_pending) std::memcpy(t->exit_name, tls_pending_name, sizeof t->exit_name);
    // Release: everything this thread wrote happens before the drainer's acquire exchange.
    uint32_t h = g->fl.exit_pending_head.load(std::memory_order_relaxed);
    do {
        t->exit_link.store(h, std::memory_order_relaxed);
    } while (!g->fl.exit_pending_head.compare_exchange_weak(h, t->index, std::memory_order_release,
                                                            std::memory_order_relaxed));
}

// How an attach waits for the pool lock.
//  * Implicit: the first event of a thread, Fiber creation / entry, new_flow_id. Waits like Park
//    by default; with detail::g_attach_never_waits set it behaves like NoPark.
//  * Park: explicit setup calls (register_thread, current_slot). PoolMutex::lock(), so the thread
//    has its slot afterwards.
//  * NoPark: ~Fiber (emit_fiber_end), whatever the switch: a static Fiber destroyed at DLL detach
//    must not park on a lock whose holder was killed (DESIGN 1.8 invariant 3).
enum class AttachWait : uint8_t { Implicit, Park, NoPark };

// count_drop: the caller is about to record an event, which is lost if no slot is obtained
// (counted in dropped_no_slot, reported as events_dropped_no_chunk).
// A non-parking attach spins at most kAppLockSpinNs for the lock. If that fails the attach fails
// (the caller's event is counted as lost; no seq is consumed, the thread has no track yet) and the
// thread backs off like rule R2 (tls_app: the thread has no slot, so no chunk switch uses it):
// until the backoff expires each attempt makes one single try_lock (no spin), so the thread
// attaches as soon as the lock is free again; the backoff doubles per consecutive failed spin
// (kAppBackoffMinNs .. kAppBackoffMaxNs). So a descheduled (or, at process exit, killed) lock
// holder never blocks such an attach.
ThreadSlot* attach_slow(bool count_drop, AttachWait wait) noexcept {
    if (tls.state == TlsNoSlot) {
        // The table was full when this thread first recorded. Every event is counted as lost, and
        // attaching is retried (one pool-lock acquisition) only once a slot was released since.
        Global* g = G();
        if (!g || g_gate.load(std::memory_order_relaxed) == 0xFF) return nullptr;
        if (g->slot_epoch.load(std::memory_order_relaxed) == tls.noslot_epoch) {
            if (count_drop) g->dropped_no_slot.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        tls.state = TlsUninit;
    }
    if (tls.state != TlsUninit) return nullptr;
    Global* g = G();
    if (!g || g_gate.load(std::memory_order_relaxed) == 0xFF) return nullptr;
    const bool park = wait == AttachWait::Park ||
                      (wait == AttachWait::Implicit && !g_attach_never_waits.load(std::memory_order_relaxed));
    tls.state = TlsAttaching;  // reentrant instrumentation (signal handler) during attach is dropped
    if (!park && tls_app.backoff_until != 0 && clk::monotonic_ns() < tls_app.backoff_until) {
        // Inside the backoff window: one try, no spin. The lock is released again at once (the
        // thread name is read below without it), and the attach then spins as usual.
        if (!g->mu.try_lock()) {
            tls.state = TlsUninit;
            if (count_drop) g->dropped_no_slot.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        g->mu.unlock();
    }

    char name[64];
    if (tls_pending_name[0]) {
        std::memcpy(name, tls_pending_name, sizeof name);
        name[63] = '\0';
    } else {
        os::current_thread_name(name, sizeof name);
    }
    const uint64_t tid = os::thread_id();
    if (!name[0]) std::snprintf(name, sizeof name, "thread %llu", static_cast<unsigned long long>(tid));

    if (park) {
        g->mu.lock();
    } else if (!g->mu.try_lock_until(clk::monotonic_ns() + kAppLockSpinNs)) {
        const uint64_t b = std::clamp<uint64_t>(tls_app.backoff * 2, kAppBackoffMinNs, kAppBackoffMaxNs);
        tls_app.backoff = b;
        tls_app.backoff_until = clk::monotonic_ns() + b;
        tls.state = TlsUninit;
        if (count_drop) g->dropped_no_slot.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    tls_app.backoff = 0;
    tls_app.backoff_until = 0;
    // Sampled under the lock, like t_exit: Streamer::start's rule "t_create >= hist_start_ticks_
    // means started after the history snapshot" needs it (a waiting attach may span that hold).
    const uint64_t t_now = now();
    ThreadSlot* t = nullptr;
    {
        std::lock_guard<PoolMutex> lk(g->mu, std::adopt_lock);
        uint32_t idx = kNone;
        if (g->next_unused < g->max_threads) {
            idx = g->next_unused++;
        } else if (g->exited_count > 0) {
            idx = g->exited_q[g->exited_head];
            g->exited_head = (g->exited_head + 1) % g->max_threads;
            --g->exited_count;
            bury_locked(*g, g->slots[idx]);
        }
        if (idx == kNone) {
            tls.state = TlsNoSlot;
            tls.noslot_epoch = g->slot_epoch.load(std::memory_order_relaxed);  // pool lock: no release missed
            if (count_drop) g->dropped_no_slot.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        t = &g->slots[idx];
        ++t->generation;
        const uint64_t track = make_thread_track(idx, t->generation);
        t->seq = 0;
        t->seq_floor.store(0, std::memory_order_relaxed);  // pool lock (Streamer::start reads it under it)
        t->in_write = 0;
        t->name_pending = 0;
        t->ctx_sp = 0;
        t->cur = &t->ctx;
        ctx_reset(&t->ctx, track);
        t->fiber_next = t->fiber_end = 0;
        t->fiber_slot_base = 0;
        t->exit_hook_lost.store(false, std::memory_order_relaxed);
        for (TierCov& cv : t->cov) {
            cv.discarded.store(0, std::memory_order_relaxed);
            cv.t_first.store(~0ull, std::memory_order_relaxed);
            cv.t_last.store(0, std::memory_order_relaxed);
        }
        t->t_lost.store(0, std::memory_order_relaxed);
        t->os_tid = tid;
        t->t_create.store(t_now, std::memory_order_relaxed);
        t->t_exit = 0;
        std::memcpy(t->name, name, sizeof name);
        ++t->name_version;
        t->chunk.store(kNone, std::memory_order_relaxed);
        uint32_t c = pop_free(*g);
        if (c != kNone) make_writing(*g, t, c);
        else {
            t->data = nullptr;
            t->committed = nullptr;
            t->write_off = t->cap = 0;
        }
        t->state.store(SlotState::Active, std::memory_order_relaxed);
        g->active_threads.fetch_add(1, std::memory_order_relaxed);
    }
    os::arm_thread_exit_hook(t);
    tls.slot = t;
    tls.state = TlsActive;
    return t;
}

// For recording an event (a failure to attach counts the event as lost).
SVKT_HOT_INLINE ThreadSlot* slot_or_attach() noexcept {
    ThreadSlot* t = tls.slot;
    if (t) return t;
    return attach_slow(true, AttachWait::Implicit);
}
// For everything else (fiber creation/enter, ...).
inline ThreadSlot* slot_or_attach_quiet() noexcept {
    ThreadSlot* t = tls.slot;
    if (t) return t;
    return attach_slow(false, AttachWait::Implicit);
}

// Chunk handoff (lock-free in the common case, see switch_chunk_impl). Called inside the
// reentrancy guard.
bool switch_chunk_impl(Global& g, ThreadSlot* t) noexcept;
SVKT_NOINLINE bool switch_chunk(Global& g, ThreadSlot* t) noexcept {
    if (t->exit_hook_lost.load(std::memory_order_relaxed)) {
        t->exit_hook_lost.store(false, std::memory_order_relaxed);
        os::arm_thread_exit_hook(t);  // re-register the exit notification on the current fiber
    }
    if (t->name_pending && g.mu.try_lock()) {  // a deferred set_thread_name (one try, no spin)
        std::lock_guard<PoolMutex> lk(g.mu, std::adopt_lock);
        apply_name_locked(*t, tls_pending_name);
    }
    const uint64_t t0 = now();
    const bool ok = switch_chunk_impl(g, t);
    const uint64_t dt = now() - t0;
    g.switch_count.fetch_add(1, std::memory_order_relaxed);
    atomic_max(g.switch_max_ticks, dt);
    if (static_cast<double>(dt) * g.ns_per_tick > 100000.0) g.switch_over_100us.fetch_add(1, std::memory_order_relaxed);
    return ok;
}
// Never parks, sleeps, yields, makes a syscall or waits for another thread to be scheduled
// (DESIGN 1.3). Common case without the pool lock: close onto the closed list, pop the free stack.
// Only when the free stack is empty does the thread recycle a chunk itself, spinning at most
// kAppLockSpinNs in total for the pool lock (plus one extra budget for its copy step, see
// append_demoted) and copying at most one chunk of at most kAppDemoteMaxBytes; if that fails the
// event is dropped (accounted by the caller) and the thread backs off (R2): until
// tls_app.backoff_until it does not spin; each Try site makes exactly one try (no spin, no extra
// copy budget before the lock was obtained), so a descheduled lock holder cannot make every
// following event spin, and the drops end as soon as the holder has released the lock (a
// successful switch ends the window).
bool switch_chunk_impl(Global& g, ThreadSlot* t) noexcept {
    close_writing(g, t);
    uint32_t got = pop_free(g);
    if (g.fl.free_count.load(std::memory_order_relaxed) < g.reserve + g.headroom.load(std::memory_order_relaxed))
        wake_service(g);
    if (got == kNone) {
        const uint64_t t0 = clk::monotonic_ns();
        // Free stack empty (burst faster than the service thread): recycle one chunk ourselves.
        // Never blocks on a tier mutex (Wait::Try): if the service thread is demoting, the oldest
        // chunk of the highest tier is dropped instead.
        // R2: inside the backoff window the deadline has passed already, so every Try site makes
        // exactly one try. The copy step's extra budget (append_demoted) stays available: it is
        // only reached after this switch obtained the lock, i.e. the slow holder has released it,
        // and it keeps a demotion that is already under way from losing the rest of its chunk.
        const bool in_backoff = t0 < tls_app.backoff_until;
        tls_app.in_backoff = in_backoff;
        tls_app.deadline = in_backoff ? t0 : t0 + kAppLockSpinNs;
        tls_app.copied = false;
        tls_app.lock_failed = false;
        tls_app.extra_used = false;
        got = obtain_chunk(g, 0, Wait::Try);
        tls_app.in_backoff = false;
        if (!in_backoff || got != kNone) g.switch_self_recycle.fetch_add(1, std::memory_order_relaxed);
        if (in_backoff) {
            // A miss keeps the window (no doubling: single tries are cheap); a success ends it,
            // since the holder that made the earlier spin fail is gone.
            if (got == kNone) {
                g.switch_backoff_drops.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (!tls_app.lock_failed) tls_app.backoff_until = 0;
        } else if (tls_app.lock_failed) {
            const uint64_t b = std::clamp<uint64_t>(tls_app.backoff * 2, kAppBackoffMinNs, kAppBackoffMaxNs);
            tls_app.backoff = b;
            tls_app.backoff_until = clk::monotonic_ns() + b;
        } else {
            tls_app.backoff = 0;
        }
        if (got == kNone) return false;
    }
    make_writing(g, t, got);
    return true;
}

// Every accepted record fits the u16 size of rec::Header, also after demotion adds src + track (16 bytes),
// and its wire body fits proto::kMaxRecordBody (the encoder adds at most 4 bytes per arg, 255 args, and
// 33 bytes of fixed fields and counts).
static_assert(kMaxPayloadBytes + rec::kHeaderSize + 16 + 24 <= rec::kMaxRecordSize);
static_assert(kMaxPayloadBytes + 4 * 255 + 33 <= proto::kMaxRecordBody);

// Chunk switch for emit() (cold, out of line), and the oversized payloads emit_w() sends here. Returns
// false if the record is lost (the reentrancy guard is then already released).
SVKT_NOINLINE bool emit_new_chunk(ThreadSlot* t, uint32_t size, uint32_t pl_len) noexcept {
    Global* g = G();
    if (!g || size > g->chunk_size || pl_len > kMaxPayloadBytes || !switch_chunk(*g, t)) {
        ++t->seq;  // the lost record consumes a sequence number (visible as a gap)
        bump(t->n_dropped_no_chunk);
        if (void (*hook)(uint64_t, uint64_t, int) = g_loss_test_hook.load(std::memory_order_acquire))
            hook(t->ctx.track.load(std::memory_order_relaxed), t->seq, 0);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        t->in_write = 0;
        return false;
    }
    return true;
}

static_assert(offsetof(rec::Header, size) == 0 && offsetof(rec::Header, kind) == 2 &&
                  offsetof(rec::Header, seq_hi) == 3 && offsetof(rec::Header, flags) == 4 &&
                  offsetof(rec::Header, depth) == 6 && offsetof(rec::Header, seq_lo) == 8 &&
                  offsetof(rec::Header, loc) == 12,
              "emit_w() writes rec::Header as two little-endian words");

// Appends one record to the calling thread's current chunk (lock-free unless a chunk switch
// is needed). track = 0 means "the thread's own track" (field omitted). The body (body_len bytes:
// 8, 16 or 24) is passed as the words b0..b2, so it stays in registers.
SVKT_HOT_INLINE bool emit_w(ThreadSlot* t, proto::Rec kind, uint8_t level, uint16_t wflags, uint16_t depth,
                            uint32_t loc, uint64_t track, uint64_t b0, uint64_t b1, uint64_t b2, uint32_t body_len,
                            const uint8_t* pl, uint32_t pl_len) noexcept {
    if (t->in_write) [[unlikely]] {
        bump(t->n_dropped_reentrant);
        return false;
    }
    t->in_write = 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const uint32_t raw = rec::kHeaderSize + (track ? 8u : 0u) + body_len + pl_len;
    const uint32_t size = rec::align8(raw);
    uint32_t off = t->write_off;
    // pl_len is checked here, not only in emit_new_chunk(): with a chunk larger than 64 KiB an oversized
    // record can fit the room left and would never get there. Testing pl_len (folded away where it is a
    // constant) rather than size also covers a wrap of raw. emit_new_chunk() drops it before switching.
    if (off + size > t->cap || pl_len > kMaxPayloadBytes) [[unlikely]] {
        if (!emit_new_chunk(t, size, pl_len)) return false;
        off = 0;
    }
    uint8_t* d = t->data + off;
    // Zero the last 8 bytes first: the padding (< 8 bytes) then stays zero (TagEnd) after the
    // content is copied over the rest, without a variable-length memset. Not needed when the
    // content covers the whole record (no payload, body a multiple of 8: folded away when inlined).
    if (raw != size || pl_len != 0) {
        const uint64_t zero = 0;
        std::memcpy(d + size - 8, &zero, 8);
    }
    const uint64_t seq = ++t->seq;
    const uint16_t hflags =
        static_cast<uint16_t>((wflags & rec::kWireFlagMask) | (static_cast<uint16_t>(level & 3) << rec::kLevelShift) |
                              (track ? rec::kHasTrack : 0));
    // rec::Header as two little-endian words (two stores instead of seven)
    const uint64_t w0 = static_cast<uint64_t>(size) | (static_cast<uint64_t>(kind) << 16) |
                        (((seq >> 32) & 0xFF) << 24) | (static_cast<uint64_t>(hflags) << 32) |
                        (static_cast<uint64_t>(depth) << 48);
    const uint64_t w1 = (seq & 0xFFFFFFFFull) | (static_cast<uint64_t>(loc) << 32);
    std::memcpy(d, &w0, 8);
    std::memcpy(d + 8, &w1, 8);
    uint32_t o = rec::kHeaderSize;
    if (track) {
        std::memcpy(d + o, &track, 8);
        o += 8;
    }
    std::memcpy(d + o, &b0, 8);
    if (body_len > 8) std::memcpy(d + o + 8, &b1, 8);
    if (body_len > 16) std::memcpy(d + o + 16, &b2, 8);
    o += body_len;
    if (pl_len) std::memcpy(d + o, pl, pl_len);
    t->write_off = off + size;
    t->last_rec_off = off;
    t->chunk_levels = static_cast<uint8_t>(t->chunk_levels | (1u << (level & 3)));
    ++t->chunk_nrec;
    t->committed->store(off + size, std::memory_order_release);
    bump(t->n_written);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    t->in_write = 0;
    return true;
}

// emit_w() with the body in memory (body_len: 8, 16 or 24).
SVKT_HOT_INLINE bool emit(ThreadSlot* t, proto::Rec kind, uint8_t level, uint16_t wflags, uint16_t depth, uint32_t loc,
                          uint64_t track, const void* body, uint32_t body_len, const uint8_t* pl,
                          uint32_t pl_len) noexcept {
    uint64_t w[3] = {0, 0, 0};
    std::memcpy(w, body, body_len);
    return emit_w(t, kind, level, wflags, depth, loc, track, w[0], w[1], w[2], body_len, pl, pl_len);
}

SVKT_NOINLINE uint32_t loc_id_slow(const SourceLoc& loc) noexcept {
    uint32_t id;
    // register under the loc-table mutex (double-checked)
    Global* g = G();
    if (!g) return 0;
    // A recording signal handler that interrupted this thread's own registration: the mutex is not
    // recursive. Not cached in loc.id, so a later ordinary use registers the site.
    if (tl_loc_reg) return g->reentrant_loc;
    LocTableLock lk(g->locs);
    id = loc.id.load(std::memory_order_relaxed);
    if (id) return id;
    if (void (*hook)() = g_loc_reg_test_hook.load(std::memory_order_acquire)) hook();
    id =
        register_loc_nolock(*g, loc.name, loc.function, loc.file, loc.line, loc.color, static_cast<uint8_t>(loc.level));
    loc.id.store(id, std::memory_order_release);
    return id;
}

SVKT_HOT_INLINE uint32_t loc_id(const SourceLoc& loc) noexcept {
    const uint32_t id = loc.id.load(std::memory_order_acquire);
    if (id) [[likely]]
        return id;
    return loc_id_slow(loc);
}

inline bool level_on(uint8_t level) noexcept { return level >= g_gate.load(std::memory_order_relaxed); }

// Track field for non-zone events: the current context's track if it is not the thread's own. A
// record in an entered fiber also notes its level in the fiber's levels_seen (FiberEnd level).
SVKT_HOT_INLINE uint64_t cur_track_field(ThreadSlot* t, uint8_t level) noexcept {
    Context* c = t->cur;
    if (c == &t->ctx) return 0;
    fiber_saw(c, level);
    return c->track.load(std::memory_order_relaxed);
}

inline uint16_t clamp_depth(uint32_t d) noexcept {
    return d >= 0xFFFEu ? static_cast<uint16_t>(0xFFFE) : static_cast<uint16_t>(d);
}

SVKT_HOT_INLINE void begin_on(ZoneState& z, Context* c, uint32_t id, uint8_t level, uint8_t mode) noexcept {
    const uint32_t d = open_pop_xended(c, c->depth.load(std::memory_order_relaxed));
    const uint64_t ts = now();
    open_push(c, d, id, level, ts);
    z.ctx = c;
    z.track = c->track.load(std::memory_order_relaxed);
    z.t_begin = ts;
    z.loc = id;
    z.depth = clamp_depth(d);
    z.level = level;
    z.mode = mode;
}

SVKT_HOT_INLINE void end_common(ZoneState& z, const uint8_t* pl, uint32_t pl_len, uint16_t pl_flags) noexcept {
    const uint64_t t1 = now();
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    Context* c = z.ctx;
    uint16_t flags = pl_flags;
    uint64_t track_field;
    const bool same_track = c->track.load(std::memory_order_relaxed) == z.track;
    if (z.mode == 1) {
        // explicit fiber zone: always mutates the fiber's context
        if (same_track) c->depth.store(z.depth, std::memory_order_relaxed);
        track_field = z.track;
    } else if (c == &t->ctx && same_track) {
        c->depth.store(z.depth, std::memory_order_relaxed);  // assignment: non-LIFO ends self-heal
        track_field = 0;
    } else if (c->kind == CtxKind::Fiber && same_track && c->owner.load(std::memory_order_relaxed) == t->index + 1) {
        c->depth.store(z.depth, std::memory_order_relaxed);
        // (entered fiber: fiber_enter() noted Normal already, only Important+ zones need noting)
        if (z.level >= proto::kLevelImportant) [[unlikely]]
            fiber_saw(c, z.level);
        track_field = z.track;
    } else {
        // Thread-context zone that ended elsewhere (crossed a co_await): don't touch ctx (the
        // owner may be changing it right now). Mark its open-stack entry instead (atomic, only if
        // the entry still holds this zone): readers stop reporting it as open, and the owner pops
        // it at its next zone begin or fiber entry (open_pop_xended), so later zones and fiber slices
        // are not one level deeper (and standalone flows do not bind to it).
        flags |= proto::flags::CrossContext;
        track_field = z.track;
        if (same_track && c->kind == CtxKind::Fiber) fiber_saw(c, z.level);
        if (same_track && z.depth < c->open_cap) {
            uint64_t expected = z.t_begin;
            c->open[z.depth].t_begin.compare_exchange_strong(expected, z.t_begin | kOpenXEnd,
                                                             std::memory_order_relaxed);
        }
    }
    emit_w(t, proto::Rec::Zone, z.level, flags, z.depth, z.loc, track_field, z.t_begin, t1, 0, 16, pl, pl_len);
}

}  // namespace

ThreadSlot* current_slot() noexcept {
    ThreadSlot* t = tls.slot;
    return t ? t : attach_slow(false, AttachWait::Park);  // explicit (tests, tools), like register_thread
}

// ---------------------------------------------------------------------------------------
// Hot-path entry points
// ---------------------------------------------------------------------------------------
void zone_begin(ZoneState& z, const SourceLoc& loc) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) {
        z.ctx = nullptr;
        return;
    }
    ThreadSlot* t = slot_or_attach();
    if (!t) {
        z.ctx = nullptr;
        return;
    }
    begin_on(z, t->cur, loc_id(loc), level, 0);
}

void zone_begin_fiber(ZoneState& z, const SourceLoc& loc, Fiber& fiber) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    Context* c = fiber.context();
    if (!c || !level_on(level)) {
        z.ctx = nullptr;
        return;
    }
    // Noted at the begin (not in end_common): a zone that ends after its fiber's entry was reused
    // never marks the new fiber.
    fiber_saw(c, level);
    begin_on(z, c, loc_id(loc), level, 1);
}

void zone_end(ZoneState& z) noexcept { end_common(z, nullptr, 0, 0); }

void zone_end_payload(ZoneState& z, const Payload& p) noexcept { end_common(z, p.buf, p.len, p.flags); }

namespace {
// sev_flags: severity bits (0 for Info; instant() passes the constant, so it costs nothing there).
SVKT_HOT_INLINE void instant_impl(const SourceLoc& loc, const Payload* p, uint16_t sev_flags) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    uint64_t body[1] = {now()};
    emit(t, proto::Rec::Instant, level, static_cast<uint16_t>((p ? p->flags : 0) | sev_flags),
         clamp_depth(t->cur->depth.load(std::memory_order_relaxed)), id, cur_track_field(t, level), body, 8,
         p ? p->buf : nullptr, p ? p->len : 0);
}
}  // namespace

void instant(const SourceLoc& loc, const Payload* p) noexcept { instant_impl(loc, p, 0); }

void instant_sev(const SourceLoc& loc, ::svkt::Severity sev, const Payload* p) noexcept {
    instant_impl(loc, p, severity_flags(sev));
}

// The macros' zones and instants (svkt.hpp, detail::ZoneN / InstantHead): payloads of any size (up to a
// record), sized at compile time from the chained calls; pl_flags carries TRUNCATED
// and the severity bits.
void zone_end_x(ZoneState& z, const uint8_t* pl, uint32_t pl_len, uint16_t pl_flags) noexcept {
    end_common(z, pl, pl_len, pl_flags);
}

void instant_x(const SourceLoc& loc, const uint8_t* pl, uint32_t pl_len, uint16_t flags) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    uint64_t body[1] = {now()};
    emit(t, proto::Rec::Instant, level, flags, clamp_depth(t->cur->depth.load(std::memory_order_relaxed)), id,
         cur_track_field(t, level), body, 8, pl, pl_len);
}

void counter(const SourceLoc& loc, double value, std::string_view runtime_name) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    Payload p;
    if (!runtime_name.empty()) pl_name(p, runtime_name);
    uint8_t body[16];
    const uint64_t ts = now();
    std::memcpy(body, &ts, 8);
    std::memcpy(body + 8, &value, 8);
    emit(t, proto::Rec::Counter, level, p.flags, 0, id, cur_track_field(t, level), body, 16, p.buf, p.len);
}

namespace {
void message_impl(const SourceLoc& loc, std::string_view text, bool truncated, uint16_t sev_flags) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    size_t n = proto::Writer::utf8_truncate_len(text, kMaxMessageBytes);
    if (n < text.size()) truncated = true;
    uint8_t pl[3 + kMaxMessageBytes];
    pl[0] = rec::TagText;
    const uint16_t n16 = static_cast<uint16_t>(n);
    std::memcpy(pl + 1, &n16, 2);
    if (n) std::memcpy(pl + 3, text.data(), n);
    uint8_t body[16] = {};
    const uint64_t ts = now();
    std::memcpy(body, &ts, 8);
    const uint32_t color = loc.color;
    std::memcpy(body + 8, &color, 4);
    emit(t, proto::Rec::Message, level, static_cast<uint16_t>((truncated ? proto::flags::Truncated : 0) | sev_flags),
         clamp_depth(t->cur->depth.load(std::memory_order_relaxed)), id, cur_track_field(t, level), body, 16, pl,
         static_cast<uint32_t>(3 + n));
}

// Formats into a stack buffer of kMaxMessageBytes and records the message (the level was checked).
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 0)))
#endif
void vmessage_impl(const SourceLoc& loc, uint16_t sev_flags, const char* fmt, va_list ap) noexcept {
    char buf[kMaxMessageBytes + 1];
    if (!fmt) fmt = "";  // a null format records an empty message
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    if (n < 0) return;
    bool truncated = static_cast<size_t>(n) > kMaxMessageBytes;
    size_t len = truncated ? kMaxMessageBytes : static_cast<size_t>(n);
    // vsnprintf may have cut a UTF-8 sequence: trim to a code-point boundary
    std::string_view sv(buf, len);
    if (truncated) {
        size_t l = len;
        while (l > 0 && (static_cast<uint8_t>(buf[l - 1]) & 0xC0) == 0x80) --l;
        if (l > 0 && static_cast<uint8_t>(buf[l - 1]) >= 0xC0) {
            // lead byte at l-1: check whether its sequence is complete
            uint8_t lead = static_cast<uint8_t>(buf[l - 1]);
            size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
            if (len - (l - 1) < need) len = l - 1;
        }
        sv = std::string_view(buf, len);
    }
    message_impl(loc, sv, truncated, sev_flags);
}
}  // namespace

void message(const SourceLoc& loc, std::string_view text) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    message_impl(loc, text, false, 0);
}

void message_sev(const SourceLoc& loc, ::svkt::Severity sev, std::string_view text) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    message_impl(loc, text, false, severity_flags(sev));
}

void messagef(const SourceLoc& loc, const char* fmt, ...) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    va_list ap;
    va_start(ap, fmt);
    vmessage_impl(loc, 0, fmt, ap);
    va_end(ap);
}

void messagef_sev(const SourceLoc& loc, ::svkt::Severity sev, const char* fmt, ...) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    va_list ap;
    va_start(ap, fmt);
    vmessage_impl(loc, severity_flags(sev), fmt, ap);
    va_end(ap);
}

void frame(const SourceLoc& loc) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    uint64_t body[1] = {now()};
    emit(t, proto::Rec::Frame, level, 0, 0, id, cur_track_field(t, level), body, 8, nullptr, 0);
}

void flow(const SourceLoc& loc, uint8_t phase, uint64_t flow_id) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level) || flow_id == 0 || phase < 1 || phase > 3) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    // bound to the innermost zone of the current context (exact depth when one is open; zones on
    // top of the stack that ended in another context are not open any more)
    const uint32_t d = open_pop_xended(t->cur, t->cur->depth.load(std::memory_order_relaxed));
    const uint16_t depth = d > 0 ? clamp_depth(d - 1) : proto::kFlowDepthInnermost;
    uint8_t body[24] = {};
    const uint64_t ts = now();
    std::memcpy(body, &ts, 8);
    std::memcpy(body + 8, &flow_id, 8);
    body[16] = phase;
    emit(t, proto::Rec::Flow, level, 0, depth, id, cur_track_field(t, level), body, 24, nullptr, 0);
}

// Payload builders are inline in svkt.hpp; their constants must match the record format.
static_assert(kPlTagName == rec::TagName && kPlTagFlow == rec::TagFlow && kPlTagArg == rec::TagArg);
static_assert(kPlArgI64 == static_cast<uint8_t>(proto::ArgType::I64) &&
              kPlArgU64 == static_cast<uint8_t>(proto::ArgType::U64) &&
              kPlArgF64 == static_cast<uint8_t>(proto::ArgType::F64) &&
              kPlArgBool == static_cast<uint8_t>(proto::ArgType::Bool) &&
              kPlArgStr == static_cast<uint8_t>(proto::ArgType::StrInline));
static_assert(kPlTruncated == proto::flags::Truncated);
static_assert(kPlSeverityShift == proto::flags::SeverityShift && kPlSeverityMask == proto::flags::SeverityMask);
static_assert(static_cast<uint8_t>(::svkt::Severity::Info) == static_cast<uint8_t>(proto::Severity::Info) &&
              static_cast<uint8_t>(::svkt::Severity::Warning) == static_cast<uint8_t>(proto::Severity::Warning) &&
              static_cast<uint8_t>(::svkt::Severity::Error) == static_cast<uint8_t>(proto::Severity::Error));
static_assert(severity_flags(::svkt::Severity::Error) == proto::severity_to_flags(proto::Severity::Error) &&
              severity_flags(static_cast<::svkt::Severity>(7)) == proto::severity_to_flags(proto::Severity::Error));
// Severity bits are wire flags: emit_w() and demotion keep them in the record header.
static_assert((proto::flags::SeverityMask & ~rec::kWireFlagMask) == 0);

// ---------------------------------------------------------------------------------------
// Fibers
// ---------------------------------------------------------------------------------------
static_assert(sizeof(UntrackedCtx) == 64, "an untracked fiber's context is one cache line");

SVKT_NOINLINE void fiber_saw_slow(Context* c, uint8_t bit) noexcept {
    c->levels_seen.fetch_or(bit, std::memory_order_relaxed);
}

namespace {
void fiber_meta_begin(FiberEntry& e) noexcept {
    e.meta_seq.store(e.meta_seq.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
}
void fiber_meta_end(FiberEntry& e) noexcept {
    e.meta_seq.store(e.meta_seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}
void fiber_store_name(FiberEntry& e, std::string_view name) noexcept {
    char buf[48] = {};
    size_t n = proto::Writer::utf8_truncate_len(name, 47);
    if (n) std::memcpy(buf, name.data(), n);
    for (int i = 0; i < 6; ++i) {
        uint64_t w;
        std::memcpy(&w, buf + i * 8, 8);
        e.name_words[i].store(w, std::memory_order_relaxed);
    }
}
void fiber_load_name(const FiberEntry& e, char (&out)[49]) noexcept {
    for (int w = 0; w < 6; ++w) {
        const uint64_t v = e.name_words[w].load(std::memory_order_relaxed);
        std::memcpy(out + w * 8, &v, 8);
    }
    out[48] = '\0';
}
}  // namespace

FiberRead read_fiber_entry(Global& g, uint32_t idx, FiberMetaRead& out, bool may_yield) noexcept {
    const FiberEntry& e = g.fibers[idx];
    const std::atomic<uint32_t>& state = g.fiber_state[idx];
    // may_yield: 64 attempts yielding while a write is in progress, then 8 more 100 us apart (a writer
    // preempted inside its write section, e.g. ~Fiber on an oversubscribed machine).
    const int attempts = may_yield ? 72 : 4;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        const uint32_t st = state.load(std::memory_order_acquire);
        if (st != FiberAlive && st != FiberEnded) return FiberRead::Absent;
        const uint32_t s1 = e.meta_seq.load(std::memory_order_acquire);
        if (s1 & 1u) {
            if (may_yield) {
                if (attempt < 64) std::this_thread::yield();
                else std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            continue;
        }
        out.track = e.track.load(std::memory_order_relaxed);
        out.parent = e.parent.load(std::memory_order_relaxed);
        out.t_create = e.t_create.load(std::memory_order_relaxed);
        out.t_end = e.t_end.load(std::memory_order_relaxed);
        fiber_load_name(e, out.name);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (e.meta_seq.load(std::memory_order_relaxed) != s1 || state.load(std::memory_order_relaxed) != st) continue;
        out.alive = st == FiberAlive && out.t_end == 0;
        out.busy = false;
        return FiberRead::Ok;
    }
    // Never validated. Alive (acquire, pairs with the release store of Alive after the claim): the
    // track was written while Claiming and stays until the entry is Ended and claimed again, which
    // the second state load rules out.
    if (state.load(std::memory_order_acquire) == FiberAlive) {
        const uint64_t track = e.track.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (state.load(std::memory_order_relaxed) == FiberAlive) {
            out = FiberMetaRead{};
            out.track = track;
            out.alive = true;
            out.busy = true;
            return FiberRead::Busy;
        }
    }
    return FiberRead::Absent;
}

// FiberEnd record (record.hpp, DESIGN 1.8): one per fiber with records, written into the destroying
// thread's current chunk at the highest level recorded on the fiber, so it is demoted with the fiber's
// records and outlives them in every tier (it is newer than every record of the fiber that this
// thread wrote). Never encoded as a wire record. No allocation; the payload is built on the stack.
void emit_fiber_end(Global& g, Context* c, uint32_t entry, uint64_t track, uint64_t t_end) noexcept {
    const uint8_t seen = c->levels_seen.load(std::memory_order_relaxed);
    // inactive, fork child, after shutdown() / at_exit_handler: nothing is recorded
    if (!seen || g_gate.load(std::memory_order_relaxed) == 0xFF) return;
    // (may attach a slot for a thread that only destroys fibers, like Fiber::create; never parks,
    // whatever g_attach_never_waits says: DESIGN 1.8 invariant 3)
    ThreadSlot* t = tls.slot;
    if (!t) t = attach_slow(false, AttachWait::NoPark);
    if (!t) {
        g.fiber_meta_lost.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint8_t level = (seen & 8u) ? 3 : (seen & 4u) ? 2 : (seen & 2u) ? 1 : 0;
    uint64_t parent = 0, t_create = 0;
    char name[49] = {};
    if (entry != kNone && entry < g.max_fibers) {
        // The destroying thread owns the Fiber: nobody else writes its metadata (set_name from
        // another thread meanwhile is a usage error: then the words are read as they are, and the
        // name is cut at a UTF-8 boundary below).
        FiberMetaRead m;
        if (read_fiber_entry(g, entry, m, false) == FiberRead::Ok && m.track == track) {
            parent = m.parent;
            t_create = m.t_create;
            std::memcpy(name, m.name, sizeof name);
        } else {
            const FiberEntry& e = g.fibers[entry];
            parent = e.parent.load(std::memory_order_relaxed);
            t_create = e.t_create.load(std::memory_order_relaxed);
            fiber_load_name(e, name);
        }
    }
    const size_t n = proto::Writer::utf8_truncate_len(std::string_view(name, std::strlen(name)), 47);
    // payload: u64 t_create (the 4th body word), then the NAME TLV
    uint8_t pl[8 + 3 + 47];
    std::memcpy(pl, &t_create, 8);
    pl[8] = rec::TagName;
    const uint16_t n16 = static_cast<uint16_t>(n);
    std::memcpy(pl + 9, &n16, 2);
    if (n) std::memcpy(pl + 11, name, n);  // NOLINT(bugprone-not-null-terminated-result): TLV, length above
    const uint64_t body[3] = {t_end, track, parent};
    if (!emit(t, static_cast<proto::Rec>(rec::kRecFiberEnd), level, 0, 0, 0, 0, body, 24, pl,
              static_cast<uint32_t>(11 + n)))
        g.fiber_meta_lost.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace svkt::detail

namespace svkt {
using detail::G;
using namespace detail;

Fiber::Fiber(std::string_view name) noexcept { create(name, 0, FiberKind::Fiber); }
Fiber::Fiber(std::string_view name, uint64_t parent_track) noexcept { create(name, parent_track, FiberKind::Fiber); }
Fiber::Fiber(std::string_view name, uint64_t parent_track, FiberKind kind) noexcept {
    create(name, parent_track, kind);
}

// Table claim (DESIGN 1.8): next-fit. Each 64-id block of a thread starts at the global cursor
// (advanced by 64 per block), the n-th id of the block at cursor + n, so entries are reused in about
// creation order and an ended entry keeps its metadata for about max_fibers / creation rate. At most
// kFiberClaimScan consecutive states are scanned (dense array: 16 per cache line), and none when
// every entry is alive: bounded work on the creating thread. Without a free entry the fiber is
// untracked (track slot kFiberNoSlot, a side-pool context without open-zone tracking), or inert when
// the side pool is full too.
void Fiber::create(std::string_view name, uint64_t parent_track, FiberKind kind) noexcept {
    Global* g = G();
    if (!g || g_gate.load(std::memory_order_relaxed) == 0xFF) return;  // inert
    ThreadSlot* t = detail::slot_or_attach_quiet();
    const uint32_t n = g->max_fibers;
    uint64_t id;
    uint64_t start;
    if (t) {
        if (t->fiber_next == t->fiber_end) {
            uint64_t b = g->next_fiber_block.fetch_add(64, std::memory_order_relaxed);
            t->fiber_next = b;
            t->fiber_end = b + 64;
            t->fiber_slot_base = static_cast<uint32_t>(g->fiber_cursor.fetch_add(64, std::memory_order_relaxed) % n);
        }
        start = t->fiber_slot_base + (64 - (t->fiber_end - t->fiber_next));
        id = t->fiber_next++;
    } else {
        id = g->next_fiber_block.fetch_add(1, std::memory_order_relaxed);
        start = g->fiber_cursor.fetch_add(1, std::memory_order_relaxed);
    }
    if (start >= n) start %= n;
    const uint64_t id_bits =
        kFiberTrackBit | (kind == FiberKind::Async ? kFiberAsyncBit : 0) | ((id & kFiberIdMask) << kFiberSlotBits);
    if (!parent_track && t) parent_track = t->cur->track.load(std::memory_order_relaxed);
    const uint64_t t_create = now();

    if (g->alive_fibers.load(std::memory_order_relaxed) < n) {
        const uint32_t scan = std::min(n, kFiberClaimScan);
        uint32_t idx = static_cast<uint32_t>(start);
        for (uint32_t i = 0; i < scan; ++i, idx = idx + 1 == n ? 0 : idx + 1) {
            std::atomic<uint32_t>& state = g->fiber_state[idx];
            uint32_t st = state.load(std::memory_order_relaxed);
            if (st != FiberFree && st != FiberEnded) continue;
            if (!state.compare_exchange_strong(st, FiberClaiming, std::memory_order_acq_rel)) continue;
            track_ = id_bits | idx;
            FiberEntry& e = g->fibers[idx];
            fiber_meta_begin(e);
            e.track.store(track_, std::memory_order_relaxed);
            e.parent.store(parent_track, std::memory_order_relaxed);
            e.t_create.store(t_create, std::memory_order_relaxed);
            e.t_end.store(0, std::memory_order_relaxed);
            fiber_store_name(e, name);
            ctx_reset(&e.ctx, track_);
            fiber_meta_end(e);
            state.store(FiberAlive, std::memory_order_release);
            ctx_ = &e.ctx;
            entry_ = idx;
            g->alive_fibers.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    // No free entry: a context of the untracked side pool (no open-zone tracking, fallback name while
    // alive), claimed like a table entry (next-fit, bounded scan, O(1) fail when every one is in use).
    // Never memory inside this object: zones and context-stack frames may outlive it (UntrackedCtx).
    const uint32_t cap = g->untracked_cap;
    if (g->untracked_fibers.load(std::memory_order_relaxed) < cap) {
        const uint32_t scan = std::min(cap, kFiberClaimScan);
        uint32_t idx = static_cast<uint32_t>(g->untracked_cursor.fetch_add(1, std::memory_order_relaxed) % cap);
        for (uint32_t i = 0; i < scan; ++i, idx = idx + 1 == cap ? 0 : idx + 1) {
            std::atomic<uint32_t>& state = g->untracked_state[idx];
            uint32_t st = state.load(std::memory_order_relaxed);
            if (st != FiberFree) continue;
            if (!state.compare_exchange_strong(st, FiberClaiming, std::memory_order_acq_rel)) continue;
            track_ = id_bits | kFiberNoSlot;
            Context* c = &g->untracked[idx].ctx;
            ctx_reset(c, track_);  // (a stale zone of its previous fiber compares the track)
            state.store(FiberAlive, std::memory_order_release);
            ctx_ = c;
            g->untracked_fibers.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    // Table and side pool full: inert (track 0, no context; FiberScope does not enter, fiber zones are
    // dropped, as before init()).
    g->fibers_inert.fetch_add(1, std::memory_order_relaxed);
}

Fiber::~Fiber() {
    if (!ctx_) return;
    // G() is null once the library state was released (Windows DLL: release_global() at unload or
    // process exit). ctx_ may then point into the freed fiber table: a Fiber destroyed after that
    // (e.g. a static container of fibers destroyed after the library's atexit handler) touches
    // nothing. (The thread that released it no longer holds a slot either.)
    Global* g = G();
    if (!g) {
        ctx_ = nullptr;
        return;
    }
    detail::fiber_destroyed(ctx_);  // (may record the final FiberSlice)
    const uint64_t t_end = now();
    // Before the entry is marked Ended: a save that does not find the record yet still finds the
    // entry (alive, or Ended with this t_end).
    detail::emit_fiber_end(*g, ctx_, entry_, track_, t_end);
    if (entry_ != 0xFFFFFFFFu) {
        FiberEntry& e = g->fibers[entry_];
        fiber_meta_begin(e);
        e.t_end.store(t_end, std::memory_order_relaxed);
        fiber_meta_end(e);
        g->fiber_state[entry_].store(FiberEnded, std::memory_order_release);
        g->alive_fibers.fetch_sub(1, std::memory_order_relaxed);
    } else {
        // A context of the untracked side pool: free for reuse (after the FiberEnd above read it).
        const size_t idx = static_cast<size_t>(reinterpret_cast<UntrackedCtx*>(ctx_) - g->untracked);
        if (idx < g->untracked_cap) g->untracked_state[idx].store(FiberFree, std::memory_order_release);
        g->untracked_fibers.fetch_sub(1, std::memory_order_relaxed);
    }
    ctx_ = nullptr;
}

void Fiber::set_name(std::string_view name) noexcept {
    Global* g = G();
    if (!ctx_ || entry_ == 0xFFFFFFFFu || !g) return;
    FiberEntry& e = g->fibers[entry_];
    fiber_meta_begin(e);
    fiber_store_name(e, name);
    fiber_meta_end(e);
}

}  // namespace svkt

namespace svkt::detail {

bool fiber_enter(Fiber& fiber) noexcept {
    Context* c = fiber.context();
    if (!c || g_gate.load(std::memory_order_relaxed) == 0xFF) return false;
    ThreadSlot* t = slot_or_attach_quiet();
    if (!t || t->ctx_sp >= kCtxStackDepth) return false;
    uint32_t expected = 0;
    if (!c->owner.compare_exchange_strong(expected, t->index + 1, std::memory_order_acq_rel)) return false;
    // Its FiberSlice (Normal) and every record in it up to Normal reference the fiber: its FiberEnd
    // record is at least Normal.
    fiber_saw(c, proto::kLevelNormal);
    // The slice is recorded on the thread's own track at the thread's current depth; the
    // thread depth counter is incremented while inside (loc 0 marks the slice in the open stack).
    Context* tc = &t->ctx;
    // (zones of the thread that ended in another context are popped first, like at a zone begin)
    const uint32_t d = open_pop_xended(tc, tc->depth.load(std::memory_order_relaxed));
    const uint64_t ts = now();
    open_push(tc, d, 0, 0, ts);
    ThreadSlot::CtxFrame& f = t->ctx_stack[t->ctx_sp++];
    f.prev = t->cur;
    f.fiber = c;
    f.fiber_track = c->track.load(std::memory_order_relaxed);
    f.t_enter = ts;
    f.depth = d;
    t->cur = c;
    return true;
}

// Context-stack frames whose fiber was destroyed while entered on this thread below the innermost
// frame are "zombies" (fiber == nullptr, ownership already released). They are popped together
// with the frame above them, so the slices still nest and the thread never returns to a dead
// context.
void fiber_leave() noexcept {
    ThreadSlot* t = tls.slot;
    if (!t || t->ctx_sp == 0) return;
    const uint64_t t_leave = now();
    const uint32_t top = t->ctx_sp - 1;
    const ThreadSlot::CtxFrame f = t->ctx_stack[top];
    uint32_t base = top;
    while (base > 0 && t->ctx_stack[base - 1].fiber == nullptr) --base;
    ThreadSlot::CtxFrame zombies[kCtxStackDepth];
    const uint32_t nz = top - base;
    for (uint32_t i = 0; i < nz; ++i) zombies[i] = t->ctx_stack[base + i];
    t->ctx_sp = base;
    const ThreadSlot::CtxFrame& outer = nz ? zombies[0] : f;
    t->cur = outer.prev;
    t->ctx.depth.store(outer.depth, std::memory_order_relaxed);
    uint64_t body[3] = {f.t_enter, t_leave, f.fiber_track};
    emit(t, proto::Rec::FiberSlice, proto::kLevelNormal, 0, clamp_depth(f.depth), 0, 0, body, 24, nullptr, 0);
    f.fiber->owner.store(0, std::memory_order_release);  // only after recording (leave protocol)
    for (uint32_t i = nz; i-- > 0;) {
        uint64_t zb[3] = {zombies[i].t_enter, t_leave, zombies[i].fiber_track};
        emit(t, proto::Rec::FiberSlice, proto::kLevelNormal, 0, clamp_depth(zombies[i].depth), 0, 0, zb, 24, nullptr,
             0);
    }
}

// The leave of FiberScope and TracedPromise: by identity, not by position. Frames above the fiber's
// own were left behind by fibers that can no longer leave themselves (a coroutine whose exception
// escaped through a rethrowing unhandled_exception() stays entered until its frame is destroyed):
// they are left first, each with its slice (nested in this one) and its ownership released, so the
// thread never keeps running in them and this fiber's frame is really popped (its owner released).
// No live frame of the fiber: nothing to do. A Fiber destroyed while entered (inside its scope) was
// already left by ~Fiber (fiber_destroyed: an ordinary leave, or a zombie popped with the frame above
// it), and the frames then belong to enclosing fibers that must stay entered. Compared by track (a
// table Context is reused by later fibers); zombie frames (fiber == nullptr) never match.
void fiber_leave_to(uint64_t fiber_track) noexcept {
    ThreadSlot* t = tls.slot;
    if (!t) return;
    uint32_t i = t->ctx_sp;
    while (i > 0 && (t->ctx_stack[i - 1].fiber == nullptr || t->ctx_stack[i - 1].fiber_track != fiber_track)) --i;
    if (i == 0) return;
    // Bounded (at most kCtxStackDepth frames): each fiber_leave() pops the top frame (and zombies
    // directly below it), until the fiber's own frame at i - 1 is gone too.
    while (t->ctx_sp >= i) fiber_leave();
}

void fiber_destroyed(Context* c) noexcept {
    if (c->owner.load(std::memory_order_acquire) == 0) return;
    ThreadSlot* t = tls.slot;
    if (!t || c->owner.load(std::memory_order_relaxed) != t->index + 1) return;  // not entered on this thread
    for (uint32_t i = t->ctx_sp; i-- > 0;) {
        ThreadSlot::CtxFrame& f = t->ctx_stack[i];
        if (f.fiber != c) continue;
        if (i + 1 == t->ctx_sp) {
            fiber_leave();  // innermost: an ordinary leave (slice recorded, previous context restored)
            return;
        }
        // Entered below other fibers: becomes a zombie frame (see fiber_leave). The frame above
        // returns to this frame's previous context instead of the dead one.
        t->ctx_stack[i + 1].prev = f.prev;
        f.fiber = nullptr;
        c->owner.store(0, std::memory_order_release);
        return;
    }
}

uint64_t current_track() noexcept {
    ThreadSlot* t = tls.slot;
    return t ? t->cur->track.load(std::memory_order_relaxed) : 0;
}

// ---------------------------------------------------------------------------------------
// Open zones (seqlock reader)
// ---------------------------------------------------------------------------------------
bool read_open_zones(const Context* c, std::vector<OpenZoneInfo>& out) {
    if (!c->open_cap) return true;
    // Copied into a local buffer inside the read window (no allocation there), appended after
    // validation. Entry i (depth i) is validated by its own version: a zone open during the whole
    // read keeps its entry unchanged and is always reported, however busy the inner levels are.
    // An entry being written or rewritten during the read means the stack dropped to that depth
    // meanwhile: the entries from there on are newer than the read, so the read ends there.
    OpenZoneInfo buf[kOpenStackDepth];
    for (int attempt = 0; attempt < 32; ++attempt) {
        const uint32_t s1 = c->seq.load(std::memory_order_acquire);
        if (s1 & 1u) {
            std::this_thread::yield();
            continue;
        }
        const uint32_t d = c->depth.load(std::memory_order_relaxed);
        const uint64_t track = c->track.load(std::memory_order_relaxed);
        const uint32_t n = std::min(std::min(d, c->open_cap), kOpenStackDepth);
        uint32_t m = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const OpenEntry& e = c->open[i];
            const uint64_t ll = e.loc_level.load(std::memory_order_acquire);
            if ((ll >> kOpenVerShift) & 1u) break;
            const uint64_t tb = e.t_begin.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (e.loc_level.load(std::memory_order_relaxed) != ll) break;
            const uint32_t loc = static_cast<uint32_t>(ll & 0xFFFFFFFFu);
            if (loc == 0 || (tb & kOpenXEnd)) continue;  // fiber slice marker / ended in another context
            buf[m++] = OpenZoneInfo{track, tb, loc, static_cast<uint16_t>(i), static_cast<uint8_t>((ll >> 32) & 3)};
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (c->seq.load(std::memory_order_relaxed) != s1) continue;  // reset for a new owner meanwhile
        out.insert(out.end(), buf, buf + m);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------
// Source locations
// ---------------------------------------------------------------------------------------
namespace {
const char* arena_copy(LocTable& t, const char* s) noexcept {
    if (!s) s = "";
    size_t n = std::strlen(s);
    if (n > proto::kMaxTextBytes) n = proto::Writer::utf8_truncate_len(std::string_view(s, n), proto::kMaxTextBytes);
    if (t.arena_used + n + 1 > t.arena_cap) return nullptr;
    char* d = t.arena + t.arena_used;
    std::memcpy(d, s, n);
    d[n] = '\0';
    t.arena_used += n + 1;
    return d;
}
}  // namespace

// Caller holds g.locs.mu.
uint32_t register_loc_nolock(Global& gr, const char* name, const char* function, const char* file, uint32_t line,
                             uint32_t color, uint8_t level) noexcept {
    Global* g = &gr;
    LocTable& t = g->locs;
    const uint32_t n = t.count.load(std::memory_order_relaxed);
    if (n >= t.cap) return g->overflow_loc;
    const size_t saved = t.arena_used;
    LocEntry e;
    e.name = arena_copy(t, name);
    e.function = arena_copy(t, function);
    e.file = arena_copy(t, file);
    if (!e.name || !e.function || !e.file) {
        t.arena_used = saved;
        return g->overflow_loc;
    }
    e.line = line;
    e.color = color & 0xFFFFFFu;
    e.level = static_cast<uint8_t>(level & 3);
    t.entries[n] = e;
    t.count.store(n + 1, std::memory_order_release);  // publish (entries are immutable afterwards)
    return n + 1;
}

uint32_t register_loc(const char* name, const char* function, const char* file, uint32_t line, uint32_t color,
                      uint8_t level) noexcept {
    Global* g = G();
    if (!g) return 0;
    if (tl_loc_reg) return g->reentrant_loc;  // from a signal handler inside a registration (loc_id_slow)
    LocTableLock lk(g->locs);
    return register_loc_nolock(*g, name, function, file, line, color, level);
}

bool get_loc(const Global& g, uint32_t id, LocEntry& out) noexcept {
    if (id == 0) return false;
    const uint32_t n = g.locs.count.load(std::memory_order_acquire);
    if (id > n) return false;
    out = g.locs.entries[id - 1];
    return true;
}

// ---------------------------------------------------------------------------------------
// Track metadata lookup (thread table, graveyard, fiber table)
// ---------------------------------------------------------------------------------------
TrackInfo lookup_track(Global& g, uint64_t track) {
    TrackInfo info;
    char buf[64];
    if (is_fiber_track(track)) {
        // O(1): the slot is part of the track id; a reused slot holds another track.
        info.kind = fiber_track_kind(track);
        const uint32_t slot = fiber_track_slot(track);
        if (slot < g.max_fibers) {
            FiberMetaRead m;
            const FiberRead r = read_fiber_entry(g, slot, m);
            if (r != FiberRead::Absent && m.track == track) {
                info.known = true;
                info.parent = m.parent;
                info.t_create = m.t_create;
                info.ended = !m.alive;
                info.t_end = m.t_end;
                info.busy = r == FiberRead::Busy;
                if (!info.busy) info.name = m.name;
            }
        }
        if (!info.known || info.busy) {
            std::snprintf(buf, sizeof buf, "fiber %llu", static_cast<unsigned long long>(fiber_track_id(track)));
            info.name = buf;
        }
        return info;
    }
    info.kind = proto::TrackKind::Thread;
    char name[64] = {};
    bool in_table = false;
    {
        // copy into locals under the lock; no allocation while holding it
        BulkLock lk(g.mu);
        const uint32_t slot = static_cast<uint32_t>(track & (kMaxThreadsLimit - 1));
        if (slot < g.max_threads && g.slots[slot].ctx.track.load(std::memory_order_relaxed) == track &&
            g.slots[slot].state.load(std::memory_order_relaxed) != SlotState::Unused) {
            const ThreadSlot& s = g.slots[slot];
            in_table = true;
            info.known = true;
            info.os_tid = s.os_tid;
            info.t_create = s.t_create.load(std::memory_order_relaxed);
            info.ended = s.state.load(std::memory_order_relaxed) == SlotState::Exited;
            info.t_end = s.t_exit;
            if (info.ended) {
                // (owner-only state, final once the slot is Exited: see bury_locked)
                info.final_known = true;
                info.final_seq = s.seq & rec::kSeqMask;
            }
            info.name_version = s.name_version;
            std::memcpy(name, s.name, sizeof name);
        }
    }
    if (!in_table) {
        // The graveyard holds 4 x max_threads entries: scan it in short batches so the pool lock
        // is never held for long (entries are only ever overwritten in place, so a batched scan
        // misses at most entries that are being replaced anyway).
        constexpr uint32_t kBatch = 256;
        for (uint32_t i = 0; !info.known;) {
            BulkLock lk(g.mu);
            if (i >= g.grave_count) break;
            for (uint32_t n = 0; n < kBatch && i < g.grave_count; ++n, ++i) {
                const GraveEntry& e = g.grave[i];
                if (e.track == track) {
                    info.known = true;
                    info.os_tid = e.os_tid;
                    info.t_create = e.t_create;
                    info.ended = true;
                    info.t_end = e.t_exit;
                    info.final_known = true;
                    info.final_seq = e.final_seq;
                    std::memcpy(name, e.name, sizeof name);
                    break;
                }
                if (g.mu.app_waiting()) {
                    ++i;
                    break;
                }
            }
        }
    }
    name[63] = 0;
    if (info.known) info.name = name;
    if (!info.known) {
        std::snprintf(buf, sizeof buf, "thread %llu", static_cast<unsigned long long>(track));
        info.name = buf;
    }
    return info;
}

// ---------------------------------------------------------------------------------------
// Service thread: background demotion / reserve refill + clock log.
// ---------------------------------------------------------------------------------------
namespace {

// Peak tracker over the last ~10 s: ten 1-second buckets of maxima.
struct DecayingMax {
    double b[10] = {};
    uint64_t sec = 0;
    void add(uint64_t now_ns, double v) noexcept {
        const uint64_t s = now_ns / 1'000'000'000ull;
        if (s != sec) {
            for (uint64_t k = sec + 1; k <= s && k <= sec + 10; ++k) b[k % 10] = 0;
            sec = s;
        }
        if (v > b[s % 10]) b[s % 10] = v;
    }
    double max() const noexcept {
        double m = 0;
        for (double x : b) m = std::max(m, x);
        return m;
    }
};

void service_main(Global* g) {
    os::set_current_thread_name("svkt-service");
    // Above the application threads it serves: a service thread preempted by busy application
    // threads stops refilling the free stack, and they then recycle (or drop) chunks themselves.
    // Nobody ever wakes it (it polls), so it never preempts a waker.
    os::raise_current_thread_priority();
    // The service thread never records events; mark it so accidental instrumentation is a no-op.
    tls.state = TlsDead;
    tls_sleeper = &g->svc.timer;  // lock polling (pool_bulk_sleep) on the high-resolution timer
    uint64_t next_clock = clk::monotonic_ns() + clk::ClockLog::kPeriodNs;
    // Writers never wake this thread (see wake_service): it polls every kSvcActivePollUs while
    // chunks are used fast, backing off to kSvcIdlePollUs when idle.
    uint32_t period_us = kSvcActivePollUs;
    uint64_t last_switches = g->switch_count.load(std::memory_order_relaxed);
    uint64_t last_wake = clk::monotonic_ns();
    DecayingMax peak_rate;  // chunk switches per ms
    DecayingMax late_ms;    // wake-up lateness
    for (;;) {
        const uint64_t intended = clk::monotonic_ns() + static_cast<uint64_t>(period_us) * 1000u;
        if (!lib_thread_wait(g->svc, period_us)) break;
        g->svc_passes.fetch_add(1, std::memory_order_relaxed);
        const uint64_t m0 = clk::monotonic_ns();
        late_ms.add(m0, m0 > intended ? static_cast<double>(m0 - intended) / 1e6 : 0.0);
        const bool need = g->svc_need.exchange(false, std::memory_order_relaxed);
        const uint64_t sw = g->switch_count.load(std::memory_order_relaxed);
        // reset_slow_path_stats() (benchmarks, tests) may have zeroed the counter since the last
        // pass: count from 0 then, instead of an unsigned wrap that would read as an astronomical
        // rate and pin the headroom at its cap and the period at 1 ms for the ~10 s peak memory.
        const uint64_t dsw = sw >= last_switches ? sw - last_switches : sw;
        last_switches = sw;
        const uint64_t el = m0 > last_wake ? m0 - last_wake : 1;
        last_wake = m0;
        const double rate = static_cast<double>(dsw) * 1e6 / static_cast<double>(el);  // per ms
        peak_rate.add(m0, rate);
        // Dynamic headroom: the free stack should cover twice the chunks used, at the peak rate of
        // the last ~10 s, during a longest poll period plus the worst wake-up lateness seen.
        bool capped = false;
        {
            const double want = peak_rate.max() * (kSvcIdlePollUs / 1000.0 + late_ms.max()) * 2.0;
            const double cap = static_cast<double>(g->nchunks / 16);
            const double h0 = std::ceil(want) - static_cast<double>(g->reserve);
            capped = h0 > cap;
            g->headroom.store(static_cast<uint32_t>(std::clamp(h0, 0.0, cap)), std::memory_order_relaxed);
        }
        // Next period: the time the writers need to use half the target at the chunk rate of the
        // last period, minus the worst wake-up lateness seen (1 ms .. 16 ms); 1 ms while the free
        // stack is below half of it, a writer found it low, or the headroom is capped (it cannot
        // cover a longer period at the peak rate) and chunks are being used; doubling while idle.
        const uint64_t target = g->reserve + g->headroom.load(std::memory_order_relaxed);
        if (need || g->fl.free_count.load(std::memory_order_relaxed) < target / 2 || (capped && dsw != 0)) {
            period_us = kSvcActivePollUs;
        } else if (dsw == 0) {
            period_us = std::min<uint32_t>(period_us * 2, kSvcIdlePollUs);
        } else {
            const double ms = static_cast<double>(std::max<uint64_t>(target / 2, 1)) / rate - late_ms.max();
            period_us =
                static_cast<uint32_t>(std::clamp(ms * 1000.0, double(kSvcActivePollUs), double(kSvcIdlePollUs)));
        }
        if (!g->svc_paused.load(std::memory_order_relaxed)) maintain_tiers(*g);
        const uint64_t m = clk::monotonic_ns();
        if (m >= next_clock) {
            g->clock_log.add_periodic(clk::take_sample());
            next_clock += clk::ClockLog::kPeriodNs;
            if (next_clock <= m) next_clock = m + clk::ClockLog::kPeriodNs;
        }
    }
    tls_sleeper = nullptr;
}

// Caller holds init_mutex().
bool lib_thread_start(LibThread& lt, void (*body)(Global*), Global* g) {
    if (lt.th.joinable()) return true;  // still running (a concurrent stop gave up waiting)
    {
        std::lock_guard<std::mutex> lk(lt.mu);
        lt.stop = false;
        lt.timer.reset();
        // A previous thread was detached by a stop that timed out and has not seen `stop` yet (it
        // clears `running` under `mu` when it does): it simply continues.
        if (lt.running.load(std::memory_order_acquire)) {
            lt.stop_claimed.store(false, std::memory_order_release);
            return true;
        }
    }
    lt.running.store(true, std::memory_order_release);
    try {
        lt.th = std::thread(body, g);
    } catch (...) {
        lt.running.store(false);
        return false;
    }
    lt.stop_claimed.store(false, std::memory_order_release);
    return true;
}

bool start_service(Global* g) { return lib_thread_start(g->svc, service_main, g); }

// Caller holds init_mutex(). Started after the recording gate opened (its first sample is recorded),
// after the service thread. A failure to start leaves the process without metrics (not an init error).
void start_metrics(Global* g) {
    if (g->cfg.metrics_interval_ms != 0) (void)lib_thread_start(g->metrics, metrics_main, g);
}

// Stops the service and metrics threads. Called by shutdown() (under init_mutex()) and by the atexit
// handler (without it: another thread may hold it forever during process teardown). Exactly one
// caller joins or detaches each thread. Both are told to stop before waiting for either (a wait step
// is a 15.6 ms timer tick on Windows). The recording gate is closed already, so the metrics thread
// records nothing more and needs no service. Returns true if both are known to be finished.
bool stop_lib_threads(Global* g, int timeout_ms) {
    struct Stop {
        LibThread* lt;
        bool mine = false, joinable = false, gone = false;
    } st[2] = {{&g->metrics}, {&g->svc}};
    bool ok = true;
    for (Stop& s : st) {
        LibThread& lt = *s.lt;
        if (lt.stop_claimed.exchange(true, std::memory_order_acq_rel)) {
            ok = ok && !lt.th.joinable() && !lt.running.load();
            continue;
        }
        s.joinable = lt.th.joinable();
        if (!s.joinable && !lt.running.load(std::memory_order_acquire)) continue;
        s.mine = true;
        // Windows, library in a DLL, process exit: ExitProcess terminated the thread before the atexit
        // handlers run (it may even have held `mu`): nothing to wait for or notify.
        s.gone = s.joinable && os::thread_terminated(lt.th);
        if (!s.gone) {
            {
                std::lock_guard<std::mutex> lk(lt.mu);
                lt.stop = true;
            }
            lt.timer.interrupt();
        }
    }
    auto waiting = [&](Stop& s) { return s.mine && !s.gone && s.lt->running.load(std::memory_order_acquire); };
    // Bounded wait (atexit inside a DLL must not join under the loader lock indefinitely).
    const uint64_t deadline = clk::monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
    while ((waiting(st[0]) || waiting(st[1])) && clk::monotonic_ns() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (Stop& s : st) s.gone = s.gone || (s.mine && s.joinable && os::thread_terminated(s.lt->th));
    }
    for (Stop& s : st) {
        if (!s.mine) continue;
        if (s.gone || !s.lt->running.load(std::memory_order_acquire)) {
            if (s.joinable) s.lt->th.join();
        } else {
            if (s.joinable) s.lt->th.detach();
            ok = false;
        }
    }
    return ok;
}

// Frees the pool, the tables and g itself (any of them may still be null). Only for a Global that
// no other thread can reach: never published (a failed first init()), or released (below).
void free_global(Global* g) noexcept {
    // A failed init() frees g before the server could take the fixed credentials out of its Config.
    wipe_fixed_credentials(g->cfg.auth);
    os::free_pages(g->pool, g->pool_bytes);
    delete[] g->chunks;
    delete[] g->slots;
    delete[] g->exited_q;
    delete[] g->grave;
    delete[] g->fibers;
    delete[] g->fiber_state;
    delete[] g->untracked;
    delete[] g->untracked_state;
    delete[] g->locs.entries;
    delete[] g->locs.arena;
    delete g;
}

#if defined(_WIN32)
// Frees everything init() allocated (see at_exit_handler). Nothing may use g afterwards.
void release_global(Global* g) noexcept {
    g_global.store(nullptr, std::memory_order_release);
    // The calling thread runs the rest of the module's teardown (static destructors, later atexit
    // entries), which may still end zones or destroy fibers and coroutine frames: it must not use
    // its slot (freed below) any more. Every entry point then finds no slot and no Global, and
    // TlsDead keeps it from attaching again.
    tls.slot = nullptr;
    tls.state = TlsDead;
    free_global(g);
}
#endif

// Runs at exit() for an executable, and when the module is unloaded (or at process exit) if the
// library lives in a DLL / shared object (atexit registrations are per module there).
void at_exit_handler() {
    Global* g = G();
    g_process_exiting.store(true, std::memory_order_release);
    const bool in_module = os::in_shared_module();
    // A DLL / shared object may be unloaded after this: the OS must never call the thread-exit
    // hook in it again (threads that recorded through it exit later, the main thread at exit).
    // An executable keeps its hook (its code stays mapped; exiting threads still release slots).
    if (in_module) os::remove_thread_exit_hook();
    if (!g) return;
    g_gate.store(0xFF, std::memory_order_relaxed);
    if (g->server_started.exchange(false)) server_stop();
    const bool threads_joined = stop_lib_threads(g, 500);
#if defined(_WIN32)
    // Windows DLL: this runs at FreeLibrary (no library thread can run then: std::thread pins the
    // module while its threads live) or at process exit after the OS terminated all other threads.
    // Either way nothing uses the tracer any more: free it, so a plugin that is loaded and
    // unloaded repeatedly does not leak a whole pool per cycle. (Executables never free: other
    // threads keep recording until the process ends. POSIX shared objects neither: atexit
    // handlers of a shared object also run at exit() while other threads still record.)
    // server_release() frees the server instances first, and only if none of their threads can
    // still run (they use g).
    if (in_module && threads_joined && server_release()) release_global(g);
#else
    (void)threads_joined;
#endif
}

uint8_t gate_for(const Global& g, Level l) { return std::max<uint8_t>(static_cast<uint8_t>(l), g.tiers[0].min_level); }

// ---------------------------------------------------------------------------------------
// fork() (POSIX): every library mutex is held across fork() so the child never inherits one
// locked by a thread that does not exist there. The child has neither the service nor the server
// thread and shares the parent's instance id: tracing is disabled in it for good (init() fails).
// ---------------------------------------------------------------------------------------
std::atomic<bool> g_forked_child{false};

#if !defined(_WIN32)
// Lock order: init mutex, application system info, tier mutexes (increasing), loc table, service mutex,
// metrics mutex, clock log, pool. (AppInfo::mu guards only vector work: nothing holds it while taking
// another library lock, and set_system_info() / save() in the child take it again.)
void atfork_prepare() noexcept {
    init_mutex().lock();
    app_info().mu.lock();
    Global* g = G();
    if (!g) return;
    for (uint32_t k = 0; k < g->ntiers; ++k) g->tiers[k].mu.lock();
    g->locs.mu.lock();
    g->svc.mu.lock();
    g->metrics.mu.lock();
    g->clock_log.fork_mutex().lock();
    g->mu.lock();
}
void atfork_release() noexcept {
    Global* g = G();
    if (g) {
        g->mu.unlock();
        g->clock_log.fork_mutex().unlock();
        g->metrics.mu.unlock();
        g->svc.mu.unlock();
        g->locs.mu.unlock();
        for (uint32_t k = g->ntiers; k-- > 0;) g->tiers[k].mu.unlock();
    }
    app_info().mu.unlock();
    init_mutex().unlock();
}
void atfork_parent() noexcept { atfork_release(); }
void atfork_child() noexcept {
    Global* g = G();
    if (g) {
        g->mu.reset_waiters_after_fork();
        g_forked_child.store(true, std::memory_order_relaxed);
        g_gate.store(0xFF, std::memory_order_relaxed);
        // The service, metrics and server threads do not exist here: never join or stop them.
        g->server_started.store(false, std::memory_order_relaxed);
        for (LibThread* lt : {&g->svc, &g->metrics}) {
            lt->stop_claimed.store(true, std::memory_order_relaxed);
            lt->running.store(false, std::memory_order_relaxed);
        }
    }
    atfork_release();
}
#endif

}  // namespace

bool lib_thread_wait(LibThread& lt, uint32_t us) noexcept {
    lt.timer.wait_us(us);
    std::lock_guard<std::mutex> lk(lt.mu);
    if (!lt.stop) return true;
    lt.running.store(false, std::memory_order_release);
    return false;
}

SlowPathStats slow_path_stats() noexcept {
    SlowPathStats st{};
    if (Global* g = G()) {
        st.switches = g->switch_count.load(std::memory_order_relaxed);
        st.self_recycles = g->switch_self_recycle.load(std::memory_order_relaxed);
        st.chunks_dropped = g->chunks_dropped.load(std::memory_order_relaxed);
        st.over_100us = g->switch_over_100us.load(std::memory_order_relaxed);
        st.max_switch_ns = static_cast<double>(g->switch_max_ticks.load(std::memory_order_relaxed)) * g->ns_per_tick;
        st.lock_timeouts = g->switch_lock_timeouts.load(std::memory_order_relaxed);
        st.backoff_drops = g->switch_backoff_drops.load(std::memory_order_relaxed);
        st.cov_unlocked = g->cov_unlocked_updates.load(std::memory_order_relaxed);
        st.events_lost_demote = g->events_lost_demote.load(std::memory_order_relaxed);
        st.drain_max = g->drain_max.load(std::memory_order_relaxed);
        st.headroom = g->headroom.load(std::memory_order_relaxed);
    }
    return st;
}

void reset_slow_path_stats() noexcept {
    if (Global* g = G()) {
        g->switch_count.store(0);
        g->switch_self_recycle.store(0);
        g->switch_max_ticks.store(0);
        g->switch_over_100us.store(0);
        g->switch_lock_timeouts.store(0);
        g->switch_backoff_drops.store(0);
        g->cov_unlocked_updates.store(0);
        g->events_lost_demote.store(0);
        g->drain_max.store(0);
    }
}

void wipe_fixed_credentials(AuthConfig& a) noexcept {
    auth::wipe(a.username);
    auth::wipe(a.password);
    auth::wipe(a.token);
}

void service_pause(bool paused) noexcept {
    if (Global* g = G()) g->svc_paused.store(paused, std::memory_order_relaxed);
}

void service_run_once() noexcept {
    if (Global* g = G()) maintain_tiers(*g);
}

void flush_current_thread() noexcept {
    Global* g = G();
    ThreadSlot* t = tls.slot;
    if (!g || !t || t->in_write) return;  // (called from inside a recording: nothing to do)
    // close_writing() must not be re-entered by a recording signal handler (the chunk would be
    // pushed twice): inside the reentrancy guard, like a chunk switch.
    t->in_write = 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    close_writing(*g, t);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    t->in_write = 0;
    std::lock_guard<PoolMutex> lk(g->mu);  // the acquire hook moves it into the tier-0 FIFO
}

}  // namespace svkt::detail

// =========================================================================================
// Public API
// =========================================================================================
namespace svkt {

using namespace detail;

bool init(const Config& cfg_in) {
    std::lock_guard<std::mutex> lk(init_mutex());
    if (g_forked_child.load(std::memory_order_relaxed)) return false;  // see atfork_child()
    Global* g = G();
    if (g) {
        if (g_gate.load() != 0xFF) return true;  // already active: config ignored
        g->cfg.min_level = cfg_in.min_level;
        g->min_level_pub.store(static_cast<uint8_t>(cfg_in.min_level), std::memory_order_relaxed);
        if (!start_service(g)) return false;
        g_gate.store(gate_for(*g, g->cfg.min_level), std::memory_order_release);
        start_metrics(g);
        if (g->cfg.enable_server && server_start(*g)) g->server_started.store(true);
        return true;
    }

    Config cfg = cfg_in;
    // This temporary copy holds the fixed credentials too (the ones in g->cfg: server_prepare(), or free_global() if
    // init() fails before).
    struct WipeCredentials {
        AuthConfig& a;
        ~WipeCredentials() { wipe_fixed_credentials(a); }
    } wipe_credentials{cfg.auth};
    cfg.chunk_size = std::clamp<uint32_t>(cfg.chunk_size, 4096u, 1u << 20) & ~63u;
    if (cfg.tiers.empty()) cfg.tiers.push_back({64ull << 20, Level::Detail});
    if (cfg.tiers.size() > kMaxTiers) cfg.tiers.resize(kMaxTiers);
    for (size_t k = 1; k < cfg.tiers.size(); ++k)
        if (cfg.tiers[k].min_level < cfg.tiers[k - 1].min_level) cfg.tiers[k].min_level = cfg.tiers[k - 1].min_level;
    cfg.max_threads = std::clamp<uint32_t>(cfg.max_threads, 1u, kMaxThreadsLimit - 1);
    cfg.max_fibers = std::clamp<uint32_t>(cfg.max_fibers, 1u, kFiberNoSlot - 1);  // slot kFiberNoSlot = no entry
    cfg.reserve_chunks = std::max<uint32_t>(cfg.reserve_chunks, 2u);
    if (cfg.metrics_interval_ms != 0)
        cfg.metrics_interval_ms = std::clamp<uint32_t>(cfg.metrics_interval_ms, 10u, 3600000u);
    if (cfg.process_name.empty()) cfg.process_name = os::executable_name();

    g = new (std::nothrow) Global;
    if (!g) return false;
    try {
        g->cfg = cfg;
        if (!cfg.enable_server) wipe_fixed_credentials(g->cfg.auth);  // (auth is ignored then)
        g->min_level_pub.store(static_cast<uint8_t>(cfg.min_level), std::memory_order_relaxed);
        g->chunk_size = cfg.chunk_size;
        g->ntiers = static_cast<uint32_t>(cfg.tiers.size());
        uint64_t total = cfg.reserve_chunks;
        for (uint32_t k = 0; k < g->ntiers; ++k) {
            uint64_t b = cfg.tiers[k].bytes / cfg.chunk_size;
            if (b < 1) b = 1;
            if (b > (1u << 30)) b = 1u << 30;
            g->tiers[k].budget = static_cast<uint32_t>(b);
            g->tiers[k].min_level = static_cast<uint8_t>(cfg.tiers[k].min_level);
            total += b;
        }
        if (total >= 0xFFFFFFF0ull) {
            free_global(g);  // never published: no other thread can hold it
            return false;
        }
        g->nchunks = static_cast<uint32_t>(total);
        g->reserve = cfg.reserve_chunks;
        g->pool_bytes = static_cast<size_t>(total) * cfg.chunk_size;
        g->pool = static_cast<uint8_t*>(os::alloc_pages(g->pool_bytes));
        if (!g->pool) {
            free_global(g);
            return false;
        }
        std::memset(g->pool, 0, g->pool_bytes);  // write-touch every page now (no faults later)
        if (cfg.lock_memory) g->memory_locked = os::lock_pages(g->pool, g->pool_bytes);

        g->chunks = new ChunkHdr[g->nchunks];
        // free stack: 0, 1, 2, ... (pop order)
        for (uint32_t i = 0; i < g->nchunks; ++i)
            g->chunks[i].link.store(i + 1 < g->nchunks ? i + 1 : kNone, std::memory_order_relaxed);
        g->fl.free_head.store(0, std::memory_order_relaxed);
        g->fl.free_count.store(g->nchunks, std::memory_order_relaxed);
        g->mu.set_acquire_hook(
            [](void* p) noexcept {
                Global& gg = *static_cast<Global*>(p);
                // Exits first: their acquire makes each handed-off thread's closed-list push (made
                // before its hand-off) visible to the closed-list drain that follows, so a holder
                // never sees a slot Exited whose last chunk is not yet in the tier-0 FIFO.
                drain_exits_locked(gg);
                drain_closed_locked(gg);
            },
            g);

        g->max_threads = cfg.max_threads;
        g->slots = new ThreadSlot[g->max_threads];
        for (uint32_t i = 0; i < g->max_threads; ++i) {
            ThreadSlot& s = g->slots[i];
            s.index = i;
            s.ctx.kind = CtxKind::Thread;
            s.ctx.open = s.open;
            s.ctx.open_cap = kOpenStackDepth;
            s.cur = &s.ctx;
        }
        g->exited_q = new uint32_t[g->max_threads];
        g->grave_cap = std::max<uint32_t>(g->max_threads * 4u, 256u);
        g->grave = new GraveEntry[g->grave_cap];

        g->max_fibers = cfg.max_fibers;
        g->fibers = new FiberEntry[g->max_fibers];
        g->fiber_state = new std::atomic<uint32_t>[g->max_fibers];
        for (uint32_t i = 0; i < g->max_fibers; ++i) g->fiber_state[i].store(FiberFree, std::memory_order_relaxed);
        for (uint32_t i = 0; i < g->max_fibers; ++i) {
            FiberEntry& e = g->fibers[i];
            e.ctx.kind = CtxKind::Fiber;
            e.ctx.open = e.open;
            e.ctx.open_cap = kOpenStackDepth;
        }
        // Side pool of the untracked fibers' contexts (UntrackedCtx; no open-zone stacks).
        g->untracked_cap = std::max(kUntrackedMin, g->max_fibers / 4);
        g->untracked = new UntrackedCtx[g->untracked_cap];
        g->untracked_state = new std::atomic<uint32_t>[g->untracked_cap];
        for (uint32_t i = 0; i < g->untracked_cap; ++i) {
            g->untracked_state[i].store(FiberFree, std::memory_order_relaxed);
            g->untracked[i].ctx.kind = CtxKind::Fiber;
        }

        g->locs.cap = 32768;
        g->locs.entries = new LocEntry[g->locs.cap];
        g->locs.arena_cap = 4u << 20;
        g->locs.arena = new char[g->locs.arena_cap];
        if (void (*hook)(void*, size_t) = g_init_test_hook.load(std::memory_order_acquire))
            hook(g->pool, g->pool_bytes);
    } catch (...) {
        // Not published yet (g_global is stored below): no other thread can hold g, so the pool
        // (write-touched, possibly locked) and the tables are freed and a retry does not leak them.
        free_global(g);
        return false;
    }

    // Clocks
    double npt = 1.0;
    bool tsc = false;
#if SVKT_HAVE_RDTSC
    if (cfg.use_tsc && clk::invariant_tsc()) {
        npt = clk::calibrate_tsc(25);
        tsc = npt > 0.001 && npt < 100.0;
        if (!tsc) npt = 1.0;
    }
#endif
    clk::g_use_tsc.store(tsc, std::memory_order_release);
    g->using_tsc = tsc;
    g->ns_per_tick = npt;
    g->instance_id = svkt::instance_id();
    g->process_name = cfg.process_name;
    try {
        g->host_name = os::host_name();
        g->system_info = os::system_info();
        clk::Sample s0 = clk::take_sample();
        g->clock_domain = os::clock_domain_id(s0.real_ns, s0.mono_ns);
        g->clock_log.set_init(s0);
    } catch (...) {
    }

    os::install_thread_exit_hook(&on_thread_exit);
    g_global.store(g, std::memory_order_release);
    g->overflow_loc = register_loc("<svkt: source location table full>", "", "", 0, 0, 0);
    g->reentrant_loc = register_loc("<svkt: site first used in a signal handler>", "", "", 0, 0, 0);
    static bool atexit_registered = false;
    if (!atexit_registered) {
        atexit_registered = true;
        std::atexit(&at_exit_handler);
#if !defined(_WIN32)
        (void)app_info();  // created here, not inside atfork_prepare (which locks its mutex)
        pthread_atfork(&atfork_prepare, &atfork_parent, &atfork_child);
#endif
    }
    // The authentication setup now, so the fixed credentials leave g->cfg before init() returns, also when the
    // service thread does not start below (a later init() then starts the server with the setup built here).
    if (cfg.enable_server) server_prepare(*g);
    if (!start_service(g)) return false;
    g_gate.store(gate_for(*g, cfg.min_level), std::memory_order_release);
    start_metrics(g);
    if (cfg.enable_server && server_start(*g)) g->server_started.store(true);
    return true;
}

void shutdown() {
    std::lock_guard<std::mutex> lk(init_mutex());
    Global* g = G();
    if (!g) return;
    g_gate.store(0xFF, std::memory_order_release);
    if (g->server_started.exchange(false)) server_stop();
    stop_lib_threads(g, 5000);
}

bool is_active() { return G() != nullptr && g_gate.load(std::memory_order_relaxed) != 0xFF; }

void set_min_level(Level level) {
    std::lock_guard<std::mutex> lk(init_mutex());
    Global* g = G();
    if (!g) return;
    g->cfg.min_level = level;
    g->min_level_pub.store(static_cast<uint8_t>(level), std::memory_order_relaxed);
    if (g_gate.load() != 0xFF) g_gate.store(gate_for(*g, level), std::memory_order_release);
}

Level min_level() {
    Global* g = G();
    return g ? static_cast<Level>(g->min_level_pub.load(std::memory_order_relaxed) & 3u) : Level::Detail;
}

void set_thread_name(std::string_view name) {
    char buf[64];
    copy_name(buf, name);
    std::memcpy(tls_pending_name, buf, sizeof buf);
    ThreadSlot* t = tls.slot;
    Global* g = G();
    if (t && g) {
        // Never parks: if the pool lock stays busy for kAppLockSpinNs, the rename is deferred to
        // this thread's next chunk switch or its exit (tls_pending_name holds the newest name).
        if (g->mu.try_lock_until(clk::monotonic_ns() + kAppLockSpinNs)) {
            std::lock_guard<PoolMutex> lk(g->mu, std::adopt_lock);
            apply_name_locked(*t, tls_pending_name);
        } else {
            t->name_pending = 1;
        }
    }
}

void register_thread(std::string_view name) {
    if (!name.empty()) set_thread_name(name);
    // An explicit setup call: always waits for the pool lock (lock()), also with
    // g_attach_never_waits set, so the thread has its slot afterwards.
    if (!tls.slot) (void)attach_slow(false, AttachWait::Park);
}

uint64_t new_flow_id() {
    static std::atomic<uint64_t> fallback{0};
    uint64_t counter;
    ThreadSlot* t = tls.slot;
    if (!t && tls.state == TlsUninit && G() && g_gate.load(std::memory_order_relaxed) != 0xFF)
        t = attach_slow(false, AttachWait::Implicit);
    if (t) {
        counter = (static_cast<uint64_t>(t->index) << 40) | ((++t->flow_local) & ((1ull << 40) - 1));
    } else {
        // no thread slot: a reserved slot number above any real one
        counter = (static_cast<uint64_t>(kMaxThreadsLimit - 1) << 40) |
                  ((fallback.fetch_add(1, std::memory_order_relaxed) + 1) & ((1ull << 40) - 1));
    }
    return proto::make_flow_id(instance_id(), counter);
}

uint64_t now_ticks() { return clk::ticks(); }

double ns_per_tick() {
    Global* g = G();
    return g ? g->ns_per_tick : 1.0;
}

bool set_system_info(std::string_view key, std::string_view value) {
    // The machine keys the library reports itself (os::system_info, PROTOCOL 4).
    static constexpr std::string_view kReserved[] = {"os", "arch", "cpu", "logical_cpus", "ram_bytes", "page_size"};
    if (key.empty()) return false;
    for (std::string_view r : kReserved)
        if (key == r) return false;
    try {
        detail::AppInfo& ai = detail::app_info();
        std::lock_guard<std::mutex> lk(ai.mu);
        auto it = std::find_if(ai.entries.begin(), ai.entries.end(), [&](const auto& e) { return e.first == key; });
        if (value.empty()) {
            if (it == ai.entries.end()) return true;  // nothing to remove
            ai.entries.erase(it);
        } else if (it != ai.entries.end()) {
            if (it->second == value) return true;  // unchanged: no resend
            it->second.assign(value);
        } else {
            if (ai.entries.size() >= detail::AppInfo::kMaxEntries) return false;
            ai.entries.emplace_back(std::string(key), std::string(value));
        }
        ai.version.fetch_add(1, std::memory_order_release);
        return true;
    } catch (...) {  // out of memory
        return false;
    }
}

uint64_t instance_id() {
    static std::atomic<uint64_t> id{0};
    uint64_t v = id.load(std::memory_order_acquire);
    if (v) return v;
    uint64_t r = os::random_u64();
    if (!r) r = 1;
    uint64_t expected = 0;
    if (id.compare_exchange_strong(expected, r, std::memory_order_acq_rel)) return r;
    return expected;
}

Stats stats() {
    Stats s{};
    Global* g = G();
    if (!g) return s;
    for (uint32_t i = 0; i < g->max_threads; ++i) {
        const ThreadSlot& t = g->slots[i];
        s.events_written += t.n_written.load(std::memory_order_relaxed);
        s.events_dropped_no_chunk += t.n_dropped_no_chunk.load(std::memory_order_relaxed);
        s.events_dropped_reentrant += t.n_dropped_reentrant.load(std::memory_order_relaxed);
    }
    s.events_dropped_no_chunk += g->dropped_no_slot.load(std::memory_order_relaxed);
    s.events_demoted = g->events_demoted.load(std::memory_order_relaxed);
    s.events_discarded = g->events_discarded.load(std::memory_order_relaxed);
    s.chunks_total = g->nchunks;
    s.chunks_free = g->fl.free_count.load(std::memory_order_relaxed);
    s.threads = g->active_threads.load(std::memory_order_relaxed);
    s.fibers = g->alive_fibers.load(std::memory_order_relaxed);
    ServerStatus ss = server_status();
    s.client_connected = ss.client_connected;
    s.port = ss.port;
    s.events_streamed = ss.events_streamed;
    s.events_dropped_stream = ss.events_dropped_stream;
    s.auth_failures = ss.auth_failures;
    s.memory_locked = g->memory_locked;
    return s;
}

}  // namespace svkt
