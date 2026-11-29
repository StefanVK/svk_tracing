// SVKT reader: chunked, time-sorted storage used by the TraceModel, plus the LOD iteration helpers.
//
//  * ZoneLane       - one row of non-overlapping zones (one nesting depth of one track, or one overflow row),
//                     stored in blocks of up to 16K zones, each block with min_begin / max_end / max_level.
//  * BlockSeries<T> - generic time-sorted chunked series (instants, messages, frames, counter samples, flow index).
//
// All times are stream-local monotonic ns (see clock.hpp). Query functions are const and cheap
// (binary search over blocks, then within the block). Mutating functions are used by TraceModel only.
#pragma once

#include <svkt/protocol.hpp>

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <iterator>
#include <limits>
#include <vector>

namespace svkt::reader {

inline constexpr int64_t kTimeMin = std::numeric_limits<int64_t>::min();
inline constexpr int64_t kTimeMax = std::numeric_limits<int64_t>::max();

// Saturating arithmetic for times derived from untrusted input.
inline int64_t sat_add(int64_t a, int64_t b) {
    if (b > 0 && a > kTimeMax - b) return kTimeMax;
    if (b < 0 && a < kTimeMin - b) return kTimeMin;
    return a + b;
}
inline int64_t sat_sub(int64_t a, int64_t b) {
    if (b < 0 && a > kTimeMax + b) return kTimeMax;
    if (b > 0 && a < kTimeMin + b) return kTimeMin;
    return a - b;
}

// Model-level item flags (Zone::flags, and the flags byte of Instant, LogMessage, FrameMark, CounterSample and
// FlowPointData). The first four mirror the wire flags; the severity has its own bits (not the wire bits 4-5).
namespace zflags {
inline constexpr uint8_t HasArgs = 0x01;
inline constexpr uint8_t Truncated = 0x02;
inline constexpr uint8_t HasFlows = 0x04;
inline constexpr uint8_t CrossContext = 0x08;
inline constexpr uint8_t FiberSlice = 0x10;  // OS-thread lane entry: this thread ran fiber `loc` (track index)
inline constexpr uint8_t Open = 0x20;        // provisional open zone (Track::open_zones); end = kTimeMax
// The item's proto::Severity (0 Info, 1 Warning, 2 Error); read it with severity() / the items' severity().
inline constexpr uint8_t SeverityShift = 6;
inline constexpr uint8_t SeverityMask = 0xC0;
// A stored value of 3 (never written by the model) reads as Error, like the reserved wire value.
constexpr proto::Severity severity(uint8_t f) {
    const unsigned v = (f & SeverityMask) >> SeverityShift;
    return v >= 2 ? proto::Severity::Error : static_cast<proto::Severity>(v);
}
constexpr uint8_t severity_bits(proto::Severity s) {
    return static_cast<uint8_t>((static_cast<unsigned>(s) << SeverityShift) & SeverityMask);
}
}  // namespace zflags

// Short lower-case name of a severity ("info", "warning", "error"), as in the Chrome JSON cat suffix.
constexpr const char* severity_name(proto::Severity s) {
    return s == proto::Severity::Error ? "error" : s == proto::Severity::Warning ? "warning" : "info";
}

// Compact zone (32 bytes).
struct Zone {
    int64_t begin = 0;     // stream-local ns
    int64_t end = 0;       // stream-local ns (kTimeMax for open zones)
    uint32_t name = 0;     // global string id; 0 = use the source location's name
    uint32_t loc = 0;      // global source-location index; for FiberSlice: the fiber's global track index
    uint32_t payload = 0;  // per-stream payload reference (args / flows); 0 = none
    uint8_t level = 0;     // 0 Detail .. 3 Critical
    uint8_t flags = 0;     // zflags (including the severity bits)
    uint16_t depth = 0;    // depth as recorded by the producer
    // Saturating: times come from untrusted input and may span more than the int64 range (begin < 0 < end).
    int64_t duration() const { return end >= begin ? sat_sub(end, begin) : 0; }
    // Info for fiber slices and open zones (their records carry no severity).
    proto::Severity severity() const { return zflags::severity(flags); }
    bool operator==(const Zone&) const = default;
};
static_assert(sizeof(Zone) == 32, "Zone must stay compact");

// One item produced by ZoneLane::for_each_lod.
struct LodItem {
    const Zone* zone = nullptr;  // the zone when count == 1 (drawn individually); the first zone of a run otherwise
    int64_t begin = 0, end = 0;  // extent (local ns); for a run: first begin .. max end of the merged zones
    uint64_t count = 0;          // zones represented (1 = a single zone)
    uint8_t max_severity = 0;    // highest proto::Severity of the zones represented (a merged run keeps its errors)
    bool merged() const { return count > 1; }
};

class ZoneLane {
public:
    static constexpr uint32_t kBlockZones = 16384;
    static constexpr uint32_t kGroupZones = 64;
    // Summary of 64 consecutive zones, used by for_each_lod to absorb dense runs of tiny zones in one step.
    struct Group {
        int64_t first_begin = kTimeMax, last_begin = kTimeMin, last_end = kTimeMin;
        int64_t max_gap = kTimeMin;  // largest gap between consecutive zones inside the group
        int64_t max_dur = 0;
        uint8_t max_severity = 0;  // highest proto::Severity of the group's zones
    };
    struct Block {
        std::vector<Zone> z;
        std::vector<Group> groups;  // one per kGroupZones zones
        int64_t min_begin = kTimeMax;
        int64_t max_end = kTimeMin;
        int64_t max_gap = kTimeMin;  // largest gap between consecutive zones inside the block
        int64_t max_dur = 0;
        uint8_t max_level = 0;
        uint8_t min_level = 0xFF;  // lowest level of the block's zones other than fiber slices (0xFF: none)
        uint8_t max_severity = 0;  // highest proto::Severity of the block's zones (find_severity skips the rest)
    };
    struct Pos {
        uint32_t block = 0, idx = 0;
        bool operator==(const Pos&) const = default;
    };

    // ---- queries -----------------------------------------------------------------------------------------
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const std::vector<Block>& blocks() const { return blocks_; }
    // Only the catch-all overflow row may contain overlapping zones.
    bool may_overlap() const { return may_overlap_; }
    int64_t max_duration() const { return max_dur_; }
    int64_t first_begin() const { return empty() ? kTimeMax : blocks_.front().min_begin; }
    int64_t last_end() const;

    Pos begin_pos() const { return Pos{0, 0}; }
    Pos end_pos() const { return Pos{static_cast<uint32_t>(blocks_.size()), 0}; }
    bool valid(Pos p) const { return p.block < blocks_.size() && p.idx < blocks_[p.block].z.size(); }
    const Zone& at(Pos p) const { return blocks_[p.block].z[p.idx]; }
    void next(Pos& p) const {
        if (++p.idx >= blocks_[p.block].z.size()) {
            ++p.block;
            p.idx = 0;
        }
    }
    void prev(Pos& p) const {
        if (p.idx > 0) {
            --p.idx;
        } else if (p.block > 0) {
            --p.block;
            p.idx = static_cast<uint32_t>(blocks_[p.block].z.size() - 1);
        }
    }
    uint64_t index_of(Pos p) const { return p.block >= blocks_.size() ? size_ : block_start_[p.block] + p.idx; }
    // Inverse of index_of (end_pos() for i >= size()).
    Pos pos_of(uint64_t i) const;

    // First zone (in begin order) that may intersect [t0, ...): for non-overlapping rows the first zone with
    // end >= t0; for the overlapping catch-all row a zone at or before the first one with end >= t0 (from the first
    // with begin >= t0 - max_duration, skipping whole blocks / 64-zone groups that end before t0). Code walking the
    // overlapping row from there should skip such blocks / groups as it goes (as for_each_visible does).
    Pos first_visible(int64_t t0) const;
    // First zone at or after `from` with begin >= t.
    Pos lower_bound_begin(int64_t t, Pos from = Pos{0, 0}) const;

    // Calls f(const Zone&) for every zone intersecting [t0, t1] (end >= t0 && begin <= t1), in begin order.
    template <class F>
    void for_each_visible(int64_t t0, int64_t t1, F&& f) const {
        for (Pos p = first_visible(t0);; next(p)) {
            if (may_overlap_) skip_ended(p, t0);
            if (!valid(p)) break;
            const Zone& z = at(p);
            if (z.begin > t1) break;
            if (z.end >= t0) f(z);
        }
    }

    // LOD iteration over [t0, t1]: zones at least min_ns long are reported individually; consecutive zones
    // shorter than min_ns whose gaps are < min_ns are merged into one run. Uses binary-search jumps, so the cost
    // is O(output items * log n) = O(pixels * log n), independent of how many zones are merged.
    template <class F>
    void for_each_lod(int64_t t0, int64_t t1, int64_t min_ns, F&& f) const;

    // Latest-beginning zone with begin <= t <= end (nullptr if none).
    const Zone* find_containing(int64_t t) const;
    // A zone with exactly this begin (and, if name/loc != ~0u, matching name/loc). nullptr if none.
    const Zone* find_begin(int64_t begin, uint32_t name = ~0u, uint32_t loc = ~0u) const;
    // forward: the first zone (in begin order) with begin > t and severity >= min; backward: the last one with
    // begin < t. end_pos() if none. Blocks without such a zone are skipped whole (Block::max_severity).
    Pos find_severity(int64_t t, bool forward, proto::Severity min) const;
    size_t memory_bytes() const;

    // ---- mutation (TraceModel internal) -----------------------------------------------------------------
    enum class AddResult { Appended, Duplicate, Conflict, Late };
    // Append fast path: requires z.begin >= last begin (otherwise returns Late and does nothing).
    AddResult append(const Zone& z, int64_t dup_tol);
    // Merges a batch of zones (any order). Zones overlapping an existing neighbour go to `conflicts`; duplicates
    // (same name/loc/flags, begin and end within dup_tol of an overlapping zone) go to `dups`.
    void merge(std::vector<Zone>& batch, int64_t dup_tol, std::vector<Zone>& conflicts, std::vector<Zone>& dups);
    // Inserts a single zone at its sorted position if it neither overlaps nor duplicates a neighbour.
    AddResult try_insert(const Zone& z, int64_t dup_tol);
    // True if the row holds a duplicate of z (same name/loc, begin and end within tol). Looks at the first
    // kMaxDupScan zones that begin within tol of z only.
    static constexpr size_t kMaxDupScan = 256;
    bool contains_dup(const Zone& z, int64_t tol) const;
    // Inserts unconditionally (catch-all overflow row) - marks the row as may_overlap if needed.
    void force_insert(const Zone& z);
    // Eviction by time: removes the zones that ended before t (local ns) whose level is below keep_level
    // (kEvictAll: every zone; otherwise fiber slices stay, they hold the fiber rows together). Blocks are trimmed or
    // filtered in place (those left empty are dropped). Appends the removed zones to `out`; returns their number.
    static constexpr uint8_t kEvictAll = 0xFF;
    size_t evict_before(int64_t t, uint8_t keep_level, std::vector<Zone>* out = nullptr);
    // The same, calling f(const Zone&) for each removed zone instead of copying it (just before it is removed).
    template <class F>
    size_t evict_before_each(int64_t t, uint8_t keep_level, F&& f) {
        const bool all = keep_level == kEvictAll;
        auto gone = [&](const Zone& z) {
            return z.end < t && (all || (z.level < keep_level && (z.flags & zflags::FiberSlice) == 0));
        };
        size_t removed = 0;
        bool emptied = false;
        // Zones are sorted by begin across blocks: a block beginning at or after t holds nothing that ended before t.
        for (size_t bi = 0; bi < blocks_.size() && blocks_[bi].min_begin < t; ++bi) {
            Block& b = blocks_[bi];
            // Between the horizons the blocks hold only what a low step keeps: skipped without a scan.
            if (!all && b.min_level >= keep_level) continue;
            if (all && b.max_end < t) {  // the whole block
                for (const Zone& z : b.z) f(z);
                removed += b.z.size();
                b.z.clear();
            } else {
                size_t w = 0, n = 0;
                for (size_t i = 0; i < b.z.size(); ++i) {
                    if (gone(b.z[i])) {
                        f(b.z[i]);
                        ++n;
                        continue;
                    }
                    if (w != i) b.z[w] = b.z[i];
                    ++w;
                }
                if (n == 0) continue;
                removed += n;
                b.z.resize(w);
            }
            if (b.z.empty()) {
                emptied = true;
                continue;
            }
            finish_block(b);
        }
        if (removed == 0) return 0;
        finish_evict(emptied);
        return removed;
    }
    void clear();
    // Calls f(uint32_t& payload) for every zone held, pending ones included (payload arena compaction).
    template <class F>
    void for_each_payload(F&& f) {
        for (Block& b : blocks_)
            for (Zone& z : b.z) f(z.payload);
        for (Zone& z : pending) f(z.payload);
    }

    // Pending (unsorted) zones: history staging + live late arrivals. Merged by TraceModel.
    std::vector<Zone> pending;

private:
    void recompute_block(Block& b);
    void rebuild_index();
    void finish_block(Block& b);      // evict_before_each: a block that lost zones and keeps some
    void finish_evict(bool emptied);  // evict_before_each: drop emptied blocks, renumber
    void append_unchecked(const Zone& z);
    // First zone that sorts after z by (begin, end) (end_pos() if none): where z is inserted.
    Pos upper_bound_zone(const Zone& z) const;
    // Overlapping row: advances p over whole blocks / 64-zone groups whose zones all end before t0.
    void skip_ended(Pos& p, int64_t t0) const;
    // Highest severity of the zones in [a, b) (b after a, or end_pos()), from the group summaries where possible.
    uint8_t range_max_severity(Pos a, Pos b) const;
    static bool dup_of(const Zone& a, const Zone& b, int64_t tol);

    std::vector<Block> blocks_;
    std::vector<uint64_t> block_start_;  // global index of each block's first zone
    size_t size_ = 0;
    int64_t max_dur_ = 0;
    bool may_overlap_ = false;
};

// Generic time-sorted chunked series. T must have `int64_t t` and operator==.
template <class T, uint32_t kBlock = 4096>
class BlockSeries {
public:
    static constexpr uint32_t kBlockItems = kBlock;
    // Item types with a severity() (model.hpp: Instant, LogMessage, FrameMark, CounterSample) keep a per-block
    // maximum, so severity searches skip blocks without warnings / errors.
    static constexpr bool kHasSeverity = requires(const T& v) { v.severity(); };
    struct Pos {
        uint32_t block = 0, idx = 0;
    };

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const std::vector<std::vector<T>>& blocks() const { return blocks_; }
    // Highest proto::Severity of each block's items (one per block; all 0 unless kHasSeverity).
    const std::vector<uint8_t>& block_max_severity() const { return block_sev_; }
    bool valid(Pos p) const { return p.block < blocks_.size() && p.idx < blocks_[p.block].size(); }
    const T& at(Pos p) const { return blocks_[p.block][p.idx]; }
    void next(Pos& p) const {
        if (++p.idx >= blocks_[p.block].size()) {
            ++p.block;
            p.idx = 0;
        }
    }
    uint64_t index_of(Pos p) const { return p.block >= blocks_.size() ? size_ : block_start_[p.block] + p.idx; }
    Pos pos_of(uint64_t i) const {
        if (i >= size_) return Pos{static_cast<uint32_t>(blocks_.size()), 0};
        auto it = std::upper_bound(block_start_.begin(), block_start_.end(), i);
        uint32_t b = static_cast<uint32_t>(it - block_start_.begin() - 1);
        return Pos{b, static_cast<uint32_t>(i - block_start_[b])};
    }
    const T& operator[](uint64_t i) const { return at(pos_of(i)); }
    const T& front() const { return blocks_.front().front(); }
    const T& back() const { return blocks_.back().back(); }

    // First item with t >= time.
    Pos lower_bound(int64_t time) const {
        auto bit = std::lower_bound(blocks_.begin(), blocks_.end(), time,
                                    [](const std::vector<T>& b, int64_t tt) { return b.back().t < tt; });
        if (bit == blocks_.end()) return Pos{static_cast<uint32_t>(blocks_.size()), 0};
        auto it = std::lower_bound(bit->begin(), bit->end(), time, [](const T& x, int64_t tt) { return x.t < tt; });
        return Pos{static_cast<uint32_t>(bit - blocks_.begin()), static_cast<uint32_t>(it - bit->begin())};
    }
    uint64_t lower_bound_index(int64_t time) const { return index_of(lower_bound(time)); }

    // f(const T&) for items with t in [t0, t1].
    template <class F>
    void for_range(int64_t t0, int64_t t1, F&& f) const {
        for (Pos p = lower_bound(t0); valid(p); next(p)) {
            const T& x = at(p);
            if (x.t > t1) break;
            f(x);
        }
    }

    // Clustered iteration: items closer than min_ns to the cluster start are merged.
    // f(const T& first, int64_t t_first, int64_t t_last, uint64_t count). O(clusters * log n).
    template <class F>
    void for_each_cluster(int64_t t0, int64_t t1, int64_t min_ns, F&& f) const {
        if (min_ns < 1) min_ns = 1;
        uint64_t i = lower_bound_index(t0);
        while (i < size_) {
            const T& first = (*this)[i];
            if (first.t > t1) break;
            int64_t limit = sat_add(first.t, min_ns);
            uint64_t j = lower_bound_index(limit);
            if (j <= i) j = i + 1;
            f(first, first.t, (*this)[j - 1].t, j - i);
            i = j;
        }
    }

    size_t memory_bytes() const {
        size_t b = blocks_.capacity() * sizeof(std::vector<T>) + pending.capacity() * sizeof(T) + block_sev_.capacity();
        for (const auto& v : blocks_) b += v.capacity() * sizeof(T);
        return b;
    }

    // ---- mutation (TraceModel internal) ----
    // Appends in order, or defers to `pending` (merged by flush()). An exact duplicate of the last item is dropped
    // (returns false). Near-duplicates are only detected for re-sent (out-of-order) data in flush().
    bool push(const T& x) {
        if (!blocks_.empty()) {
            const T& b = blocks_.back().back();
            if (x.t < b.t || !pending.empty()) {
                pending.push_back(x);
                return true;
            }
            if (x == b) return false;
        }
        append_unchecked(x);
        return true;
    }
    // Merges pending items. A pending item is a duplicate if it equals an item that was already stored, with
    // |dt| <= tol (re-sent history after a reconnect may map to slightly different ns; for item types with an
    // ingest epoch only an item of another epoch, see equal_tol), or exactly equals the previously merged item.
    // Pending items are never tolerance-matched against each other, so distinct events of a tight loop survive.
    // Duplicates are returned via dups if given.
    void flush(int64_t tol, std::vector<T>* dups = nullptr) {
        if (pending.empty()) return;
        std::stable_sort(pending.begin(), pending.end(), [](const T& a, const T& b) { return a.t < b.t; });
        // Extract the tail of stored items that overlaps the pending time range (+ tolerance).
        const int64_t from = sat_sub(pending.front().t, tol);
        size_t first_block = blocks_.size();
        while (first_block > 0 && blocks_[first_block - 1].back().t >= from) --first_block;
        std::vector<T> old;
        for (size_t b = first_block; b < blocks_.size(); ++b)
            old.insert(old.end(), blocks_[b].begin(), blocks_[b].end());
        size_ -= old.size();
        blocks_.resize(first_block);
        block_start_.resize(first_block);
        block_sev_.resize(first_block);
        // Duplicate lookup. Normally only a few stored items lie within +-tol of a pending one and a scan is cheapest.
        // Thousands of items at (nearly) one timestamp - a coarse producer clock, or hostile input - would make the
        // scan O(pending x stored) inside one ingest() call; once a scan gets long, the stored items are indexed by
        // series_key_hash (all fields except t, see model.hpp) and each lookup becomes a binary search.
        struct Key {
            uint64_t h;
            size_t i;  // index into old (old is sorted by t, so equal hashes stay in t order)
        };
        std::vector<Key> index;
        bool indexed = false;
        constexpr bool kHasKeyHash = requires(const T& v) {
            { series_key_hash(v) } -> std::convertible_to<uint64_t>;
        };
        constexpr size_t kMaxScan = 32;
        auto dup_of_old = [&](const T& x, size_t i) {
            const int64_t lo = sat_sub(x.t, tol), hi = sat_add(x.t, tol);
            if (!indexed) {
                // old[i] is the first stored item with t > x.t (not yet emitted); scan both directions within tol.
                bool long_window = false;
                size_t steps = 0;
                for (size_t k = i; k > 0 && old[k - 1].t >= lo; --k) {
                    if (equal_tol(old[k - 1], x, tol)) return true;
                    if (++steps == kMaxScan) {
                        long_window = true;
                        break;
                    }
                }
                if (!long_window) {
                    steps = 0;
                    for (size_t k = i; k < old.size() && old[k].t <= hi; ++k) {
                        if (equal_tol(old[k], x, tol)) return true;
                        if (++steps == kMaxScan) {
                            long_window = true;
                            break;
                        }
                    }
                }
                if (!long_window) return false;
                if constexpr (!kHasKeyHash) {
                    // No key hash for this item type: scan the whole window.
                    auto it =
                        std::lower_bound(old.begin(), old.end(), lo, [](const T& a, int64_t t) { return a.t < t; });
                    for (; it != old.end() && it->t <= hi; ++it)
                        if (equal_tol(*it, x, tol)) return true;
                    return false;
                } else {
                    index.reserve(old.size());
                    for (size_t k = 0; k < old.size(); ++k) index.push_back(Key{series_key_hash(old[k]), k});
                    std::sort(index.begin(), index.end(),
                              [](const Key& a, const Key& b) { return a.h != b.h ? a.h < b.h : a.i < b.i; });
                    indexed = true;
                }
            }
            if constexpr (kHasKeyHash) {
                const uint64_t h = series_key_hash(x);
                // Entries of one hash are in t order: jump straight to the window [lo, hi].
                auto it = std::lower_bound(index.begin(), index.end(), h, [&](const Key& k, uint64_t hh) {
                    return k.h < hh || (k.h == hh && old[k.i].t < lo);
                });
                for (; it != index.end() && it->h == h && old[it->i].t <= hi; ++it)
                    if (equal_tol(old[it->i], x, tol)) return true;
            }
            return false;
        };
        size_t i = 0, j = 0;
        bool have_last = false;
        T last{};
        while (i < old.size() || j < pending.size()) {
            if (j >= pending.size() || (i < old.size() && old[i].t <= pending[j].t)) {
                last = old[i++];
                have_last = true;
                append_unchecked(last);
                continue;
            }
            const T& x = pending[j++];
            if ((have_last && x == last) || dup_of_old(x, i)) {
                if (dups) dups->push_back(x);
                continue;
            }
            last = x;
            have_last = true;
            append_unchecked(x);
        }
        pending.clear();
        pending.shrink_to_fit();
        dirty_from_ = std::min(dirty_from_, first_block);
    }
    bool pop_front_block(std::vector<T>* out = nullptr) {
        if (blocks_.empty()) return false;
        if (out) out->insert(out->end(), blocks_.front().begin(), blocks_.front().end());
        size_ -= blocks_.front().size();
        blocks_.erase(blocks_.begin());
        block_start_.erase(block_start_.begin());
        block_sev_.erase(block_sev_.begin());
        if (blocks_.empty()) {  // fully evicted: release the block tables too
            blocks_.shrink_to_fit();
            block_start_.shrink_to_fit();
            block_sev_.shrink_to_fit();
        }
        uint64_t acc = 0;
        for (size_t b = 0; b < blocks_.size(); ++b) {
            block_start_[b] = acc;
            acc += blocks_[b].size();
        }
        // Block indices shift down by one; summaries kept per block (CounterSeries) drop their front entry in step.
        // Resetting the mark to "clean" here would forget blocks that received items since the last summary update
        // (summaries are not updated while a stream is inside a history).
        dirty_from_ = dirty_from_ > 0 ? dirty_from_ - 1 : 0;
        ++evict_generation_;
        return true;
    }
    // Eviction by time: removes the items with t < time for which gone(item) is true. Blocks are filtered in place
    // (those left empty are dropped). Appends the removed items to `out`; returns their number. Not for series with
    // per-block summaries (CounterSeries: whole blocks only, pop_front_block).
    template <class Gone>
    size_t evict_before(int64_t time, Gone&& gone, std::vector<T>* out = nullptr) {
        auto pred = [&](const T& x) { return x.t < time && gone(x); };
        size_t removed = 0;
        bool emptied = false;
        for (size_t b = 0; b < blocks_.size() && blocks_[b].front().t < time; ++b) {
            auto& v = blocks_[b];
            const auto first = std::find_if(v.begin(), v.end(), pred);
            if (first == v.end()) continue;
            if (out) std::copy_if(first, v.end(), std::back_inserter(*out), pred);
            const auto keep_end = std::remove_if(first, v.end(), pred);
            removed += size_t(v.end() - keep_end);
            v.erase(keep_end, v.end());
            if (v.empty()) {
                emptied = true;
                continue;
            }
            if (v.size() * 2 < v.capacity()) v.shrink_to_fit();  // (small sliced steps trim a block repeatedly)
            if constexpr (kHasSeverity) {
                uint8_t m = 0;
                for (const T& x : v) m = std::max(m, static_cast<uint8_t>(x.severity()));
                block_sev_[b] = m;
            }
        }
        if (removed == 0) return 0;
        if (emptied) {
            size_t w = 0;
            for (size_t b = 0; b < blocks_.size(); ++b) {
                if (blocks_[b].empty()) continue;
                if (w != b) {
                    blocks_[w] = std::move(blocks_[b]);
                    block_sev_[w] = block_sev_[b];
                }
                ++w;
            }
            blocks_.resize(w);
            block_sev_.resize(w);
            block_start_.resize(w);
            if (blocks_.empty()) {
                blocks_.shrink_to_fit();
                block_start_.shrink_to_fit();
                block_sev_.shrink_to_fit();
            }
        }
        uint64_t acc = 0;
        for (size_t b = 0; b < blocks_.size(); ++b) {
            block_start_[b] = acc;
            acc += blocks_[b].size();
        }
        size_ = acc;
        dirty_from_ = 0;  // block indices changed (only series with derived summaries use the mark)
        ++evict_generation_;
        return removed;
    }
    // Removes the stored items with t in [t0, t1) for which remove(item) returns true (called once per item of the
    // range, in order; pending items are not visited). Starts at the block holding t0, so the cost is the items in
    // the range plus O(blocks) for the block table. Returns the number removed. Not for series with per-block
    // summaries (CounterSeries).
    template <class Remove>
    size_t remove_in(int64_t t0, int64_t t1, Remove&& remove) {
        if (blocks_.empty() || t0 >= t1) return 0;
        size_t b =
            static_cast<size_t>(std::lower_bound(blocks_.begin(), blocks_.end(), t0,
                                                 [](const std::vector<T>& v, int64_t tt) { return v.back().t < tt; }) -
                                blocks_.begin());
        size_t removed = 0;
        bool emptied = false;
        for (; b < blocks_.size() && blocks_[b].front().t < t1; ++b) {
            auto& v = blocks_[b];
            size_t w = 0, n = 0;
            for (size_t i = 0; i < v.size(); ++i) {
                const T& x = v[i];
                if (x.t >= t0 && x.t < t1 && remove(x)) {
                    ++n;
                    continue;
                }
                if (w != i) v[w] = v[i];
                ++w;
            }
            if (n == 0) continue;
            removed += n;
            v.resize(w);
            if (v.empty()) {
                emptied = true;
                continue;
            }
            if (v.size() * 2 < v.capacity()) v.shrink_to_fit();
            if constexpr (kHasSeverity) {
                uint8_t m = 0;
                for (const T& x : v) m = std::max(m, static_cast<uint8_t>(x.severity()));
                block_sev_[b] = m;
            }
        }
        if (removed == 0) return 0;
        if (emptied) {
            size_t w = 0;
            for (size_t k = 0; k < blocks_.size(); ++k) {
                if (blocks_[k].empty()) continue;
                if (w != k) {
                    blocks_[w] = std::move(blocks_[k]);
                    block_sev_[w] = block_sev_[k];
                }
                ++w;
            }
            blocks_.resize(w);
            block_sev_.resize(w);
            block_start_.resize(w);
            if (blocks_.empty()) {
                blocks_.shrink_to_fit();
                block_start_.shrink_to_fit();
                block_sev_.shrink_to_fit();
            }
        }
        uint64_t acc = 0;
        for (size_t k = 0; k < blocks_.size(); ++k) {
            block_start_[k] = acc;
            acc += blocks_[k].size();
        }
        size_ = acc;
        dirty_from_ = 0;
        ++evict_generation_;
        return removed;
    }
    void clear() {
        blocks_.clear();
        block_start_.clear();
        block_sev_.clear();
        pending.clear();
        size_ = 0;
        dirty_from_ = 0;
    }
    // Calls f(uint32_t& payload) for every item held, pending ones included (payload arena compaction; only for item
    // types with a payload reference).
    template <class F>
    void for_each_payload(F&& f) {
        for (auto& b : blocks_)
            for (T& x : b) f(x.payload);
        for (T& x : pending) f(x.payload);
    }
    // Lowest block index modified since the last clear_dirty() (used to maintain derived summaries).
    size_t dirty_from() const { return dirty_from_; }
    void clear_dirty() { dirty_from_ = blocks_.size(); }
    uint64_t evict_generation() const { return evict_generation_; }

    std::vector<T> pending;

private:
    // A stored item `a` and a pending item `b` are duplicates when equal, or equal but for t within +-tol. Items
    // with an ingest epoch (model.hpp) match within the tolerance only across epochs: a producer sends each record
    // once per connection, so two near-equal items of one epoch are distinct events (a tight loop), never a
    // re-sent copy. Exact copies are duplicates in any epoch.
    static bool equal_tol(const T& a, const T& b, int64_t tol) {
        if (tol == 0) return a == b;
        T c = b;
        c.t = a.t;
        if (!(a == c)) return false;
        if (a.t == b.t) return true;
        if constexpr (requires(const T& v) { v.epoch; }) {
            if (a.epoch == b.epoch) return false;
        }
        const int64_t d = sat_sub(a.t, b.t);
        return d <= tol && d >= -tol;
    }
    void append_unchecked(const T& x) {
        if (blocks_.empty() || blocks_.back().size() >= kBlock) {
            block_start_.push_back(size_);
            block_sev_.push_back(0);
            blocks_.emplace_back();
            blocks_.back().reserve(blocks_.size() == 1 ? 4 : 256);  // small first block: many short-lived tracks
            dirty_from_ = std::min(dirty_from_, blocks_.size() - 1);
        }
        auto& b = blocks_.back();
        if (b.size() == b.capacity()) b.reserve(std::min<size_t>(kBlock, b.capacity() * 2));
        b.push_back(x);
        if constexpr (kHasSeverity) block_sev_.back() = std::max(block_sev_.back(), static_cast<uint8_t>(x.severity()));
        ++size_;
        dirty_from_ = std::min(dirty_from_, blocks_.size() - 1);
    }
    std::vector<std::vector<T>> blocks_;
    std::vector<uint64_t> block_start_;
    std::vector<uint8_t> block_sev_;  // block_max_severity()
    size_t size_ = 0;
    size_t dirty_from_ = 0;
    uint64_t evict_generation_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// ZoneLane::for_each_lod implementation
// ---------------------------------------------------------------------------------------------------------------
template <class F>
void ZoneLane::for_each_lod(int64_t t0, int64_t t1, int64_t min_ns, F&& f) const {
    if (min_ns < 1) min_ns = 1;
    auto sev = [](const Zone& z) { return static_cast<uint8_t>(z.severity()); };
    Pos p = first_visible(t0);
    if (may_overlap_) {
        // Catch-all overflow row: linear merge without jumps. Zones ending before t0 are skipped a block / group
        // at a time, so a long zone (which widens the window first_visible starts from) does not make every call
        // walk the zones of that whole window.
        LodItem run;
        for (;; next(p)) {
            skip_ended(p, t0);
            if (!valid(p)) break;
            const Zone& z = at(p);
            if (z.begin > t1) break;
            if (z.end < t0) continue;
            if (sat_sub(z.end, z.begin) >= min_ns) {
                if (run.count) f(static_cast<const LodItem&>(run)), run = LodItem{};
                f(LodItem{&z, z.begin, z.end, 1, sev(z)});
                continue;
            }
            if (run.count && z.begin < sat_add(run.end, min_ns)) {
                run.end = std::max(run.end, z.end);
                run.max_severity = std::max(run.max_severity, sev(z));
                ++run.count;
            } else {
                if (run.count) f(static_cast<const LodItem&>(run));
                run = LodItem{&z, z.begin, z.end, 1, sev(z)};
            }
        }
        if (run.count) f(static_cast<const LodItem&>(run));
        return;
    }
    while (valid(p)) {
        const Zone& z = at(p);
        if (z.begin > t1) break;
        if (sat_sub(z.end, z.begin) >= min_ns) {
            f(LodItem{&z, z.begin, z.end, 1, sev(z)});
            next(p);
            continue;
        }
        // Start a run of sub-threshold zones. In a non-overlapping row, among the zones that begin inside
        // [run_end, run_end + min_ns) only the last one can be long, so each step is one (galloping) search.
        // Dense stretches are absorbed a whole block / 64-zone group at a time using the precomputed summaries
        // (same rule: each zone starts < 1 px after the run end, is shorter than 1 px and starts <= t1).
        LodItem run{&z, z.begin, z.end, 1, sev(z)};
        Pos cur = p;
        next(cur);
        while (valid(cur)) {
            const Block& B = blocks_[cur.block];
            if (cur.idx == 0 && B.min_begin < sat_add(run.end, min_ns) && B.max_gap < min_ns && B.max_dur < min_ns &&
                B.z.back().begin <= t1) {
                run.count += B.z.size();
                run.end = std::max(run.end, B.max_end);
                run.max_severity = std::max(run.max_severity, B.max_severity);
                cur = Pos{cur.block + 1, 0};
                continue;
            }
            if (cur.idx % kGroupZones == 0) {
                const Group& G = B.groups[cur.idx / kGroupZones];
                if (G.first_begin < sat_add(run.end, min_ns) && G.max_gap < min_ns && G.max_dur < min_ns &&
                    G.last_begin <= t1) {
                    const uint32_t gsz = std::min<uint32_t>(kGroupZones, static_cast<uint32_t>(B.z.size()) - cur.idx);
                    run.count += gsz;
                    run.end = std::max(run.end, G.last_end);
                    run.max_severity = std::max(run.max_severity, G.max_severity);
                    cur.idx += gsz;
                    if (cur.idx >= B.z.size()) cur = Pos{cur.block + 1, 0};
                    continue;
                }
            }
            // Merge zones starting within a pixel of the run end, but never past the right edge of the range.
            int64_t wend = std::min(sat_add(run.end, min_ns), sat_add(t1, 1));
            Pos j = lower_bound_begin(wend, cur);
            if (j == cur) break;  // the next zone starts more than a pixel after the run
            Pos last = j;
            prev(last);
            const Zone& lz = at(last);
            if (sat_sub(lz.end, lz.begin) >= min_ns) {
                // Merge everything before the long zone, then stop the run there.
                if (!(last == cur)) {
                    Pos before = last;
                    prev(before);
                    run.count += index_of(last) - index_of(cur);
                    run.end = std::max(run.end, at(before).end);
                    run.max_severity = std::max(run.max_severity, range_max_severity(cur, last));
                }
                cur = last;
                break;
            }
            run.count += index_of(j) - index_of(cur);
            run.end = std::max(run.end, lz.end);
            run.max_severity = std::max(run.max_severity, range_max_severity(cur, j));
            cur = j;
            if (run.end > t1) break;
        }
        if (run.count == 1) run.zone = &z;
        f(static_cast<const LodItem&>(run));
        p = cur;
    }
}

}  // namespace svkt::reader
