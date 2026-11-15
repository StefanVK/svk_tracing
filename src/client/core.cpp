// Core of the instrumentation library: init/shutdown, thread table + TLS state machine,
// hot-path record writing, shared chunk pool with tiers and demotion, fibers, source
// locations, service thread, statistics. See core.hpp for the concurrency overview.
#include "core.hpp"

#include "platform.hpp"
#include "server_hook.hpp"

#include <algorithm>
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

uint8_t* chunk_data(const Global& g, uint32_t idx) noexcept {
    return g.pool + static_cast<size_t>(idx) * g.chunk_size;
}

// ---------------------------------------------------------------------------------------
// Pool primitives (pool lock held)
// ---------------------------------------------------------------------------------------
uint32_t pop_free_locked(Global& g) noexcept {
    if (g.free_count == 0) return kNone;
    uint32_t idx = g.free_stack[--g.free_count];
    g.free_count_pub.store(g.free_count, std::memory_order_relaxed);
    return idx;
}

void push_free_locked(Global& g, uint32_t idx) noexcept {
    ChunkHdr& c = g.chunks[idx];
    c.state = ChunkState::Free;
    c.owner_track = 0;
    c.prev = c.next = kNone;
    c.committed.store(0, std::memory_order_relaxed);
    // a new generation: listings taken before cannot pin this chunk any more
    c.generation.fetch_add(1, std::memory_order_relaxed);
    g.free_stack[g.free_count++] = idx;
    g.free_count_pub.store(g.free_count, std::memory_order_relaxed);
}

void fifo_push_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    TierState& t = g.tiers[tier];
    ChunkHdr& c = g.chunks[idx];
    c.tier = static_cast<uint8_t>(tier);
    c.state = ChunkState::Closed;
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

// Pool-lock guard whose acquisition policy follows the caller: application threads (Wait::Try)
// take the priority path, the service thread (Wait::Block) the polite bulk path.
class PoolGuard {
public:
    PoolGuard(Global& g, Wait w) noexcept : m_(g.mu) {
        if (w == Wait::Try) m_.lock();
        else m_.lock_bulk();
    }
    ~PoolGuard() { m_.unlock(); }
    PoolGuard(const PoolGuard&) = delete;
    PoolGuard& operator=(const PoolGuard&) = delete;

private:
    PoolMutex& m_;
};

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

void make_writing_locked(Global& g, ThreadSlot* t, uint32_t idx) noexcept {
    ChunkHdr& c = g.chunks[idx];
    c.state = ChunkState::Writing;
    c.tier = 0;
    c.owner_track = t->ctx.track.load(std::memory_order_relaxed);
    c.prev = c.next = kNone;
    c.levels = 0;
    c.nrec = 0;
    c.t_first = c.t_last = 0;
    c.committed.store(0, std::memory_order_relaxed);
    ++g.tiers[0].count;
    t->chunk = idx;
    t->data = chunk_data(g, idx);
    t->committed = &c.committed;
    t->write_off = 0;
    t->cap = g.chunk_size;
    t->chunk_levels = 0;
    t->chunk_nrec = 0;
    t->last_rec_off = 0;
}

// Closes the thread's current chunk: non-empty -> tier-0 FIFO (data kept), empty -> free.
// An empty chunk that a reader has pinned (snapshot / streamer between pin_chunk() and its
// committed load) is closed into the FIFO as well instead of being freed: a pinned chunk is never
// reused (it is recycled later like any other closed chunk, at no cost: it holds no record).
void close_writing_locked(Global& g, ThreadSlot* t) noexcept {
    uint32_t idx = t->chunk;
    t->chunk = kNone;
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
        const uint8_t* p = chunk_data(g, idx);
        rec::View v;
        c.t_first = rec::decode(p, n, c.owner_track, v) ? rec::end_time(v) : 0;
        c.t_last = (t->last_rec_off < n && rec::decode(p + t->last_rec_off, n - t->last_rec_off, c.owner_track, v))
                       ? rec::end_time(v)
                       : c.t_first;
        if (c.t_last < c.t_first) c.t_last = c.t_first;
    }
    if (n == 0 && c.pins.load(std::memory_order_acquire) == 0) {
        --g.tiers[0].count;
        push_free_locked(g, idx);
    } else {
        fifo_push_locked(g, 0, idx);  // still attributed to tier 0
    }
}

// Closes tier j's demotion chunk into the tier FIFO (caller holds tiers[j].mu and the pool lock).
void close_demo_locked(Global& g, uint32_t j) noexcept {
    TierState& T = g.tiers[j];
    if (T.demo == kNone) return;
    if (T.demo_off == 0 && g.chunks[T.demo].pins.load(std::memory_order_acquire) == 0) {
        --T.count;
        push_free_locked(g, T.demo);
    } else {  // (an empty pinned chunk is closed too: never reuse a pinned chunk)
        fifo_push_locked(g, j, T.demo);  // count unchanged: the demotion chunk is already attributed
    }
    T.demo = kNone;
    T.demo_off = 0;
}

// Mask of level bits below `min_level`.
inline uint8_t below_mask(uint8_t min_level) noexcept { return static_cast<uint8_t>((1u << min_level) - 1u); }

// Credits `count` records of thread track `src` discarded on entry to `tier` (TierCoverage).
// Pool lock held: the slot cannot be reused for another thread (attach_slow resets cov and stores
// the new track under the pool lock) between the track check and the update.
void cov_add_locked(Global& g, uint32_t tier, uint64_t src, uint64_t count, uint64_t t_first,
                    uint64_t t_last) noexcept {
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

// Records of thread track `src` up to end time t aged out of the last tier (ThreadSlot::t_lost).
// Pool lock held (see cov_add_locked).
void lost_add_locked(Global& g, uint64_t src, uint64_t t) noexcept {
    if (!src || is_fiber_track(src)) return;
    const uint32_t slot = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
    if (slot >= g.max_threads) return;
    ThreadSlot& s = g.slots[slot];
    if (s.ctx.track.load(std::memory_order_relaxed) != src) return;
    atomic_max(s.t_lost, t);
}

// Discard bookkeeping for TierCoverage of a multi-source chunk, batched per source thread and
// applied under one pool-lock hold (see cov_add_locked) at flush() or when the batch is full.
// tier == kNone: records aged out of the last tier (lost_add_locked) instead.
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
        PoolGuard lk(g, w);
        for (uint32_t i = 0; i < n; ++i) {
            if (tier == kNone) lost_add_locked(g, e[i].src, e[i].t_last);
            else cov_add_locked(g, tier, e[i].src, e[i].count, e[i].t_first, e[i].t_last);
        }
        n = 0;
    }
};

// Appends a record (rewritten with HAS_SRC|HAS_TRACK) to tier j's demotion chunk.
// Caller holds g.tiers[j].mu. Returns false if no chunk could be obtained.
bool append_demoted(Global& g, uint32_t j, const rec::View& v, Wait w) noexcept {
    TierState& T = g.tiers[j];
    const bool had_src = (v.raw_flags & rec::kHasSrc) != 0;
    const bool had_track = (v.raw_flags & rec::kHasTrack) != 0;
    const uint32_t old_prefix = rec::kHeaderSize + (had_src ? 8u : 0u) + (had_track ? 8u : 0u);
    const uint32_t new_size = v.size - old_prefix + rec::kHeaderSize + 16u;
    if (new_size > rec::kMaxRecordSize || new_size > g.chunk_size) return false;

    if (T.demo == kNone || T.demo_off + new_size > g.chunk_size) {
        {
            PoolGuard lk(g, w);
            close_demo_locked(g, j);
        }
        uint32_t n = obtain_chunk(g, j, w);
        if (n == kNone) return false;
        PoolGuard lk(g, w);
        ChunkHdr& c = g.chunks[n];
        c.state = ChunkState::Demotion;
        c.tier = static_cast<uint8_t>(j);
        c.owner_track = 0;
        c.prev = c.next = kNone;
        c.levels = 0;
        c.nrec = 0;
        c.t_first = ~0ull;
        c.t_last = 0;
        c.committed.store(0, std::memory_order_relaxed);
        T.demo = n;
        T.demo_off = 0;
        ++T.count;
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
    uint64_t demoted = 0, discarded = 0;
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
            lost.add(v.src, rec::end_time(v));
        }
    }
    acc.flush();
    lost.flush();
    if (demoted) g.events_demoted.fetch_add(demoted, std::memory_order_relaxed);
    if (discarded) g.events_discarded.fetch_add(discarded, std::memory_order_relaxed);
}

}  // namespace

namespace {

// Unlinks chunk idx from tier's FIFO for recycling (pool lock held).
void take_for_recycle_locked(Global& g, uint32_t tier, uint32_t idx) noexcept {
    note_recycle_locked(g, tier, idx);
    fifo_unlink_locked(g, tier, idx);
    --g.tiers[tier].count;
    ChunkHdr& c = g.chunks[idx];
    c.state = ChunkState::Recycling;
    c.generation.fetch_add(1, std::memory_order_relaxed);  // readers can no longer pin it
    g.recycles_in_flight.fetch_add(1, std::memory_order_relaxed);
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
        {
            PoolGuard lk(g, w);
            idx = oldest_unpinned_locked(g, tier);
            if (idx == kNone) return ReclaimResult::Failed;
            ChunkHdr& c = g.chunks[idx];
            nrec = c.nrec;
            unqualified = has_next && (c.levels & static_cast<uint8_t>(~below_mask(next_min))) == 0;
            const bool long_scan = c.owner_track == 0 && c.committed.load(std::memory_order_relaxed) > kAppDemoteMaxBytes;
            if (has_next && !unqualified) {
                idx = kNone;  // needs the next tier: phase 2
            } else if (w == Wait::Try && unqualified && long_scan) {
                return ReclaimResult::Failed;  // header scan too long for an application thread
            } else {
                owner = c.owner_track;
                if (unqualified) cov_add_locked(g, tier + 1, owner, nrec, c.t_first, c.t_last);
                // Out of the last tier: the thread's history now starts after these records. Also
                // for an out-of-order recycle behind a pinned head: that leaves older records
                // retained, so this under-claims their coverage, but over-claiming (a range over
                // time whose newer records are gone) would be wrong once the head goes too.
                // An application thread skips the scan of a large demotion chunk (that thread's
                // coverage may then claim a little too much; never with the default chunk size).
                if (!has_next) {
                    if (owner) lost_add_locked(g, owner, c.t_last);
                    else scan_lost = !(w == Wait::Try && long_scan);
                }
                take_for_recycle_locked(g, tier, idx);
            }
        }
        if (idx != kNone) {
            if (unqualified) {
                discard_unqualified(g, tier + 1, idx, owner, nrec, w);
            } else {
                if (scan_lost) discard_unqualified(g, kNone, idx, 0, 0, w);
                g.events_discarded.fetch_add(nrec, std::memory_order_relaxed);  // oldest data of the last tier
            }
            finish_recycle(g, idx);
            *freed = idx;
            return ReclaimResult::Freed;
        }
    }

    // Phase 2: (some) records qualify for the next tier -> its mutex is needed.
    std::unique_lock<std::mutex> tl(g.tiers[tier + 1].mu, std::defer_lock);
    if (w == Wait::Try) {
        if (!tl.try_lock()) return ReclaimResult::Failed;
    } else {
        tl.lock();
    }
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
        const bool dense = used >= g.chunk_size - g.chunk_size / 4 &&
                           (next.demo == kNone || next.demo_off == 0 || next.demo_off >= g.chunk_size / 2 ||
                            too_big_for_app);
        if ((c.levels & below_mask(next_min)) == 0 && dense) {
            // Every record qualifies for the next tier: move the chunk as a whole (O(1), no copy;
            // allowed while pinned: bytes, generation and owner are unchanged).
            // The next tier's demotion chunk holds older records, so it is closed first to keep
            // the FIFO in time order.
            close_demo_locked(g, tier + 1);
            fifo_unlink_locked(g, tier, idx);
            --g.tiers[tier].count;
            fifo_push_locked(g, tier + 1, idx);
            ++g.tiers[tier + 1].count;
            g.events_demoted.fetch_add(nrec, std::memory_order_relaxed);
            return ReclaimResult::Moved;
        }
        if (pinned && w == Wait::Try) return ReclaimResult::Failed;
        unqualified = (c.levels & static_cast<uint8_t>(~below_mask(next_min))) == 0;
        // Application threads (reserve exhausted) copy at most kAppDemoteMaxBytes per step: a
        // larger chunk is left to the service thread (the caller falls back to dropping).
        if (too_big_for_app && !(unqualified && c.owner_track != 0)) return ReclaimResult::Failed;
        owner = c.owner_track;
        if (unqualified) cov_add_locked(g, tier + 1, owner, nrec, c.t_first, c.t_last);
        take_for_recycle_locked(g, tier, idx);
    }
    // Scan + copy without the pool lock (bounded: one chunk; only reads the chunk).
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
            PoolGuard lk(g, w);
            if (g.limbo_head != kNone) release_limbo_locked(g);
            uint32_t f = pop_free_locked(g);
            if (f != kNone) return f;
            auto add = [&](uint32_t j) {
                for (uint32_t i = 0; i < nc; ++i)
                    if (cand[i] == j) return;
                if (oldest_unpinned_locked(g, j) != kNone) cand[nc++] = j;
            };
            // 1. over-budget tiers, highest first (the last tier is the cheapest: no demotion)
            for (uint32_t j = last + 1; j-- > min_tier;)
                if (g.tiers[j].count > g.tiers[j].budget) add(j);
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
    bool scan_lost = false;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        for (uint32_t j = g.ntiers; j-- > min_tier && idx == kNone;) {
            idx = oldest_unpinned_locked(g, j);
            if (idx == kNone) continue;
            // Lost from the retained history: aged out of the last tier, or (overload) dropped
            // from a younger tier with records that qualified for it. Either way the thread's
            // coverage must not claim this time any more (see reclaim_step phase 1).
            {
                const ChunkHdr& h = g.chunks[idx];
                if (h.owner_track) lost_add_locked(g, h.owner_track, h.t_last);
                else scan_lost = h.committed.load(std::memory_order_relaxed) <= kAppDemoteMaxBytes;
            }
            note_recycle_locked(g, j, idx);
            fifo_unlink_locked(g, j, idx);
            --g.tiers[j].count;
            ChunkHdr& c = g.chunks[idx];
            c.state = ChunkState::Recycling;
            c.generation.fetch_add(1, std::memory_order_relaxed);
            g.recycles_in_flight.fetch_add(1, std::memory_order_relaxed);
            nrec = c.nrec;
        }
    }
    if (idx == kNone) return kNone;
    if (scan_lost) discard_unqualified(g, kNone, idx, 0, 0, Wait::Try);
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
                if (g.tiers[k].count <= g.tiers[k].budget) break;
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
    if (c.generation.load(std::memory_order_relaxed) != gen) return false;
    if (c.state == ChunkState::Free || c.state == ChunkState::Recycling) return false;
    c.pins.fetch_add(1, std::memory_order_acq_rel);
    if (info) {
        info->owner_track = c.owner_track;
        info->close_seq = (c.state == ChunkState::Closed) ? c.close_seq : 0;
        info->tier = c.tier;
        info->state = c.state;
    }
    return true;
}

void wake_service(Global& g) noexcept {
    if (g.svc_wake_hint.exchange(true, std::memory_order_acq_rel)) return;  // already requested
    {
        std::lock_guard<std::mutex> lk(g.svc_mu);
        g.svc_wake = true;
    }
    g.svc_cv.notify_one();
}

// ---------------------------------------------------------------------------------------
// Thread attach / exit
// ---------------------------------------------------------------------------------------
namespace {

void bury_locked(Global& g, ThreadSlot& s) noexcept {
    GraveEntry& e = g.grave[g.grave_head];
    e.track = s.ctx.track.load(std::memory_order_relaxed);
    e.os_tid = s.os_tid;
    e.t_create = s.t_create;
    e.t_exit = s.t_exit;
    std::memcpy(e.name, s.name, sizeof e.name);
    g.grave_head = (g.grave_head + 1) % g.grave_cap;
    if (g.grave_count < g.grave_cap) ++g.grave_count;
}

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
    // Bounded wait for the pool lock: during process teardown another thread may have been
    // killed while holding it; never hang the exit path.
    std::unique_lock<PoolMutex> lk(g->mu, std::defer_lock);
    for (int i = 0; !lk.try_lock(); ++i) {
        if (i > 200000) return;
        std::this_thread::yield();
    }
    close_writing_locked(*g, t);
    t->t_exit = now();
    t->state.store(SlotState::Exited, std::memory_order_relaxed);
    g->exited_q[(g->exited_head + g->exited_count) % g->max_threads] = t->index;
    ++g->exited_count;
    g->slot_epoch.fetch_add(1, std::memory_order_relaxed);
    g->active_threads.fetch_sub(1, std::memory_order_relaxed);
}

// count_drop: the caller is about to record an event, which is lost if no slot is obtained
// (counted in dropped_no_slot, reported as events_dropped_no_chunk).
ThreadSlot* attach_slow(bool count_drop) noexcept {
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
    tls.state = TlsAttaching;  // reentrant instrumentation (signal handler) during attach is dropped

    char name[64];
    if (tls_pending_name[0]) {
        std::memcpy(name, tls_pending_name, sizeof name);
        name[63] = '\0';
    } else {
        os::current_thread_name(name, sizeof name);
    }
    const uint64_t tid = os::thread_id();
    if (!name[0]) std::snprintf(name, sizeof name, "thread %llu", static_cast<unsigned long long>(tid));
    const uint64_t t_now = now();

    ThreadSlot* t = nullptr;
    {
        std::lock_guard<PoolMutex> lk(g->mu);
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
        t->in_write = 0;
        t->ctx_sp = 0;
        t->cur = &t->ctx;
        ctx_reset(&t->ctx, track);
        t->fiber_next = t->fiber_end = 0;
        t->exit_hook_lost.store(false, std::memory_order_relaxed);
        for (TierCov& cv : t->cov) {
            cv.discarded.store(0, std::memory_order_relaxed);
            cv.t_first.store(~0ull, std::memory_order_relaxed);
            cv.t_last.store(0, std::memory_order_relaxed);
        }
        t->t_lost.store(0, std::memory_order_relaxed);
        t->os_tid = tid;
        t->t_create = t_now;
        t->t_exit = 0;
        std::memcpy(t->name, name, sizeof name);
        ++t->name_version;
        t->chunk = kNone;
        uint32_t c = pop_free_locked(*g);
        if (c != kNone) make_writing_locked(*g, t, c);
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
    return attach_slow(true);
}
// For everything else (fiber creation/enter, register_thread, ...).
inline ThreadSlot* slot_or_attach_quiet() noexcept {
    ThreadSlot* t = tls.slot;
    if (t) return t;
    return attach_slow(false);
}

// Chunk handoff (short pool lock). Called inside the reentrancy guard.
bool switch_chunk_impl(Global& g, ThreadSlot* t) noexcept;
SVKT_NOINLINE bool switch_chunk(Global& g, ThreadSlot* t) noexcept {
    if (t->exit_hook_lost.load(std::memory_order_relaxed)) {
        t->exit_hook_lost.store(false, std::memory_order_relaxed);
        os::arm_thread_exit_hook(t);  // re-register the exit notification on the current fiber
    }
    const uint64_t t0 = now();
    const bool ok = switch_chunk_impl(g, t);
    const uint64_t dt = now() - t0;
    g.switch_count.fetch_add(1, std::memory_order_relaxed);
    atomic_max(g.switch_max_ticks, dt);
    if (static_cast<double>(dt) * g.ns_per_tick > 100000.0) g.switch_over_100us.fetch_add(1, std::memory_order_relaxed);
    return ok;
}
bool switch_chunk_impl(Global& g, ThreadSlot* t) noexcept {
    uint32_t got;
    bool low;
    {
        std::lock_guard<PoolMutex> lk(g.mu);
        close_writing_locked(g, t);
        got = pop_free_locked(g);
        if (got != kNone) make_writing_locked(g, t, got);
        low = g.free_count < g.reserve;
    }
    if (low) wake_service(g);
    if (got == kNone) {
        // Reserve exhausted (burst faster than the service thread): recycle one chunk ourselves.
        // Never blocks on a tier mutex (Wait::Try): if the service thread is demoting, the oldest
        // chunk of the last tier is dropped instead; bounded work (one chunk scan per tier).
        g.switch_self_recycle.fetch_add(1, std::memory_order_relaxed);
        got = obtain_chunk(g, 0, Wait::Try);
        if (got == kNone) return false;
        std::lock_guard<PoolMutex> lk(g.mu);
        make_writing_locked(g, t, got);
    }
    return true;
}

// Chunk switch for emit() (cold, out of line). Returns false if the record is lost (the reentrancy
// guard is then already released).
SVKT_NOINLINE bool emit_new_chunk(ThreadSlot* t, uint32_t size) noexcept {
    Global* g = G();
    if (!g || size > g->chunk_size || !switch_chunk(*g, t)) {
        ++t->seq;  // the lost record consumes a sequence number (visible as a gap)
        bump(t->n_dropped_no_chunk);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        t->in_write = 0;
        return false;
    }
    return true;
}

static_assert(offsetof(rec::Header, size) == 0 && offsetof(rec::Header, kind) == 2 && offsetof(rec::Header, seq_hi) == 3 &&
                  offsetof(rec::Header, flags) == 4 && offsetof(rec::Header, depth) == 6 &&
                  offsetof(rec::Header, seq_lo) == 8 && offsetof(rec::Header, loc) == 12,
              "emit_w() writes rec::Header as two little-endian words");

// Appends one record to the calling thread's current chunk (lock-free unless a chunk switch
// is needed). track = 0 means "the thread's own track" (field omitted). The body (body_len bytes:
// 8, 16 or 24) is passed as the words b0..b2, so it stays in registers.
SVKT_HOT_INLINE bool emit_w(ThreadSlot* t, proto::Rec kind, uint8_t level, uint16_t wflags, uint16_t depth, uint32_t loc,
                            uint64_t track, uint64_t b0, uint64_t b1, uint64_t b2, uint32_t body_len, const uint8_t* pl,
                            uint32_t pl_len) noexcept {
    if (t->in_write) [[unlikely]] {
        bump(t->n_dropped_reentrant);
        return false;
    }
    t->in_write = 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const uint32_t raw = rec::kHeaderSize + (track ? 8u : 0u) + body_len + pl_len;
    const uint32_t size = rec::align8(raw);
    uint32_t off = t->write_off;
    if (off + size > t->cap) [[unlikely]] {
        if (!emit_new_chunk(t, size)) return false;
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
    const uint16_t hflags = static_cast<uint16_t>((wflags & rec::kWireFlagMask) |
                                                  (static_cast<uint16_t>(level & 3) << rec::kLevelShift) |
                                                  (track ? rec::kHasTrack : 0));
    // rec::Header as two little-endian words (two stores instead of seven)
    const uint64_t w0 = static_cast<uint64_t>(size) | (static_cast<uint64_t>(kind) << 16) | (((seq >> 32) & 0xFF) << 24) |
                        (static_cast<uint64_t>(hflags) << 32) | (static_cast<uint64_t>(depth) << 48);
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
                          uint64_t track, const void* body, uint32_t body_len, const uint8_t* pl, uint32_t pl_len) noexcept {
    uint64_t w[3] = {0, 0, 0};
    std::memcpy(w, body, body_len);
    return emit_w(t, kind, level, wflags, depth, loc, track, w[0], w[1], w[2], body_len, pl, pl_len);
}

}  // namespace
uint32_t register_loc_nolock(Global& g, const char* name, const char* function, const char* file, uint32_t line,
                             uint32_t color, uint8_t level) noexcept;
namespace {

SVKT_NOINLINE uint32_t loc_id_slow(const SourceLoc& loc) noexcept {
    uint32_t id;
    // register under the loc-table mutex (double-checked)
    Global* g = G();
    if (!g) return 0;
    std::lock_guard<std::mutex> lk(g->locs.mu);
    id = loc.id.load(std::memory_order_relaxed);
    if (id) return id;
    id = register_loc_nolock(*g, loc.name, loc.function, loc.file, loc.line, loc.color,
                             static_cast<uint8_t>(loc.level));
    loc.id.store(id, std::memory_order_release);
    return id;
}

SVKT_HOT_INLINE uint32_t loc_id(const SourceLoc& loc) noexcept {
    const uint32_t id = loc.id.load(std::memory_order_acquire);
    if (id) [[likely]] return id;
    return loc_id_slow(loc);
}

inline bool level_on(uint8_t level) noexcept { return level >= g_gate.load(std::memory_order_relaxed); }

// Track field for non-zone events: the current context's track if it is not the thread's own.
inline uint64_t cur_track_field(ThreadSlot* t) noexcept {
    return t->cur == &t->ctx ? 0 : t->cur->track.load(std::memory_order_relaxed);
}

inline uint16_t clamp_depth(uint32_t d) noexcept { return d >= 0xFFFEu ? static_cast<uint16_t>(0xFFFE) : static_cast<uint16_t>(d); }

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
        track_field = z.track;
    } else {
        // Thread-context zone that ended elsewhere (crossed a co_await): don't touch ctx (the
        // owner may be changing it right now). Mark its open-stack entry instead (atomic, only if
        // the entry still holds this zone): readers stop reporting it as open, and the owner pops
        // it at its next zone begin or fiber entry (open_pop_xended), so later zones and fiber slices
        // are not one level deeper (and standalone flows do not bind to it).
        flags |= proto::flags::CrossContext;
        track_field = z.track;
        if (same_track && z.depth < c->open_cap) {
            uint64_t expected = z.t_begin;
            c->open[z.depth].t_begin.compare_exchange_strong(expected, z.t_begin | kOpenXEnd, std::memory_order_relaxed);
        }
    }
    emit_w(t, proto::Rec::Zone, z.level, flags, z.depth, z.loc, track_field, z.t_begin, t1, 0, 16, pl, pl_len);
}

}  // namespace

ThreadSlot* current_slot() noexcept { return slot_or_attach_quiet(); }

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
    begin_on(z, c, loc_id(loc), level, 1);
}

void zone_end(ZoneState& z) noexcept { end_common(z, nullptr, 0, 0); }

void zone_end_payload(ZoneState& z, const Payload& p) noexcept { end_common(z, p.buf, p.len, p.flags); }

void instant(const SourceLoc& loc, const Payload* p) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    uint64_t body[1] = {now()};
    emit(t, proto::Rec::Instant, level, p ? p->flags : 0, clamp_depth(t->cur->depth.load(std::memory_order_relaxed)), id,
         cur_track_field(t), body, 8, p ? p->buf : nullptr, p ? p->len : 0);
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
    emit(t, proto::Rec::Counter, level, p.flags, 0, id, cur_track_field(t), body, 16, p.buf, p.len);
}

namespace {
void message_impl(const SourceLoc& loc, std::string_view text, bool truncated) noexcept {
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
    emit(t, proto::Rec::Message, level, truncated ? proto::flags::Truncated : 0,
         clamp_depth(t->cur->depth.load(std::memory_order_relaxed)), id, cur_track_field(t), body, 16, pl,
         static_cast<uint32_t>(3 + n));
}
}  // namespace

void message(const SourceLoc& loc, std::string_view text) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    message_impl(loc, text, false);
}

void messagef(const SourceLoc& loc, const char* fmt, ...) noexcept {
    if (!level_on(static_cast<uint8_t>(loc.level))) return;
    char buf[kMaxMessageBytes + 1];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof buf, fmt ? fmt : "", ap);
    va_end(ap);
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
    message_impl(loc, sv, truncated);
}

void frame(const SourceLoc& loc) noexcept {
    const uint8_t level = static_cast<uint8_t>(loc.level);
    if (!level_on(level)) return;
    ThreadSlot* t = slot_or_attach();
    if (!t) return;
    const uint32_t id = loc_id(loc);
    uint64_t body[1] = {now()};
    emit(t, proto::Rec::Frame, level, 0, 0, id, cur_track_field(t), body, 8, nullptr, 0);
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
    emit(t, proto::Rec::Flow, level, 0, depth, id, cur_track_field(t), body, 24, nullptr, 0);
}

// Payload builders are inline in svkt.hpp; their constants must match the record format.
static_assert(kPlTagName == rec::TagName && kPlTagFlow == rec::TagFlow && kPlTagArg == rec::TagArg);
static_assert(kPlArgI64 == static_cast<uint8_t>(proto::ArgType::I64) &&
              kPlArgU64 == static_cast<uint8_t>(proto::ArgType::U64) &&
              kPlArgF64 == static_cast<uint8_t>(proto::ArgType::F64) &&
              kPlArgBool == static_cast<uint8_t>(proto::ArgType::Bool) &&
              kPlArgStr == static_cast<uint8_t>(proto::ArgType::StrInline));
static_assert(kPlTruncated == proto::flags::Truncated);

// ---------------------------------------------------------------------------------------
// Fibers
// ---------------------------------------------------------------------------------------
static_assert(sizeof(Context) <= 64, "Fiber::fallback_ too small for Context");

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
}  // namespace

}  // namespace svkt::detail

namespace svkt {
using detail::G;
using namespace detail;

Fiber::Fiber(std::string_view name) noexcept { create(name, 0); }
Fiber::Fiber(std::string_view name, uint64_t parent_track) noexcept { create(name, parent_track); }

void Fiber::create(std::string_view name, uint64_t parent_track) noexcept {
    Global* g = G();
    if (!g || g_gate.load(std::memory_order_relaxed) == 0xFF) return;  // inert
    ThreadSlot* t = detail::slot_or_attach_quiet();
    uint64_t id;
    if (t) {
        if (t->fiber_next == t->fiber_end) {
            uint64_t b = g->next_fiber_block.fetch_add(64, std::memory_order_relaxed);
            t->fiber_next = b;
            t->fiber_end = b + 64;
        }
        id = t->fiber_next++;
    } else {
        id = g->next_fiber_block.fetch_add(1, std::memory_order_relaxed);
    }
    track_ = kFiberTrackBit | id;
    if (!parent_track && t) parent_track = t->cur->track.load(std::memory_order_relaxed);
    const uint64_t t_create = now();

    const uint32_t n = g->max_fibers;
    const uint32_t probes = std::min(kFiberProbe, n);
    for (uint32_t i = 0; i < probes; ++i) {
        const uint32_t idx = static_cast<uint32_t>((id + i) % n);
        FiberEntry& e = g->fibers[idx];
        uint32_t st = e.state.load(std::memory_order_relaxed);
        if (st != FiberFree && st != FiberEnded) continue;
        if (!e.state.compare_exchange_strong(st, FiberClaiming, std::memory_order_acq_rel)) continue;
        fiber_meta_begin(e);
        e.track.store(track_, std::memory_order_relaxed);
        e.parent.store(parent_track, std::memory_order_relaxed);
        e.t_create.store(t_create, std::memory_order_relaxed);
        e.t_end.store(0, std::memory_order_relaxed);
        fiber_store_name(e, name);
        ctx_reset(&e.ctx, track_);
        fiber_meta_end(e);
        e.state.store(FiberAlive, std::memory_order_release);
        ctx_ = &e.ctx;
        entry_ = idx;
        g->alive_fibers.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Table full around this id: private context without open-zone tracking.
    Context* c = new (fallback_) Context();
    c->kind = CtxKind::Fiber;
    c->track.store(track_, std::memory_order_relaxed);
    ctx_ = c;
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
    detail::fiber_destroyed(ctx_);
    if (entry_ != 0xFFFFFFFFu) {
        FiberEntry& e = g->fibers[entry_];
        fiber_meta_begin(e);
        e.t_end.store(now(), std::memory_order_relaxed);
        fiber_meta_end(e);
        e.state.store(FiberEnded, std::memory_order_release);
        g->alive_fibers.fetch_sub(1, std::memory_order_relaxed);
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
        emit(t, proto::Rec::FiberSlice, proto::kLevelNormal, 0, clamp_depth(zombies[i].depth), 0, 0, zb, 24, nullptr, 0);
    }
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
    std::lock_guard<std::mutex> lk(g->locs.mu);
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
        info.kind = proto::TrackKind::Fiber;
        const uint64_t id = track & ~kFiberTrackBit;
        const uint32_t n = g.max_fibers;
        const uint32_t probes = std::min(kFiberProbe, n);
        for (uint32_t i = 0; i < probes && !info.known; ++i) {
            FiberEntry& e = g.fibers[static_cast<uint32_t>((id + i) % n)];
            for (int attempt = 0; attempt < 16; ++attempt) {
                const uint32_t s1 = e.meta_seq.load(std::memory_order_acquire);
                if (s1 & 1u) {
                    std::this_thread::yield();
                    continue;
                }
                const uint64_t tr = e.track.load(std::memory_order_relaxed);
                const uint64_t parent = e.parent.load(std::memory_order_relaxed);
                const uint64_t tc = e.t_create.load(std::memory_order_relaxed);
                const uint64_t te = e.t_end.load(std::memory_order_relaxed);
                char name[49] = {};
                for (int w = 0; w < 6; ++w) {
                    uint64_t v = e.name_words[w].load(std::memory_order_relaxed);
                    std::memcpy(name + w * 8, &v, 8);
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                if (e.meta_seq.load(std::memory_order_relaxed) != s1) continue;
                if (tr == track) {
                    info.known = true;
                    info.parent = parent;
                    info.t_create = tc;
                    info.ended = te != 0;
                    info.t_end = te;
                    name[48] = '\0';
                    info.name = name;
                }
                break;
            }
        }
        if (!info.known) {
            std::snprintf(buf, sizeof buf, "fiber %llu", static_cast<unsigned long long>(id));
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
            info.t_create = s.t_create;
            info.ended = s.state.load(std::memory_order_relaxed) == SlotState::Exited;
            info.t_end = s.t_exit;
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

void service_main(Global* g) {
    os::set_current_thread_name("svkt-service");
    // Above the application threads it serves: a service thread preempted by busy application
    // threads stops refilling the reserve, and they then recycle (or drop) chunks themselves.
    os::raise_current_thread_priority();
    // The service thread never records events; mark it so accidental instrumentation is a no-op.
    tls.state = TlsDead;
    uint64_t next_clock = clk::monotonic_ns() + clk::ClockLog::kPeriodNs;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g->svc_mu);
            g->svc_cv.wait_for(lk, std::chrono::milliseconds(2), [g] { return g->svc_wake || g->svc_stop; });
            if (g->svc_stop) break;
            g->svc_wake = false;
        }
        g->svc_wake_hint.store(false, std::memory_order_release);
        if (!g->svc_paused.load(std::memory_order_relaxed)) maintain_tiers(*g);
        const uint64_t m = clk::monotonic_ns();
        if (m >= next_clock) {
            g->clock_log.add_periodic(clk::take_sample());
            next_clock += clk::ClockLog::kPeriodNs;
            if (next_clock <= m) next_clock = m + clk::ClockLog::kPeriodNs;
        }
    }
    g->svc_running.store(false, std::memory_order_release);
}

// Caller holds init_mutex().
bool start_service(Global* g) {
    if (g->service.joinable()) return true;  // still running (a concurrent stop gave up waiting)
    {
        std::lock_guard<std::mutex> lk(g->svc_mu);
        g->svc_stop = false;
        g->svc_wake = false;
    }
    g->svc_running.store(true, std::memory_order_release);
    try {
        g->service = std::thread(service_main, g);
    } catch (...) {
        g->svc_running.store(false);
        return false;
    }
    g->svc_stop_claimed.store(false, std::memory_order_release);
    return true;
}

// Called by shutdown() (under init_mutex()) and by the atexit handler (without it: another thread
// may hold it forever during process teardown). Exactly one caller joins or detaches the thread.
// Returns true if the service thread is known to be finished (joined) afterwards.
bool stop_service(Global* g, int timeout_ms) {
    if (g->svc_stop_claimed.exchange(true, std::memory_order_acq_rel)) return !g->service.joinable() && !g->svc_running.load();
    if (!g->service.joinable()) return true;
    // Windows, library in a DLL, process exit: ExitProcess terminated the thread before the atexit
    // handlers run (it may even have held svc_mu): nothing to wait for or notify.
    bool gone = os::thread_terminated(g->service);
    if (!gone) {
        {
            std::lock_guard<std::mutex> lk(g->svc_mu);
            g->svc_stop = true;
        }
        g->svc_cv.notify_all();
    }
    // Bounded wait (atexit inside a DLL must not join under the loader lock indefinitely).
    const uint64_t deadline = clk::monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
    while (!gone && g->svc_running.load(std::memory_order_acquire) && clk::monotonic_ns() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        gone = os::thread_terminated(g->service);
    }
    if (gone || !g->svc_running.load(std::memory_order_acquire)) {
        g->service.join();
        return true;
    }
    g->service.detach();
    return false;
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
    os::free_pages(g->pool, g->pool_bytes);
    delete[] g->chunks;
    delete[] g->free_stack;
    delete[] g->slots;
    delete[] g->exited_q;
    delete[] g->grave;
    delete[] g->fibers;
    delete[] g->locs.entries;
    delete[] g->locs.arena;
    delete g;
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
    const bool service_joined = stop_service(g, 500);
#if defined(_WIN32)
    // Windows DLL: this runs at FreeLibrary (no library thread can run then: std::thread pins the
    // module while its threads live) or at process exit after the OS terminated all other threads.
    // Either way nothing uses the tracer any more: free it, so a plugin that is loaded and
    // unloaded repeatedly does not leak a whole pool per cycle. (Executables never free: other
    // threads keep recording until the process ends. POSIX shared objects neither: atexit
    // handlers of a shared object also run at exit() while other threads still record.)
    // server_release() frees the server instances first, and only if none of their threads can
    // still run (they use g).
    if (in_module && service_joined && server_release()) release_global(g);
#else
    (void)service_joined;
#endif
}

uint8_t gate_for(const Global& g, Level l) {
    return std::max<uint8_t>(static_cast<uint8_t>(l), g.tiers[0].min_level);
}

// ---------------------------------------------------------------------------------------
// fork() (POSIX): every library mutex is held across fork() so the child never inherits one
// locked by a thread that does not exist there. The child has neither the service nor the server
// thread and shares the parent's instance id: tracing is disabled in it for good (init() fails).
// ---------------------------------------------------------------------------------------
std::atomic<bool> g_forked_child{false};

#if !defined(_WIN32)
// Lock order: init mutex, tier mutexes (increasing), loc table, service mutex, clock log, pool.
void atfork_prepare() noexcept {
    init_mutex().lock();
    Global* g = G();
    if (!g) return;
    for (uint32_t k = 0; k < g->ntiers; ++k) g->tiers[k].mu.lock();
    g->locs.mu.lock();
    g->svc_mu.lock();
    g->clock_log.fork_mutex().lock();
    g->mu.lock();
}
void atfork_release() noexcept {
    Global* g = G();
    if (g) {
        g->mu.unlock();
        g->clock_log.fork_mutex().unlock();
        g->svc_mu.unlock();
        g->locs.mu.unlock();
        for (uint32_t k = g->ntiers; k-- > 0;) g->tiers[k].mu.unlock();
    }
    init_mutex().unlock();
}
void atfork_parent() noexcept { atfork_release(); }
void atfork_child() noexcept {
    Global* g = G();
    if (g) {
        g->mu.reset_waiters_after_fork();
        g_forked_child.store(true, std::memory_order_relaxed);
        g_gate.store(0xFF, std::memory_order_relaxed);
        // The service and server threads do not exist here: never join or stop them.
        g->server_started.store(false, std::memory_order_relaxed);
        g->svc_stop_claimed.store(true, std::memory_order_relaxed);
        g->svc_running.store(false, std::memory_order_relaxed);
    }
    atfork_release();
}
#endif

}  // namespace

SlowPathStats slow_path_stats() noexcept {
    SlowPathStats st{};
    if (Global* g = G()) {
        st.switches = g->switch_count.load(std::memory_order_relaxed);
        st.self_recycles = g->switch_self_recycle.load(std::memory_order_relaxed);
        st.chunks_dropped = g->chunks_dropped.load(std::memory_order_relaxed);
        st.over_100us = g->switch_over_100us.load(std::memory_order_relaxed);
        st.max_switch_ns = static_cast<double>(g->switch_max_ticks.load(std::memory_order_relaxed)) * g->ns_per_tick;
    }
    return st;
}

void reset_slow_path_stats() noexcept {
    if (Global* g = G()) {
        g->switch_count.store(0);
        g->switch_self_recycle.store(0);
        g->switch_max_ticks.store(0);
        g->switch_over_100us.store(0);
    }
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
    if (!g || !t) return;
    std::lock_guard<PoolMutex> lk(g->mu);
    close_writing_locked(*g, t);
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
        if (g->cfg.enable_server && server_start(*g)) g->server_started.store(true);
        return true;
    }

    Config cfg = cfg_in;
    cfg.chunk_size = std::clamp<uint32_t>(cfg.chunk_size, 4096u, 1u << 20) & ~63u;
    if (cfg.tiers.empty()) cfg.tiers.push_back({64ull << 20, Level::Detail});
    if (cfg.tiers.size() > kMaxTiers) cfg.tiers.resize(kMaxTiers);
    for (size_t k = 1; k < cfg.tiers.size(); ++k)
        if (cfg.tiers[k].min_level < cfg.tiers[k - 1].min_level) cfg.tiers[k].min_level = cfg.tiers[k - 1].min_level;
    cfg.max_threads = std::clamp<uint32_t>(cfg.max_threads, 1u, kMaxThreadsLimit - 1);
    cfg.max_fibers = std::clamp<uint32_t>(cfg.max_fibers, 1u, 1u << 22);
    cfg.reserve_chunks = std::max<uint32_t>(cfg.reserve_chunks, 2u);
    if (cfg.process_name.empty()) cfg.process_name = os::executable_name();

    g = new (std::nothrow) Global;
    if (!g) return false;
    try {
        g->cfg = cfg;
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
        if (total >= 0xFFFFFFF0ull) return false;
        g->nchunks = static_cast<uint32_t>(total);
        g->reserve = cfg.reserve_chunks;
        g->pool_bytes = static_cast<size_t>(total) * cfg.chunk_size;
        g->pool = static_cast<uint8_t*>(os::alloc_pages(g->pool_bytes));
        if (!g->pool) return false;
        std::memset(g->pool, 0, g->pool_bytes);  // write-touch every page now (no faults later)
        if (cfg.lock_memory) g->memory_locked = os::lock_pages(g->pool, g->pool_bytes);

        g->chunks = new ChunkHdr[g->nchunks];
        g->free_stack = new uint32_t[g->nchunks];
        for (uint32_t i = 0; i < g->nchunks; ++i) g->free_stack[i] = g->nchunks - 1 - i;
        g->free_count = g->nchunks;
        g->free_count_pub.store(g->nchunks);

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
        for (uint32_t i = 0; i < g->max_fibers; ++i) {
            FiberEntry& e = g->fibers[i];
            e.ctx.kind = CtxKind::Fiber;
            e.ctx.open = e.open;
            e.ctx.open_cap = kOpenStackDepth;
        }

        g->locs.cap = 32768;
        g->locs.entries = new LocEntry[g->locs.cap];
        g->locs.arena_cap = 4u << 20;
        g->locs.arena = new char[g->locs.arena_cap];
    } catch (...) {
        return false;  // g leaked deliberately (never destroyed)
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
        clk::Sample s0 = clk::take_sample();
        g->clock_domain = os::clock_domain_id(s0.real_ns, s0.mono_ns);
        g->clock_log.set_init(s0);
    } catch (...) {
    }

    os::install_thread_exit_hook(&on_thread_exit);
    g_global.store(g, std::memory_order_release);
    g->overflow_loc = register_loc("<svkt: source location table full>", "", "", 0, 0, 0);
    static bool atexit_registered = false;
    if (!atexit_registered) {
        atexit_registered = true;
        std::atexit(&at_exit_handler);
#if !defined(_WIN32)
        pthread_atfork(&atfork_prepare, &atfork_parent, &atfork_child);
#endif
    }
    if (!start_service(g)) return false;
    g_gate.store(gate_for(*g, cfg.min_level), std::memory_order_release);
    if (cfg.enable_server && server_start(*g)) g->server_started.store(true);
    return true;
}

void shutdown() {
    std::lock_guard<std::mutex> lk(init_mutex());
    Global* g = G();
    if (!g) return;
    g_gate.store(0xFF, std::memory_order_release);
    if (g->server_started.exchange(false)) server_stop();
    stop_service(g, 5000);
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
        std::lock_guard<PoolMutex> lk(g->mu);
        std::memcpy(t->name, buf, sizeof buf);
        ++t->name_version;
    }
}

void register_thread(std::string_view name) {
    if (!name.empty()) set_thread_name(name);
    (void)slot_or_attach_quiet();
}

uint64_t new_flow_id() {
    static std::atomic<uint64_t> fallback{0};
    uint64_t counter;
    ThreadSlot* t = tls.slot;
    if (!t && tls.state == TlsUninit && G() && g_gate.load(std::memory_order_relaxed) != 0xFF) t = attach_slow(false);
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
    s.chunks_free = g->free_count_pub.load(std::memory_order_relaxed);
    s.threads = g->active_threads.load(std::memory_order_relaxed);
    s.fibers = g->alive_fibers.load(std::memory_order_relaxed);
    ServerStatus ss = server_status();
    s.client_connected = ss.client_connected;
    s.port = ss.port;
    s.events_streamed = ss.events_streamed;
    s.events_dropped_stream = ss.events_dropped_stream;
    s.memory_locked = g->memory_locked;
    return s;
}

}  // namespace svkt
