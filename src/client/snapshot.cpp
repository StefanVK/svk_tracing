#include "snapshot.hpp"

#include "platform.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace svkt::detail {

void* snap_alloc_pages(size_t bytes) noexcept { return os::alloc_pages(bytes); }
void snap_free_pages(void* p, size_t bytes) noexcept { os::free_pages(p, bytes); }

namespace {

// Per source thread: sorted, merged, inclusive seq ranges already taken into the snapshot.
class SeqDedup {
public:
    bool seen(uint64_t src, uint64_t seq) const {
        auto it = committed_.find(src);
        if (it == committed_.end()) return false;
        const auto& r = it->second;
        // first range with lo > seq, step back one
        auto ub = std::upper_bound(r.begin(), r.end(), seq,
                                   [](uint64_t v, const std::pair<uint64_t, uint64_t>& x) { return v < x.first; });
        if (ub == r.begin()) return false;
        --ub;
        return seq >= ub->first && seq <= ub->second;
    }
    // Forgets seqs [lo, hi] of src (records dropped from the snapshot again, see take_snapshot).
    void remove(uint64_t src, uint64_t lo, uint64_t hi) {
        auto it = committed_.find(src);
        if (it == committed_.end()) return;
        std::vector<std::pair<uint64_t, uint64_t>> kept;
        kept.reserve(it->second.size() + 1);
        for (const auto& x : it->second) {
            if (x.second < lo || x.first > hi) {
                kept.push_back(x);
                continue;
            }
            if (x.first < lo) kept.push_back({x.first, lo - 1});
            if (x.second > hi) kept.push_back({hi + 1, x.second});
        }
        it->second.swap(kept);
    }
    void add(uint64_t src, uint64_t seq) {
        if (!pending_.empty()) {
            Pending& p = pending_.back();
            if (p.src == src && p.hi + 1 == seq) {
                p.hi = seq;
                return;
            }
        }
        pending_.push_back({src, seq, seq});
    }
    // Merges pending ranges (taken from the chunk just processed) into the committed set.
    void commit() {
        if (pending_.empty()) return;
        std::vector<uint64_t> touched;
        for (const Pending& p : pending_) {
            committed_[p.src].push_back({p.lo, p.hi});
            touched.push_back(p.src);
        }
        pending_.clear();
        std::sort(touched.begin(), touched.end());
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
        for (uint64_t src : touched) {
            auto& r = committed_[src];
            std::sort(r.begin(), r.end());
            size_t w = 0;
            for (size_t i = 1; i < r.size(); ++i) {
                if (r[i].first <= r[w].second + 1) r[w].second = std::max(r[w].second, r[i].second);
                else r[++w] = r[i];
            }
            r.resize(w + 1);
        }
    }

private:
    struct Pending {
        uint64_t src, lo, hi;
    };
    std::unordered_map<uint64_t, std::vector<std::pair<uint64_t, uint64_t>>> committed_;
    std::vector<Pending> pending_;
};

struct Range {
    uint64_t lo = ~0ull, hi = 0;
    void add(uint64_t t) {
        if (t < lo) lo = t;
        if (t > hi) hi = t;
    }
    bool empty() const { return lo > hi; }
};

class Collector {
public:
    Collector(Global& g, Snapshot& out) : g_(g), out_(out) { tmp_.resize(g.chunk_size); }

    // Copies one chunk's bytes (if still the listed generation) into the scratch buffer.
    // Returns the byte count, or kNone if the chunk was recycled meanwhile.
    uint32_t fetch(const ChunkRef& ref, ChunkInfo& info) { return copy_chunk(g_, ref, 0, tmp_.data(), &info); }

    // Appends the non-duplicate records of the fetched bytes to dst.
    void take(uint32_t n, const ChunkInfo& info, uint8_t source, std::vector<SnapChunk>& dst) {
        SnapChunk sc;
        sc.tier = info.tier;  // tier at copy time (the chunk may have moved since listing)
        sc.source = source;
        sc.owner_track = info.owner_track;
        sc.bytes.reserve(n);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            if (!rec::decode(tmp_.data() + off, n - off, info.owner_track, v)) break;
            off += v.size;
            if (dedup_.seen(v.src, v.seq)) {
                ++out_.duplicates;
                continue;
            }
            dedup_.add(v.src, v.seq);
            sc.bytes.insert(sc.bytes.end(), v.raw, v.raw + v.size);
        }
        dedup_.commit();
        if (!sc.bytes.empty()) dst.push_back(std::move(sc));
    }

    // Forgets the records of c (they are dropped from the snapshot and may be taken again from
    // where they are now).
    void forget(const SnapChunk& c) {
        rec::View v;
        uint64_t src = 0, lo = 0, hi = 0;
        bool run = false;
        for (size_t off = 0; off < c.bytes.size();) {
            if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
            off += v.size;
            if (run && v.src == src && v.seq == hi + 1) {
                hi = v.seq;
                continue;
            }
            if (run) dedup_.remove(src, lo, hi);
            run = true;
            src = v.src;
            lo = hi = v.seq;
        }
        if (run) dedup_.remove(src, lo, hi);
    }

    static uint64_t key(uint64_t src, uint32_t tier) { return (src << 4) | tier; }

private:
    Global& g_;
    Snapshot& out_;
    std::vector<uint8_t> tmp_;
    SeqDedup dedup_;
};

}  // namespace

// Writing chunk of slot i (pool lock held), validated: kNone unless the chunk is still that
// thread's writing chunk. A writer closes its chunk (closed-list push) before it un-publishes
// ThreadSlot::chunk, so the slot may still name a chunk that was drained, recycled and re-opened
// by another writer without the lock meanwhile (core.hpp). A drained chunk's state (Closed / Free
// / Recycling) was written by an earlier pool-lock holder, so it is seen here; a re-opened chunk
// has state Writing from its new writer's release store, published after its new owner_track.
uint32_t writing_chunk_locked(const Global& g, uint32_t i, uint32_t* gen, uint64_t* owner) noexcept {
    const ThreadSlot& s = g.slots[i];
    const uint32_t c = s.chunk.load(std::memory_order_acquire);
    if (c == kNone) return kNone;
    const ChunkHdr& h = g.chunks[c];
    if (h.state.load(std::memory_order_acquire) != ChunkState::Writing) return kNone;
    const uint64_t ot = h.owner_track.load(std::memory_order_relaxed);
    if (ot != s.ctx.track.load(std::memory_order_relaxed)) return kNone;
    *gen = h.generation.load(std::memory_order_relaxed);
    if (owner) *owner = ot;
    return c;
}

// All listings reserve their worst case before taking the pool lock: no allocation under it.
std::vector<ChunkRef> list_writing(Global& g) {
    std::vector<ChunkRef> v;
    v.reserve(g.max_threads);
    // Slot ranges of 256 per pool-lock hold (max_threads can be large).
    for (uint32_t base = 0;; base += 256) {
        BulkLock lk(g.mu);
        const uint32_t lim = std::min(g.next_unused, g.max_threads);
        if (base >= lim) break;
        const uint32_t end = std::min(lim, base + 256u);
        for (uint32_t i = base; i < end; ++i) {
            uint32_t gen = 0;
            const uint32_t c = writing_chunk_locked(g, i, &gen, nullptr);
            if (c != kNone) v.push_back({c, gen});
        }
    }
    return v;
}

// Lists a tier FIFO oldest -> newest in batches (at most 256 FIFO entries visited per pool-lock
// hold, fewer when an application thread waits) so the pool lock is never held for long. Between
// batches the walk continues after the last visited chunk if it is still in this FIFO (same
// generation and tier); otherwise it was recycled/moved, which happens oldest first, so the walk
// restarts at the head and skips chunks already listed. Skipped chunks count as visited, and the
// whole walk is bounded (a FIFO that keeps changing under the walk ends the listing early).
std::vector<ChunkRef> list_fifo(Global& g, uint32_t tier, ChunkRef* demo, bool urgent) {
    if (demo) *demo = {kNone, 0};
    std::vector<ChunkRef> v;
    v.reserve(g.nchunks);
    std::vector<uint32_t> listed_gen;  // idx -> generation listed (after a restart only)
    bool restarted = false;
    uint32_t cur = kNone;
    uint32_t anchor = kNone, anchor_gen = 0;    // last visited chunk
    uint64_t budget = 4ull * g.nchunks + 1024;  // total visits
    for (;;) {
        bool restart_needed = false;
        {
            if (urgent) g.mu.lock_urgent();
            else g.mu.lock_bulk();
            std::lock_guard<PoolMutex> lk(g.mu, std::adopt_lock);
            if (anchor == kNone) {
                cur = g.tiers[tier].head;
            } else {
                const ChunkHdr& a = g.chunks[anchor];
                if (a.generation.load(std::memory_order_relaxed) == anchor_gen &&
                    a.state.load(std::memory_order_relaxed) == ChunkState::Closed && a.tier == tier) {
                    cur = a.next;
                } else if (!restarted) {
                    restart_needed = true;  // build the skip table outside the lock, then restart
                } else {
                    cur = g.tiers[tier].head;
                }
            }
            if (!restart_needed) {
                for (int n = 0; n < 256 && cur != kNone && v.size() < g.nchunks && budget > 0; ++n) {
                    --budget;
                    const uint32_t gen = g.chunks[cur].generation.load(std::memory_order_relaxed);
                    anchor = cur;
                    anchor_gen = gen;
                    if (!restarted || listed_gen[cur] != gen) {
                        if (restarted) listed_gen[cur] = gen;
                        v.push_back({cur, gen});
                    }
                    cur = g.chunks[cur].next;
                    if (g.mu.app_waiting()) break;
                }
            }
            if (demo) {  // in the same hold as the batch that ends the walk: one consistent cut
                const uint32_t d = g.tiers[tier].demo;
                *demo = {d, d == kNone ? 0u : g.chunks[d].generation.load(std::memory_order_relaxed)};
            }
        }
        if (restart_needed) {
            restarted = true;
            listed_gen.assign(g.nchunks, 0xFFFFFFFFu);
            for (const ChunkRef& r : v) listed_gen[r.idx] = r.gen;
            // next iteration: anchor check fails again (or not) and walks from the head
            continue;
        }
        if (cur == kNone || v.size() >= g.nchunks || budget == 0) break;
    }
    return v;
}

uint32_t copy_chunk(Global& g, const ChunkRef& ref, uint32_t from, uint8_t* dst, ChunkInfo* info) {
    ChunkInfo local;
    if (!info) info = &local;
    if (!pin_chunk(g, ref.idx, ref.gen, info)) return kNone;
    uint32_t n = std::min(g.chunks[ref.idx].committed.load(std::memory_order_acquire), g.chunk_size);
    if (from > n) from = n;
    std::memcpy(dst, chunk_data(g, ref.idx) + from, n - from);
    unpin_chunk(g, ref.idx);
    return n - from;
}

bool demo_chunk(Global& g, uint32_t tier, ChunkRef& out) {
    BulkLock lk(g.mu);
    uint32_t c = g.tiers[tier].demo;
    if (c == kNone) return false;
    out = {c, g.chunks[c].generation.load(std::memory_order_relaxed)};
    return true;
}

bool take_snapshot(Snapshot& out) {
    Global* gp = G();
    if (!gp) return false;
    Global& g = *gp;
    out = Snapshot{};

    // 1. Open zones first: a zone that ends while the chunks are copied then appears both as
    //    OpenZone and Zone (consumers/encoder resolve that) instead of not at all.
    for (uint32_t i = 0; i < g.max_threads; ++i) {
        ThreadSlot& s = g.slots[i];
        if (s.state.load(std::memory_order_relaxed) != SlotState::Active) continue;
        read_open_zones(&s.ctx, out.open_zones);
    }
    // Fibers alive now: open zones, and their metadata (DESIGN 1.8) for a fiber that ends while the
    // chunks are copied and whose entry is reused before step 3b.
    for (uint32_t i = 0; i < g.max_fibers; ++i) {
        if (g.fiber_state[i].load(std::memory_order_acquire) != FiberAlive) continue;
        read_open_zones(&g.fibers[i].ctx, out.open_zones);
        FiberMetaRead m;
        if (read_fiber_entry(g, i, m) != FiberRead::Absent && m.alive) out.fibers_at_start.push_back(m);
    }

    // 2. Chunks, in data-flow order: W, F0, D1, F1, D2, F2, ...
    //    For k >= 1:
    //    * Barrier: tier k's mutex is acquired (and released) first. Every demotion into tier k
    //      (reclaim_step phase 2) holds it from taking its source chunk out of F(k-1) until all
    //      qualifying records are appended, so a chunk taken before the F(k-1) listing (hence
    //      neither listed nor copied) has all its records in tier k after the barrier.
    //    * Cut: the identity of D(k) is read in the same pool-lock hold as the last batch of the
    //      F(k) listing, so D(k) holds the records newer than every listed chunk. (Copying D(k)
    //      first and listing later lets F(k) churn in between: a D(k) chunk closed after the
    //      copy could be recycled before the listing, a silent hole.) Demotion appends to D(k)
    //      and closes it in order, so later appends only add newer records. If D(k) itself was
    //      recycled before it could be copied, the listed chunks (older) are aged like below.
    //    A listed F(k) chunk that can no longer be copied was recycled: its records below tier
    //    k+1's min_level (all of them in the last tier) are gone. Recycling normally takes the
    //    oldest chunk, but skips one a reader (this or an earlier snapshot, the streamer) has
    //    pinned, so older chunks can survive in front of a recycled one: during this walk (the
    //    copy fails), or before the listing (TierState::gap_seq: chunks closed before it precede
    //    a hole). Such chunks would leave a silent hole inside tier k, so they are aged in the
    //    snapshot exactly as recycling would have done: records qualifying for tier k+1 are kept
    //    as tier k+1 data, the others dropped (age_out()).
    //    Early copies of tier 0: the copies of the writing chunks (W), taken before F(0) is listed.
    //    Their place in tier 0's order is where their source chunk is at the listing:
    //    * listed in F(0) (closed meanwhile): that place; they are aged with the chunks there;
    //    * still writing, or closed after the listing passed the FIFO tail: newer than everything
    //      listed; kept;
    //    * left tier 0 before the listing without being listed (recycled: new generation, or moved
    //      whole into tier 1 with the same one): aged at once (filled, closed and demoted or moved
    //      while the snapshot copied the other W chunks: overload; the thread's next chunks may have
    //      been demoted, losing records below tier 1's min_level, while still newer ones are listed).
    //    Copies aged into tier k >= 1 (aged[k], from tier k-1) are resolved by tier k's staleness
    //    decision instead (below); those it keeps had their source chunk in tier k-1 at the cut,
    //    so they are newer than everything listed in tier k and stay as they are.
    //    Staleness at tier k's cut (k >= 1). Copies taken from tier k-1 (F(k-1), D(k-1), W for
    //    k = 1) and the copies aged into tier k (aged[k]) predate tier k's cut. A copy's source
    //    chunk "left tier k-1 by the cut" if, at the cut, it was recycled (new generation), listed
    //    in F(k) with the copied generation (moved whole into tier k), or closed in a tier past k
    //    (moved whole on). Such a copy is stale: dropped and un-deduplicated, so that its records
    //    are taken from where they are at the cut, if still retained:
    //    * a copy taken from tier k-1, only if tier k removed chunks since before the copy: tier k
    //      may then already have discarded records newer than the copy but older than the cut (a
    //      tier that turns over entirely while the snapshot runs). If tier k removed nothing, every
    //      such copy is kept, whichever way its source left: recycling and moving whole both take
    //      tier k-1's head, so the sources that left by the cut are the oldest, and dropping only
    //      some of them (say a chunk moved whole into tier k, but not the older chunk demoted
    //      before it) would leave an older copy in tier k-1 while the newer chunk's records sit in
    //      tier k only, where they can still vanish from the snapshot (its copy fails, or it is aged
    //      or stale later): tier k-1's range would span them. A copy whose source is listed in F(k)
    //      must not stay in tier k-1 while a successor is re-taken from tier k either: with tier k
    //      having removed a chunk, both are stale.
    //    * a copy aged into tier k, always: it holds only records that qualify for tier k, which
    //      the source's recycling demoted into tier k, or lost. Kept, it would stand in for records
    //      that the copies of tier k (D(k), F(k)) skip as duplicates: it could neither be aged at
    //      their real place when a tier-k chunk fails (they would vanish from the snapshot while the
    //      pool still holds them) nor be re-checked at tier k+1's cut, where only copies taken from
    //      tier k are (a tier-k chunk holding the thread's records after it could leave for tier k+1
    //      and be re-taken there, leaving this older copy in tier k, so tier k would claim the span
    //      whose records tier k+1 discarded). Dropping it gives up records the pool no longer has
    //      only if the source was dropped without demotion or lost records mid-demotion: accounted
    //      (t_lost, Global::pending), an under-claim. (Not for a multi-source chunk larger than
    //      kAppDemoteMaxBytes that an application thread drops: like that drop itself, see
    //      reclaim_step, it is not accounted per thread; never with the default chunk size.)
    //    Out-of-order recycling (behind a pinned head: reclaim_step phase 1, reclaim_drop) breaks
    //    the head-first order: a stale copy can have kept copies of tier k-1 older than it, which
    //    would span its records from tier k-1. Those are aged instead (into tier k, like the
    //    predecessors of a failed copy; their sources are still in tier k-1).
    //    Where each source is, is read in the same hold of tier k's mutex as the barrier and the cut:
    //    every recycled source has finished its demotion, so its records are in the cut, and no
    //    demotion into tier k, nor a move into it, runs between the decision and the cut.
    //    Residual: a copy kept because tier k removed nothing also stands in for records that tier
    //    k's copies skip, and is not re-checked at tier k+1's cut. That is harmless while the
    //    thread's records newer than it are held by later kept copies (then none of them is re-taken
    //    from tier k+1 as newer data); a W copy whose chunk's successors were demoted before tier
    //    1's cut (tier 0 turned over completely during the snapshot) can break that. A source that
    //    left only after the cut does not make its copy stale either (its records entered tier k
    //    after the cut, newer than everything listed).
    struct Piece {
        SnapChunk sc;
        ChunkRef src;           // pool chunk it was copied from
        uint32_t src_tier = 0;  // the tier that chunk belonged to when copied
        uint32_t order = 0;     // place in that tier's order: listing index (D, unlisted W: after all)
    };
    auto ref_key = [](const ChunkRef& r) { return (static_cast<uint64_t>(r.idx) << 32) | r.gen; };
    Collector col(g, out);
    std::vector<Piece> writing, fifo[kMaxTiers], demo[kMaxTiers], aged[kMaxTiers];
    uint64_t removed_base[kMaxTiers] = {};  // [k]: tiers[k].removed before the first copy from tier k-1
    const uint32_t last = g.ntiers - 1;
    auto removed_count = [&](uint32_t k) { return g.tiers[k].removed.load(std::memory_order_relaxed); };
    auto gap_seq = [&](uint32_t k) {
        BulkLock lk(g.mu);
        return g.tiers[k].gap_seq;
    };
    // Records the snapshot itself ages out (see age_out): per (src, tier) the end-time range of
    // those not qualifying for tier k+1 (like discards on entry to k+1), and per src the newest
    // record aged out of the last tier (like ThreadSlot::t_lost). Used for TierCoverage.
    std::unordered_map<uint64_t, Range> aged_discard;  // key(src, k+1)
    std::unordered_map<uint64_t, uint64_t> aged_lost;  // src -> newest end time
    auto note_lost = [&](uint64_t src, uint64_t t) {
        uint64_t& l = aged_lost[src];
        if (t > l) l = t;
    };
    // Copies chunk r (of tier src_tier, at `order` in that tier's order) into dst. False if it was
    // recycled meanwhile.
    auto copy_piece = [&](const ChunkRef& r, uint8_t source, uint32_t src_tier, uint32_t order, std::vector<Piece>& dst,
                          ChunkInfo* info_out) {
        ChunkInfo info;
        const uint32_t n = col.fetch(r, info);
        if (info_out) *info_out = info;
        if (n == kNone) {
            ++out.chunks_missed;
            return false;
        }
        std::vector<SnapChunk> one;
        col.take(n, info, source, one);
        if (!one.empty()) dst.push_back(Piece{std::move(one[0]), r, src_tier, order});
        return true;
    };
    // Ages one copied piece of tier k as recycling would have done (see age_out).
    auto age_piece = [&](uint32_t k, const Piece& pc) {
        const SnapChunk& c = pc.sc;
        if (k == last) {
            rec::View v;
            for (size_t off = 0; off < c.bytes.size();) {
                if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
                off += v.size;
                ++out.records_aged;
                note_lost(v.src, rec::end_time(v));
            }
            return;
        }
        const uint8_t min_level = g.tiers[k + 1].min_level;
        Piece a{SnapChunk{}, pc.src, pc.src_tier, pc.order};
        a.sc.tier = static_cast<uint8_t>(k + 1);
        a.sc.source = c.source;
        a.sc.owner_track = c.owner_track;
        a.sc.bytes.reserve(c.bytes.size());
        rec::View v;
        for (size_t off = 0; off < c.bytes.size();) {
            if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
            off += v.size;
            if (v.level >= min_level) {
                a.sc.bytes.insert(a.sc.bytes.end(), v.raw, v.raw + v.size);
            } else {
                ++out.records_aged;
                aged_discard[Collector::key(v.src, k + 1)].add(rec::end_time(v));
            }
        }
        if (!a.sc.bytes.empty()) aged[k + 1].push_back(std::move(a));
    };
    // Placement of the W copies in tier 0's order (see above), per W piece: 0 kept by age_out(0), 1
    // aged with the next age_out(0) (its records precede, or may precede, the chunk that failed), 2
    // aged. (The copies aged into tier k >= 1 that survive tier k's cut are newer than everything
    // listed there: never aged by age_out(k).)
    std::vector<uint8_t> w_state;
    auto age_out = [&](uint32_t k) {
        for (Piece& pc : fifo[k]) age_piece(k, pc);
        fifo[k].clear();
        if (k != 0) return;
        for (size_t i = 0; i < writing.size(); ++i)  // (age_piece(0) appends to aged[1] only)
            if (w_state[i] == 1) {
                age_piece(0, writing[i]);
                w_state[i] = 2;
            }
    };
    // Where the source chunk of each piece is now, read under the pool lock (batches of 256 pieces
    // per hold; urgent inside a tier-mutex hold, like list_fifo): kSrcGone (recycled: generation
    // changed), kSrcOpen (not closed: still writing), or the tier of the closed chunk. `where` keeps
    // its capacity (no allocation when reserved before).
    constexpr uint8_t kSrcGone = 0xFF, kSrcOpen = 0xFE;
    auto src_where = [&](const std::vector<Piece>& pcs, std::vector<uint8_t>& where, bool urgent) {
        where.assign(pcs.size(), kSrcOpen);
        for (size_t base = 0; base < pcs.size(); base += 256) {
            if (urgent) g.mu.lock_urgent();
            else g.mu.lock_bulk();
            std::lock_guard<PoolMutex> lk(g.mu, std::adopt_lock);
            for (size_t i = base; i < pcs.size() && i < base + 256; ++i) {
                const ChunkHdr& c = g.chunks[pcs[i].src.idx];
                if (c.generation.load(std::memory_order_relaxed) != pcs[i].src.gen) where[i] = kSrcGone;
                else if (c.state.load(std::memory_order_relaxed) == ChunkState::Closed) where[i] = c.tier;
            }
        }
    };
    auto moved_past = [&](uint8_t where, uint32_t k) { return where != kSrcGone && where != kSrcOpen && where > k; };
    // The copies that tier k's cut may have outrun (see above), lists in this order; one staleness
    // value per piece: 0 kept, 1 stale (dropped), 2 aged (precedes a stale copy).
    constexpr size_t kAgedList = 2;  // index of aged[k] in stale_lists(k)
    auto stale_lists = [&](uint32_t k, std::vector<Piece>*(&lists)[4]) {
        lists[0] = &fifo[k - 1];
        lists[1] = &demo[k - 1];
        lists[kAgedList] = &aged[k];
        lists[3] = k == 1 ? &writing : nullptr;
    };
    // where[li]: src_where of lists[li] read in the hold of the cut; removed: tier k removed chunks
    // between removed_base[k] and the cut; listed: the cut's listing of F(k).
    auto decide_stale = [&](uint32_t k, const std::vector<uint8_t>(&where)[4], bool removed,
                            const std::vector<ChunkRef>& listed, std::vector<uint8_t>& stale) {
        std::unordered_set<uint64_t> listed_keys;
        listed_keys.reserve(listed.size());
        for (const ChunkRef& r : listed) listed_keys.insert(ref_key(r));
        std::vector<Piece>* lists[4];
        stale_lists(k, lists);
        // 1 + the newest order of a stale copy taken from tier k-1 (0: none). Copies of the same order
        // are of the same chunk, or W copies not listed (not ordered among themselves): not aged.
        uint64_t newest_stale = 0;
        size_t j = 0;
        for (size_t li = 0; li < 4; ++li) {
            for (size_t i = 0; lists[li] && i < lists[li]->size(); ++i, ++j) {
                const Piece& pc = (*lists[li])[i];
                const uint8_t w = where[li][i];
                // Left tier k-1 by the cut: recycled, listed in F(k), or moved whole past k. (A chunk in
                // tier k but not listed, the listing having ended early, is kept: it cannot be re-taken.)
                const bool left = w == kSrcGone || moved_past(w, k) || (w == k && listed_keys.count(ref_key(pc.src)));
                if (!left || !(removed || li == kAgedList)) continue;
                stale[j] = 1;
                if (li != kAgedList) newest_stale = std::max<uint64_t>(newest_stale, uint64_t{pc.order} + 1);
            }
        }
        // Out-of-order recycling: kept copies of tier k-1 older than a stale one are aged.
        j = 0;
        for (size_t li = 0; li < 4; ++li)
            for (size_t i = 0; lists[li] && i < lists[li]->size(); ++i, ++j)
                if (li != kAgedList && !stale[j] && uint64_t{(*lists[li])[i].order} + 1 < newest_stale) stale[j] = 2;
    };
    auto drop_stale = [&](uint32_t k, const std::vector<uint8_t>& stale) {
        std::vector<Piece>* lists[4];
        stale_lists(k, lists);
        std::vector<Piece> to_age;  // aged after the walk (age_piece appends to aged[k], a list walked here)
        size_t j = 0;
        for (std::vector<Piece>* l : lists) {
            if (!l) continue;
            std::vector<Piece> kept;
            for (size_t i = 0; i < l->size(); ++i, ++j) {
                if (stale[j] == 0) kept.push_back(std::move((*l)[i]));
                else if (stale[j] == 2) to_age.push_back(std::move((*l)[i]));
                else col.forget((*l)[i].sc);
            }
            l->swap(kept);
        }
        for (const Piece& pc : to_age) age_piece(k - 1, pc);
    };

    if (last >= 1) removed_base[1] = removed_count(1);
    for (const ChunkRef& r : list_writing(g)) copy_piece(r, 0, 0, 0, writing, nullptr);  // (order: tier 0's pass)
    if (void (*hook)() = g_snapshot_writing_test_hook.load(std::memory_order_acquire)) hook();
    for (uint32_t k = 0; k < g.ntiers; ++k) {
        std::vector<ChunkRef> listed;
        uint64_t gap = 0;
        bool demo_lost = false;  // D(k) recycled before it could be copied: every listed chunk is older
        ChunkRef d{kNone, 0};
        if (k == 0) {
            listed = list_fifo(g, 0);
            gap = gap_seq(0);
        } else {
            if (void (*hook)(uint32_t) = g_snapshot_cut_test_hook.load(std::memory_order_acquire)) hook(k);
            std::vector<Piece>* lists[4];
            stale_lists(k, lists);
            std::vector<uint8_t> where[4];
            size_t npieces = 0;
            for (size_t li = 0; li < 4; ++li)
                if (lists[li]) {
                    where[li].reserve(lists[li]->size());
                    npieces += lists[li]->size();
                }
            bool removed = false;
            {
                // Barrier, cut and where the copies' sources are, in one hold. The service thread may
                // wait for this mutex meanwhile (application threads never do); the hold is the
                // listing. Never parks (R1): an application thread may hold it for its copy step.
                polite_lock(g.tiers[k].mu);
                std::lock_guard<std::mutex> hold(g.tiers[k].mu, std::adopt_lock);
                listed = list_fifo(g, k, &d, true);
                removed = removed_count(k) != removed_base[k];
                for (size_t li = 0; li < 4; ++li)
                    if (lists[li]) src_where(*lists[li], where[li], true);
            }
            std::vector<uint8_t> stale(npieces, 0);
            decide_stale(k, where, removed, listed, stale);
            drop_stale(k, stale);
            gap = gap_seq(k);
            if (k < last) removed_base[k + 1] = removed_count(k + 1);
            if (d.idx != kNone && !copy_piece(d, 2, k, static_cast<uint32_t>(listed.size()), demo[k], nullptr))
                demo_lost = true;
        }
        // W copies (tier 0, see above): place them in tier 0's order. (For k >= 1 the copies aged into
        // tier k were resolved by the staleness decision: those left are kept as they are.)
        std::unordered_multimap<uint64_t, size_t> w_of_chunk;  // ref_key(source chunk) -> W piece
        if (k == 0) {
            w_state.assign(writing.size(), 0);
            for (size_t i = 0; i < writing.size(); ++i) {
                w_of_chunk.emplace(ref_key(writing[i].src), i);
                writing[i].order = static_cast<uint32_t>(listed.size());  // unlisted: newer than all listed
            }
            std::vector<uint8_t> in_listing(writing.size(), 0), where;
            for (size_t p = 0; p < listed.size(); ++p) {
                const auto range = w_of_chunk.equal_range(ref_key(listed[p]));
                for (auto it = range.first; it != range.second; ++it) {
                    in_listing[it->second] = 1;
                    writing[it->second].order = static_cast<uint32_t>(p);
                }
            }
            src_where(writing, where, false);
            for (size_t i = 0; i < writing.size(); ++i) {
                if (in_listing[i] || !(where[i] == kSrcGone || moved_past(where[i], 0))) continue;
                age_piece(0, writing[i]);  // left tier 0 before the listing: aged now
                w_state[i] = 2;
            }
        }
        if (void (*hook)(uint32_t) = g_snapshot_listed_test_hook.load(std::memory_order_acquire)) hook(k);
        for (size_t p = 0; p < listed.size(); ++p) {
            const ChunkRef& r = listed[p];
            {  // a listed W copy joins tier 0's order here (w_of_chunk is empty for k >= 1)
                const auto range = w_of_chunk.equal_range(ref_key(r));
                for (auto it = range.first; it != range.second; ++it)
                    if (w_state[it->second] == 0) w_state[it->second] = 1;
            }
            ChunkInfo info;
            if (!copy_piece(r, 1, k, static_cast<uint32_t>(p), fifo[k], &info)) {
                age_out(k);
                continue;
            }
            if (info.state == ChunkState::Closed && info.tier == k && info.close_seq < gap)
                age_out(k);  // this chunk and the ones before it precede a hole
        }
        if (demo_lost) age_out(k);
        if (k == 0) {
            std::vector<Piece> kept;
            for (size_t i = 0; i < writing.size(); ++i)
                if (w_state[i] != 2) kept.push_back(std::move(writing[i]));
            writing.swap(kept);
        }
    }
    // Emission order: oldest tier first (consumers tolerate the small disorder of aged chunks).
    for (int k = static_cast<int>(g.ntiers) - 1; k >= 0; --k) {
        for (auto& pc : fifo[k]) out.chunks.push_back(std::move(pc.sc));
        for (auto& pc : aged[k]) out.chunks.push_back(std::move(pc.sc));
        for (auto& pc : demo[k]) out.chunks.push_back(std::move(pc.sc));
    }
    for (auto& pc : writing) out.chunks.push_back(std::move(pc.sc));
    if (void (*hook)() = g_snapshot_test_hook.load(std::memory_order_acquire)) hook();
    // 3b. Fiber table after every chunk copy (DESIGN 1.8): a fiber not listed alive here was not alive
    //     when its copied records were read, so it ends after them. Fibers created after the copies
    //     may be listed although none of their records was copied (harmless). untracked_fibers: fibers
    //     alive without an entry then (their tracks may be unknown although alive).
    out.untracked_fibers = g.untracked_fibers.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < g.max_fibers; ++i) {
        FiberMetaRead m;
        if (read_fiber_entry(g, i, m) != FiberRead::Absent) out.fibers.push_back(m);
    }
    auto by_track = [](const FiberMetaRead& a, const FiberMetaRead& b) { return a.track < b.track; };
    std::sort(out.fibers_at_start.begin(), out.fibers_at_start.end(), by_track);
    std::sort(out.fibers.begin(), out.fibers.end(), by_track);
    // Recycles whose per-thread bookkeeping (discard ranges / t_lost) is applied after their take,
    // outside the pool lock: multi-source chunks leaving a tier without a tier-mutex hold (the
    // last tier, unqualified chunks, overload drops; a demotion into tier k+1 finishes its
    // bookkeeping under tiers[k+1].mu, which the barriers above waited for). Their chunks may be
    // ones this snapshot could not copy, so the bookkeeping read below may still lack them: such a
    // recycle registered itself (Global::pending) in the same pool-lock hold as its take. Instead
    // of waiting for it (an application thread or the service may be descheduled mid-recycle for
    // milliseconds), its effect is applied conservatively to every source: a pending loss up to
    // t_last clips every range like ThreadSlot::t_lost; a pending discard out of tier j raises the
    // floor of tiers 1..j to t_last. (This only under-claims for sources without records there.)
    // An entry seen inactive was applied before its release store, which this acquire load sees.
    uint64_t pend_lost = 0;
    uint64_t pend_floor[kMaxTiers] = {};  // [k]: newest pending discard out of a tier >= k
    {
        uint64_t pend_disc[kMaxTiers] = {};
        {
            BulkLock lk(g.mu);
            for (const Global::PendingRecycle& e : g.pending) {
                if (!e.active.load(std::memory_order_acquire)) continue;
                if (e.lost) pend_lost = std::max(pend_lost, e.t_last);
                else if (e.tier < kMaxTiers) pend_disc[e.tier] = std::max(pend_disc[e.tier], e.t_last);
            }
        }
        uint64_t acc = 0;
        for (uint32_t k = g.ntiers; k-- > 0;) {
            acc = std::max(acc, pend_disc[k]);
            pend_floor[k] = acc;
        }
        // Table overflow (more than kPendingCap concurrent recycles; not expected): wait, bounded.
        const uint64_t t0 = clk::monotonic_ns();
        while (g.pending_overflow.load(std::memory_order_acquire) != 0 && clk::monotonic_ns() - t0 < 20'000'000)
            std::this_thread::sleep_for(std::chrono::microseconds(50));
    }

    // 3. Tier coverage. For tier k >= 1 the range is the union of the thread's retained records
    //    in tier k and the records discarded when entering tier k, clamped to start after
    //    everything of the thread that has already left tier k: its newest record retained in an
    //    older tier (> k), its newest record discarded on entry to tier k+1 (cumulative discard
    //    ranges never shrink), and its newest record aged out of the last tier (ThreadSlot::t_lost:
    //    nothing older is retained anywhere). So ranges of different tiers do not overlap, and
    //    no range claims a time span whose data has aged out of the retained history.
    //    The discard bookkeeping is read after the copies: demotion that ran meanwhile may have
    //    discarded records whose copy (in a newer tier) is in this snapshot. A range of tier k
    //    therefore also ends before the oldest record the snapshot retains in a newer tier (< k),
    //    and the floors above use these clamped ranges: the ranges stay disjoint and none claims
    //    reduced detail over time for which the snapshot holds more detailed data.
    //    (Records of one thread come in runs within a chunk: the range of the current run is
    //    cached, one hash lookup per run instead of per record.)
    std::unordered_map<uint64_t, Range> ranges;  // (src, tier) -> end-time range of retained records
    {
        rec::View v;
        uint64_t run_key = ~0ull;
        Range* run = nullptr;
        for (const SnapChunk& c : out.chunks) {
            const uint8_t* p = c.bytes.data();
            const size_t n = c.bytes.size();
            for (size_t off = 0; off < n;) {
                if (!rec::decode(p + off, n - off, c.owner_track, v)) break;
                off += v.size;
                const uint64_t key = Collector::key(v.src, c.tier);
                if (key != run_key || !run) {
                    run = &ranges[key];  // (pointers into an unordered_map stay valid on insert)
                    run_key = key;
                }
                run->add(rec::end_time(v));
                ++out.records;
            }
        }
    }
    std::unordered_map<uint64_t, bool> srcs;
    for (const auto& kv : ranges) srcs[kv.first >> 4] = true;
    for (const auto& kv : aged_discard) srcs[kv.first >> 4] = true;
    for (uint32_t i = 0; i < g.max_threads; ++i) {
        const ThreadSlot& s = g.slots[i];
        if (s.state.load(std::memory_order_relaxed) == SlotState::Unused) continue;
        for (uint32_t k = 1; k < g.ntiers; ++k)
            if (s.cov[k].discarded.load(std::memory_order_relaxed))
                srcs[s.ctx.track.load(std::memory_order_relaxed)] = true;
    }
    for (const auto& sv : srcs) {
        const uint64_t src = sv.first;
        const ThreadSlot* slot = nullptr;
        if (!is_fiber_track(src)) {
            const uint32_t si = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
            if (si < g.max_threads && g.slots[si].ctx.track.load(std::memory_order_relaxed) == src) slot = &g.slots[si];
        }
        // Discard ranges may be applied without the pool lock (an application thread past its spin
        // budget, see cov_add): a slot being reused at that moment can then hold times of its
        // previous thread, all older than its new thread's attach time. Nothing of this thread is
        // older than that: ranges are clamped to start at it.
        const uint64_t t_create = slot ? slot->t_create.load(std::memory_order_relaxed) : 0;
        // Discard ranges per tier (slot bookkeeping + the snapshot's own ageing), index k.
        Range disc[kMaxTiers];
        uint64_t ndisc[kMaxTiers] = {};
        for (uint32_t k = 1; k < g.ntiers; ++k) {
            if (slot) {
                ndisc[k] = slot->cov[k].discarded.load(std::memory_order_relaxed);
                if (ndisc[k]) {
                    if (void (*hook)(uint64_t, uint32_t) =
                            g_snapshot_coverage_test_hook.load(std::memory_order_acquire))
                        hook(src, k);
                    // The three fields are separate atomics, read without the lock that orders their updates: a
                    // discard in flight (count added, times not yet) or a slot reset by attach_slow between the
                    // loads leaves a time at its sentinel (t_first ~0, t_last 0). Such a time is no range end
                    // (as if read just before the update): [0, ~0] would claim reduced detail until the end of time.
                    const uint64_t tf = slot->cov[k].t_first.load(std::memory_order_relaxed);
                    const uint64_t tl = slot->cov[k].t_last.load(std::memory_order_relaxed);
                    if (tf != ~0ull) disc[k].add(tf);
                    if (tl != 0) disc[k].add(tl);
                }
            }
            auto at = aged_discard.find(Collector::key(src, k));
            if (at != aged_discard.end() && !at->second.empty()) {
                disc[k].add(at->second.lo);
                disc[k].add(at->second.hi);
            }
        }
        uint64_t lost = slot ? slot->t_lost.load(std::memory_order_relaxed) : 0;
        if (auto lt = aged_lost.find(src); lt != aged_lost.end() && lt->second > lost) lost = lt->second;
        if (pend_lost > lost) lost = pend_lost;
        Range kept[kMaxTiers];  // retained records per tier
        for (uint32_t k = 0; k < g.ntiers; ++k)
            if (auto it = ranges.find(Collector::key(src, k)); it != ranges.end()) kept[k] = it->second;
        // Oldest end time the snapshot retains in a tier newer than k (~0: none).
        uint64_t newer_lo[kMaxTiers];
        uint64_t lo_acc = ~0ull;
        for (uint32_t k = 0; k < g.ntiers; ++k) {
            newer_lo[k] = lo_acc;
            if (!kept[k].empty()) lo_acc = std::min(lo_acc, kept[k].lo);
        }
        // Oldest tier first: the floor of tier k comes from the final ranges of the older tiers.
        Range fin[kMaxTiers];
        for (uint32_t k = g.ntiers; k-- > 0;) {
            Range r = kept[k];
            if (k > 0) {
                if (!disc[k].empty()) {
                    r.add(disc[k].lo);
                    r.add(disc[k].hi);
                }
                if (newer_lo[k] != ~0ull && r.hi >= newer_lo[k]) {
                    if (newer_lo[k] == 0) r = Range{};
                    else r.hi = newer_lo[k] - 1;
                }
                uint64_t floor =
                    pend_floor[k];  // newest record that has left tier k (retained or discarded further on)
                for (uint32_t j = k + 1; j < g.ntiers; ++j)
                    if (!fin[j].empty()) floor = std::max(floor, fin[j].hi);
                if (floor && r.lo < floor) r.lo = floor;
                if (lost && r.lo <= lost) r.lo = lost + 1;
                if (t_create && r.lo < t_create) r.lo = t_create;
            }
            fin[k] = r;
        }
        for (uint32_t k = 0; k < g.ntiers; ++k) {
            const Range& r = fin[k];
            if (r.empty()) continue;
            CoverageInfo ci;
            ci.src = src;
            ci.tier = static_cast<uint8_t>(k);
            ci.min_level = g.tiers[k].min_level;
            ci.t_first = r.lo;
            ci.t_last = r.hi;
            ci.discarded = k > 0 ? ndisc[k] : 0;
            out.coverage.push_back(ci);
        }
    }
    std::sort(out.coverage.begin(), out.coverage.end(), [](const CoverageInfo& a, const CoverageInfo& b) {
        return a.src != b.src ? a.src < b.src : a.tier > b.tier;
    });

    // 4. Clock log + a fresh sample.
    out.clocks = g.clock_log.all();
    out.clocks.push_back(clk::take_sample());
    return true;
}

}  // namespace svkt::detail
