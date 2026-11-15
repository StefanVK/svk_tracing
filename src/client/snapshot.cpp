#include "snapshot.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace svkt::detail {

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

    // Copies one chunk (if still the listed generation) and appends the non-duplicate records.
    void copy(const ChunkRef& ref, uint8_t source, std::vector<SnapChunk>& dst) {
        ChunkInfo info;
        const uint32_t n = copy_chunk(g_, ref, 0, tmp_.data(), &info);
        if (n == kNone) {
            ++out_.chunks_missed;
            return;
        }
        const uint64_t owner = info.owner_track;
        const uint8_t tier = info.tier;  // tier at copy time (the chunk may have moved since listing)

        SnapChunk sc;
        sc.tier = tier;
        sc.source = source;
        sc.owner_track = owner;
        sc.bytes.reserve(n);
        rec::View v;
        for (uint32_t off = 0; off < n;) {
            if (!rec::decode(tmp_.data() + off, n - off, owner, v)) break;
            off += v.size;
            if (dedup_.seen(v.src, v.seq)) {
                ++out_.duplicates;
                continue;
            }
            dedup_.add(v.src, v.seq);
            sc.bytes.insert(sc.bytes.end(), v.raw, v.raw + v.size);
            ranges_[key(v.src, tier)].add(rec::end_time(v));
            ++out_.records;
        }
        dedup_.commit();
        if (!sc.bytes.empty()) dst.push_back(std::move(sc));
    }

    static uint64_t key(uint64_t src, uint32_t tier) { return (src << 4) | tier; }
    const std::unordered_map<uint64_t, Range>& ranges() const { return ranges_; }

private:
    Global& g_;
    Snapshot& out_;
    std::vector<uint8_t> tmp_;
    SeqDedup dedup_;
    std::unordered_map<uint64_t, Range> ranges_;  // (src, tier) -> end-time range of retained records
};

}  // namespace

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
            uint32_t c = g.slots[i].chunk;
            if (c != kNone) v.push_back({c, g.chunks[c].generation.load(std::memory_order_relaxed)});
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
std::vector<ChunkRef> list_fifo(Global& g, uint32_t tier) {
    std::vector<ChunkRef> v;
    v.reserve(g.nchunks);
    std::vector<uint32_t> listed_gen;  // idx -> generation listed (after a restart only)
    bool restarted = false;
    uint32_t cur = kNone;
    uint32_t anchor = kNone, anchor_gen = 0;  // last visited chunk
    uint64_t budget = 4ull * g.nchunks + 1024;  // total visits
    for (;;) {
        bool restart_needed = false;
        {
            BulkLock lk(g.mu);
            if (anchor == kNone) {
                cur = g.tiers[tier].head;
            } else {
                const ChunkHdr& a = g.chunks[anchor];
                if (a.generation.load(std::memory_order_relaxed) == anchor_gen && a.state == ChunkState::Closed &&
                    a.tier == tier) {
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
    for (uint32_t i = 0; i < g.max_fibers; ++i) {
        FiberEntry& e = g.fibers[i];
        if (e.state.load(std::memory_order_acquire) != FiberAlive) continue;
        read_open_zones(&e.ctx, out.open_zones);
    }

    // 2. Chunks, in data-flow order: W, F0, D1, F1, D2, F2, ...
    Collector col(g, out);
    std::vector<SnapChunk> writing, fifo[kMaxTiers], demo[kMaxTiers];
    for (const ChunkRef& r : list_writing(g)) col.copy(r, 0, writing);
    for (uint32_t k = 0; k < g.ntiers; ++k) {
        ChunkRef d;
        if (k > 0 && demo_chunk(g, k, d)) col.copy(d, 2, demo[k]);
        for (const ChunkRef& r : list_fifo(g, k)) col.copy(r, 1, fifo[k]);
    }
    // Emission order: oldest tier first.
    for (int k = static_cast<int>(g.ntiers) - 1; k >= 0; --k) {
        for (auto& c : fifo[k]) out.chunks.push_back(std::move(c));
        for (auto& c : demo[k]) out.chunks.push_back(std::move(c));
    }
    for (auto& c : writing) out.chunks.push_back(std::move(c));

    // 3. Tier coverage. For tier k >= 1 the range is the union of the thread's retained records
    //    in tier k and the records discarded when entering tier k, clamped to start after the
    //    thread's newest record in any older tier (> k) so coverage ranges don't overlap.
    const auto& ranges = col.ranges();
    std::unordered_map<uint64_t, bool> srcs;
    for (const auto& kv : ranges) srcs[kv.first >> 4] = true;
    for (uint32_t i = 0; i < g.max_threads; ++i) {
        const ThreadSlot& s = g.slots[i];
        if (s.state.load(std::memory_order_relaxed) == SlotState::Unused) continue;
        for (uint32_t k = 1; k < g.ntiers; ++k)
            if (s.cov[k].discarded.load(std::memory_order_relaxed)) srcs[s.ctx.track.load(std::memory_order_relaxed)] = true;
    }
    for (const auto& sv : srcs) {
        const uint64_t src = sv.first;
        const ThreadSlot* slot = nullptr;
        if (!is_fiber_track(src)) {
            const uint32_t si = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
            if (si < g.max_threads && g.slots[si].ctx.track.load(std::memory_order_relaxed) == src) slot = &g.slots[si];
        }
        for (uint32_t k = 0; k < g.ntiers; ++k) {
            Range r;
            auto it = ranges.find(Collector::key(src, k));
            if (it != ranges.end()) r = it->second;
            uint64_t discarded = 0;
            if (k > 0 && slot) {
                discarded = slot->cov[k].discarded.load(std::memory_order_relaxed);
                if (discarded) {
                    r.add(slot->cov[k].t_first.load(std::memory_order_relaxed));
                    r.add(slot->cov[k].t_last.load(std::memory_order_relaxed));
                }
                uint64_t floor = 0;
                for (uint32_t j = k + 1; j < g.ntiers; ++j) {
                    auto jt = ranges.find(Collector::key(src, j));
                    if (jt != ranges.end() && !jt->second.empty()) floor = std::max(floor, jt->second.hi);
                }
                if (floor && r.lo < floor) r.lo = floor;
            }
            if (r.empty()) continue;
            CoverageInfo ci;
            ci.src = src;
            ci.tier = static_cast<uint8_t>(k);
            ci.min_level = g.tiers[k].min_level;
            ci.t_first = r.lo;
            ci.t_last = r.hi;
            ci.discarded = discarded;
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
