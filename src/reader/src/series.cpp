#include <svkt/reader/series.hpp>

namespace svkt::reader {

namespace {
// Zones are ordered by (begin, end).
inline bool zone_less(const Zone& a, const Zone& b) { return a.begin != b.begin ? a.begin < b.begin : a.end < b.end; }
// Strict interval overlap; zero-length zones only overlap zones that strictly contain them.
inline bool overlaps(const Zone& a, const Zone& b) { return a.begin < b.end && b.begin < a.end; }
inline int64_t absdiff(int64_t a, int64_t b) {
    int64_t d = sat_sub(a, b);
    return d < 0 ? (d == kTimeMin ? kTimeMax : -d) : d;
}
}  // namespace

// Duplicate: same name/location and either identical times, or overlapping (which two distinct zones at one depth
// can never legitimately do) with begin and end within tol. The tolerance absorbs tiny clock-mapping differences
// between the live copy of a zone and its re-sent history copy after a reconnect; requiring overlap keeps distinct
// back-to-back zones of a tight loop (same name, closer than tol) from being merged. Zones of different severity are
// never duplicates (a re-sent copy has the severity of the original).
bool ZoneLane::dup_of(const Zone& a, const Zone& b, int64_t tol) {
    if (a.name != b.name || a.loc != b.loc || ((a.flags ^ b.flags) & (zflags::FiberSlice | zflags::SeverityMask)) != 0)
        return false;
    if (a.begin == b.begin && a.end == b.end) return true;
    return overlaps(a, b) && absdiff(a.begin, b.begin) <= tol && absdiff(a.end, b.end) <= tol;
}

int64_t ZoneLane::last_end() const {
    if (empty()) return kTimeMin;
    // max_end of the last block is the max end of the row for non-overlapping rows; scan all for the catch-all.
    if (!may_overlap_) return blocks_.back().max_end;
    int64_t m = kTimeMin;
    for (const Block& b : blocks_) m = std::max(m, b.max_end);
    return m;
}

// Folds zone z (at index idx of block b) into the block / group summaries. Zones must be visited in order.
static void summarize(ZoneLane::Block& b, size_t idx, const Zone& z) {
    const int64_t dur = z.duration();
    b.min_begin = std::min(b.min_begin, z.begin);
    b.max_end = std::max(b.max_end, z.end);
    b.max_level = std::max(b.max_level, z.level);
    if ((z.flags & zflags::FiberSlice) == 0) b.min_level = std::min(b.min_level, z.level);
    b.max_severity = std::max(b.max_severity, static_cast<uint8_t>(z.severity()));
    b.max_dur = std::max(b.max_dur, dur);
    if (idx % ZoneLane::kGroupZones == 0) b.groups.emplace_back();
    ZoneLane::Group& g = b.groups.back();
    if (idx > 0) {
        // Gap to the previous zone (negative for the overlapping catch-all row, which never uses the summaries).
        const int64_t gap = sat_sub(z.begin, b.z[idx - 1].end);
        b.max_gap = std::max(b.max_gap, gap);
        if (idx % ZoneLane::kGroupZones != 0) g.max_gap = std::max(g.max_gap, gap);
    }
    if (g.first_begin == kTimeMax) g.first_begin = z.begin;
    g.last_begin = z.begin;
    g.last_end = std::max(g.last_end, z.end);
    g.max_dur = std::max(g.max_dur, dur);
    g.max_severity = std::max(g.max_severity, static_cast<uint8_t>(z.severity()));
}

ZoneLane::Pos ZoneLane::pos_of(uint64_t i) const {
    if (i >= size_) return end_pos();
    auto it = std::upper_bound(block_start_.begin(), block_start_.end(), i);
    const uint32_t b = static_cast<uint32_t>(it - block_start_.begin() - 1);
    return Pos{b, static_cast<uint32_t>(i - block_start_[b])};
}

uint8_t ZoneLane::range_max_severity(Pos a, Pos b) const {
    constexpr uint8_t kTop = static_cast<uint8_t>(proto::Severity::Error);
    uint8_t m = 0;
    for (uint32_t bi = a.block; bi < blocks_.size() && bi <= b.block && m < kTop; ++bi) {
        const Block& B = blocks_[bi];
        const uint32_t from = bi == a.block ? a.idx : 0;
        const uint32_t to = bi == b.block ? b.idx : static_cast<uint32_t>(B.z.size());
        if (from >= to || B.max_severity <= m) continue;
        for (uint32_t i = from; i < to && m < kTop;) {
            // Whole groups from their summary; the partial ones at either end zone by zone.
            if (i % kGroupZones == 0 && i + kGroupZones <= to) {
                m = std::max(m, B.groups[i / kGroupZones].max_severity);
                i += kGroupZones;
            } else {
                m = std::max(m, static_cast<uint8_t>(B.z[i].severity()));
                ++i;
            }
        }
    }
    return m;
}

void ZoneLane::recompute_block(Block& b) {
    b.min_begin = kTimeMax;
    b.max_end = kTimeMin;
    b.max_gap = kTimeMin;
    b.max_dur = 0;
    b.max_level = 0;
    b.min_level = 0xFF;
    b.max_severity = 0;
    b.groups.clear();
    for (size_t i = 0; i < b.z.size(); ++i) summarize(b, i, b.z[i]);
    max_dur_ = std::max(max_dur_, b.max_dur);
}

void ZoneLane::rebuild_index() {
    block_start_.resize(blocks_.size());
    uint64_t acc = 0;
    for (size_t i = 0; i < blocks_.size(); ++i) {
        block_start_[i] = acc;
        acc += blocks_[i].z.size();
    }
    size_ = acc;
}

void ZoneLane::append_unchecked(const Zone& z) {
    if (blocks_.empty() || blocks_.back().z.size() >= kBlockZones) {
        block_start_.push_back(size_);
        blocks_.emplace_back();
        // A lane's first block starts small: short-lived fibers / threads (coroutines, thread-per-request servers)
        // hold a handful of zones per lane, and hundreds of thousands of such tracks must not cost 2 KiB each. Later
        // blocks belong to busy lanes and start larger (fewer reallocations while they fill).
        blocks_.back().z.reserve(blocks_.size() == 1 ? 4 : 1024);
    }
    Block& b = blocks_.back();
    if (b.z.size() == b.z.capacity()) b.z.reserve(std::min<size_t>(kBlockZones, b.z.capacity() * 2));
    b.z.push_back(z);
    summarize(b, b.z.size() - 1, z);
    max_dur_ = std::max(max_dur_, z.duration());
    ++size_;
}

ZoneLane::Pos ZoneLane::lower_bound_begin(int64_t t, Pos from) const {
    if (from.block >= blocks_.size()) return end_pos();
    // Galloping search from `from`: LOD iteration mostly jumps a short distance ahead, so probing 1, 2, 4, ...
    // entries touches far fewer cache lines than a binary search over the whole block.
    {
        const auto& v = blocks_[from.block].z;
        const size_t n = v.size();
        size_t i = from.idx;
        if (i < n && v.back().begin >= t) {
            if (v[i].begin >= t) return from;
            size_t bound = 1;
            while (i + bound < n && v[i + bound].begin < t) bound *= 2;
            auto first = v.begin() + static_cast<std::ptrdiff_t>(i + bound / 2 + 1);
            auto last = v.begin() + static_cast<std::ptrdiff_t>(std::min(i + bound, n - 1) + 1);
            auto it = std::lower_bound(first, last, t, [](const Zone& z, int64_t tt) { return z.begin < tt; });
            return Pos{from.block, static_cast<uint32_t>(it - v.begin())};
        }
        if (i < n) {
            // Not in this block: continue with the next blocks.
            from = Pos{from.block + 1, 0};
            if (from.block >= blocks_.size()) return end_pos();
        }
    }
    // Blocks are sorted by begin: find the first block (>= from.block) whose last zone begins at or after t.
    auto bit = std::lower_bound(blocks_.begin() + from.block, blocks_.end(), t,
                                [](const Block& b, int64_t tt) { return b.z.back().begin < tt; });
    if (bit == blocks_.end()) return end_pos();
    uint32_t bi = static_cast<uint32_t>(bit - blocks_.begin());
    auto start = bit->z.begin() + (bi == from.block ? from.idx : 0);
    auto it = std::lower_bound(start, bit->z.end(), t, [](const Zone& z, int64_t tt) { return z.begin < tt; });
    Pos p{bi, static_cast<uint32_t>(it - bit->z.begin())};
    if (p.idx >= bit->z.size()) {
        ++p.block;
        p.idx = 0;
    }
    return p;
}

ZoneLane::Pos ZoneLane::upper_bound_zone(const Zone& z) const {
    // The row is sorted by (begin, end) across blocks: the first block whose last zone sorts after z holds it.
    auto bit = std::upper_bound(blocks_.begin(), blocks_.end(), z,
                                [](const Zone& v, const Block& b) { return zone_less(v, b.z.back()); });
    if (bit == blocks_.end()) return end_pos();
    auto it = std::upper_bound(bit->z.begin(), bit->z.end(), z, zone_less);
    return Pos{static_cast<uint32_t>(bit - blocks_.begin()), static_cast<uint32_t>(it - bit->z.begin())};
}

void ZoneLane::skip_ended(Pos& p, int64_t t0) const {
    while (p.block < blocks_.size()) {
        const Block& b = blocks_[p.block];
        if (b.max_end < t0 || p.idx >= b.z.size()) {
            p = Pos{p.block + 1, 0};
            continue;
        }
        const uint32_t g = p.idx / kGroupZones;
        if (b.groups[g].last_end >= t0) return;  // (last_end: the group's max end)
        p.idx = (g + 1) * kGroupZones;
        if (p.idx >= b.z.size()) p = Pos{p.block + 1, 0};
    }
}

ZoneLane::Pos ZoneLane::first_visible(int64_t t0) const {
    if (empty()) return end_pos();
    if (may_overlap_) {
        Pos p = lower_bound_begin(sat_sub(t0, max_dur_));
        skip_ended(p, t0);
        return p;
    }
    // Non-overlapping row: ends are sorted too, and a block's max_end is its last zone's end.
    auto bit =
        std::lower_bound(blocks_.begin(), blocks_.end(), t0, [](const Block& b, int64_t tt) { return b.max_end < tt; });
    if (bit == blocks_.end()) return end_pos();
    auto it = std::lower_bound(bit->z.begin(), bit->z.end(), t0, [](const Zone& z, int64_t tt) { return z.end < tt; });
    Pos p{static_cast<uint32_t>(bit - blocks_.begin()), static_cast<uint32_t>(it - bit->z.begin())};
    if (p.idx >= bit->z.size()) {
        ++p.block;
        p.idx = 0;
    }
    return p;
}

const Zone* ZoneLane::find_containing(int64_t t) const {
    const Zone* best = nullptr;
    if (may_overlap_) {
        for (Pos p = first_visible(t);; next(p)) {
            skip_ended(p, t);
            if (!valid(p)) break;
            const Zone& z = at(p);
            if (z.begin > t) break;
            if (z.end >= t) best = &z;
        }
        return best;
    }
    for (Pos p = first_visible(t); valid(p); next(p)) {
        const Zone& z = at(p);
        if (z.begin > t) break;
        if (z.end >= t) best = &z;  // touching zones: prefer the later one
    }
    return best;
}

const Zone* ZoneLane::find_begin(int64_t begin, uint32_t name, uint32_t loc) const {
    for (Pos p = lower_bound_begin(begin); valid(p); next(p)) {
        const Zone& z = at(p);
        if (z.begin != begin) break;
        if ((name == ~0u || z.name == name) && (loc == ~0u || z.loc == loc)) return &z;
    }
    return nullptr;
}

ZoneLane::Pos ZoneLane::find_severity(int64_t t, bool forward, proto::Severity min) const {
    const uint8_t want = static_cast<uint8_t>(min);
    auto hit = [&](const Zone& z) { return static_cast<uint8_t>(z.severity()) >= want; };
    if (forward) {
        if (t == kTimeMax) return end_pos();
        for (Pos p = lower_bound_begin(t + 1); p.block < blocks_.size();) {
            const Block& b = blocks_[p.block];
            if (b.max_severity >= want) {
                for (uint32_t i = p.idx; i < b.z.size(); ++i)
                    if (hit(b.z[i])) return Pos{p.block, i};
            }
            p = Pos{p.block + 1, 0};
        }
        return end_pos();
    }
    // The zones before the first one with begin >= t, newest first.
    if (blocks_.empty()) return end_pos();
    const Pos e = lower_bound_begin(t);
    for (size_t bi = std::min<size_t>(e.block, blocks_.size() - 1) + 1; bi-- > 0;) {
        const Block& b = blocks_[bi];
        if (b.max_severity < want) continue;
        const size_t n = bi == e.block ? e.idx : b.z.size();
        for (size_t i = n; i-- > 0;)
            if (hit(b.z[i])) return Pos{static_cast<uint32_t>(bi), static_cast<uint32_t>(i)};
    }
    return end_pos();
}

size_t ZoneLane::memory_bytes() const {
    size_t b = blocks_.capacity() * sizeof(Block) + block_start_.capacity() * sizeof(uint64_t) +
               pending.capacity() * sizeof(Zone);
    for (const Block& bl : blocks_) b += bl.z.capacity() * sizeof(Zone) + bl.groups.capacity() * sizeof(Group);
    return b;
}

ZoneLane::AddResult ZoneLane::append(const Zone& z, int64_t tol) {
    if (blocks_.empty()) {
        append_unchecked(z);
        return AddResult::Appended;
    }
    const Zone& last = blocks_.back().z.back();
    if (zone_less(z, last)) return AddResult::Late;
    if (dup_of(last, z, tol)) return AddResult::Duplicate;
    if (overlaps(last, z)) return AddResult::Conflict;
    append_unchecked(z);
    return AddResult::Appended;
}

void ZoneLane::merge(std::vector<Zone>& batch, int64_t tol, std::vector<Zone>& conflicts, std::vector<Zone>& dups) {
    if (batch.empty()) return;
    if (!std::is_sorted(batch.begin(), batch.end(), zone_less)) std::sort(batch.begin(), batch.end(), zone_less);

    // Extract the existing tail that the batch can interact with (overlap or duplicate within tolerance).
    // Earlier blocks end before batch.front().begin - tol and are left untouched.
    const int64_t from = sat_sub(batch.front().begin, tol);
    size_t fb = blocks_.size();
    if (!may_overlap_) {
        while (fb > 0 && blocks_[fb - 1].max_end >= from) --fb;
    } else {
        fb = 0;
    }
    std::vector<Zone> old;
    if (fb < blocks_.size()) {
        size_t n = 0;
        for (size_t b = fb; b < blocks_.size(); ++b) n += blocks_[b].z.size();
        old.reserve(n);
        for (size_t b = fb; b < blocks_.size(); ++b) old.insert(old.end(), blocks_[b].z.begin(), blocks_[b].z.end());
        blocks_.resize(fb);
        rebuild_index();
    }

    // Accepted zones are appended to the blocks as we go, so "previous" checks look at the real row tail.
    auto last_zone = [&]() -> const Zone* { return blocks_.empty() ? nullptr : &blocks_.back().z.back(); };
    auto is_dup_of_emitted = [&](const Zone& n) {
        // Walk back over emitted zones that begin within tol (few).
        int checked = 0;
        for (size_t b = blocks_.size(); b-- > 0 && checked < 16;) {
            const auto& v = blocks_[b].z;
            for (size_t k = v.size(); k-- > 0 && checked < 16; ++checked) {
                if (v[k].end < sat_sub(n.begin, tol) && v[k].begin < sat_sub(n.begin, tol)) return false;
                if (dup_of(v[k], n, tol)) return true;
            }
        }
        return false;
    };
    size_t i = 0, j = 0;
    // Duplicates of n among the old zones not emitted yet (k >= i): they sort after n, so identical times are
    // impossible and a duplicate must overlap n (begin < n.end) and begin within tol. Scanned directly while few;
    // a dense window (many zones at one timestamp: a coarse producer clock, or hostile input) switches to an index
    // by (name, loc, flags) built once per merge, whose walk per zone is bounded too (kMaxDupWalk candidates of
    // n's key: only hostile input has more, and there a re-sent copy may be kept twice).
    constexpr size_t kMaxScan = 32, kMaxDupWalk = 256;
    constexpr uint8_t kDupFlags = zflags::FiberSlice | zflags::SeverityMask;
    auto dup_key = [](const Zone& z) {
        return (uint64_t(z.name) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(z.loc) * 0xC2B2AE3D27D4EB4Full) ^
               uint64_t(z.flags & kDupFlags);
    };
    std::vector<std::pair<uint64_t, size_t>> index;  // (dup_key, index into old), sorted
    bool indexed = false;
    auto dup_in_old = [&](const Zone& n) {
        const int64_t hi = sat_add(n.begin, tol);
        if (!indexed) {
            size_t steps = 0;
            for (size_t k = i; k < old.size() && old[k].begin <= hi && old[k].begin < n.end; ++k) {
                if (dup_of(old[k], n, tol)) return true;
                if (++steps >= kMaxScan) break;
            }
            if (steps < kMaxScan) return false;
            index.reserve(old.size());
            for (size_t k = 0; k < old.size(); ++k) index.emplace_back(dup_key(old[k]), k);
            std::sort(index.begin(), index.end());
            indexed = true;
        }
        const uint64_t key = dup_key(n);
        auto it = std::lower_bound(index.begin(), index.end(), std::pair<uint64_t, size_t>{key, i});
        for (size_t steps = 0; it != index.end() && it->first == key && steps < kMaxDupWalk; ++it, ++steps) {
            const Zone& o = old[it->second];
            if (o.begin > hi || o.begin >= n.end) break;  // later entries of the key begin later still
            if (dup_of(o, n, tol)) return true;
        }
        return false;
    };
    while (i < old.size() || j < batch.size()) {
        if (j >= batch.size() || (i < old.size() && !zone_less(batch[j], old[i]))) {
            append_unchecked(old[i++]);
            continue;
        }
        const Zone& n = batch[j++];
        const bool dup = is_dup_of_emitted(n) || dup_in_old(n);
        if (dup) {
            dups.push_back(n);
            continue;
        }
        const Zone* prev = last_zone();
        bool conflict = (prev && overlaps(*prev, n)) || (i < old.size() && overlaps(old[i], n));
        if (conflict) {
            conflicts.push_back(n);
            continue;
        }
        append_unchecked(n);
    }
    batch.clear();
}

ZoneLane::AddResult ZoneLane::try_insert(const Zone& z, int64_t tol) {
    if (empty()) {
        append_unchecked(z);
        return AddResult::Appended;
    }
    // Duplicate check over zones beginning within tol.
    for (Pos p = lower_bound_begin(sat_sub(z.begin, tol)); valid(p); next(p)) {
        const Zone& o = at(p);
        if (o.begin > sat_add(z.begin, tol)) break;
        if (dup_of(o, z, tol)) return AddResult::Duplicate;
    }
    const Pos p = upper_bound_zone(z);  // insertion position by (begin, end)
    if (valid(p) && overlaps(at(p), z)) return AddResult::Conflict;
    if (!may_overlap_) {
        Pos q = p;
        if (!(q == begin_pos())) {
            prev(q);
            if (valid(q) && overlaps(at(q), z)) return AddResult::Conflict;
        }
    } else {
        // Overlapping row: any earlier zone may still extend over z.
        for (Pos q = lower_bound_begin(sat_sub(z.begin, max_dur_)); valid(q) && !(q == p); next(q))
            if (overlaps(at(q), z)) return AddResult::Conflict;
    }
    if (!valid(p)) {
        append_unchecked(z);
        return AddResult::Appended;
    }
    Block& b = blocks_[p.block];
    b.z.insert(b.z.begin() + p.idx, z);
    if (b.z.size() > 2 * kBlockZones) {
        Block tail;
        tail.z.assign(b.z.begin() + kBlockZones, b.z.end());
        b.z.resize(kBlockZones);
        recompute_block(tail);
        blocks_.insert(blocks_.begin() + p.block + 1, std::move(tail));
    }
    recompute_block(blocks_[p.block]);
    rebuild_index();
    return AddResult::Appended;
}

bool ZoneLane::contains_dup(const Zone& z, int64_t tol) const {
    // Bounded: only hostile input packs more than kMaxDupScan zones of a row into one tolerance window (there a
    // re-sent copy may be kept twice).
    size_t n = 0;
    for (Pos p = lower_bound_begin(sat_sub(z.begin, tol)); valid(p) && n < kMaxDupScan; next(p), ++n) {
        const Zone& o = at(p);
        if (o.begin > sat_add(z.begin, tol)) break;
        if (dup_of(o, z, tol)) return true;
    }
    return false;
}

void ZoneLane::force_insert(const Zone& z) {
    // Once the row may overlap, try_insert's overlap scan (every zone beginning within max_dur_ before z) would
    // only decide a flag that is already set: insert at the sorted position directly. Duplicates are the caller's
    // check (insert_overflow).
    if (!may_overlap_ && try_insert(z, -1) == AddResult::Appended) return;
    may_overlap_ = true;
    if (empty()) {
        append_unchecked(z);
        return;
    }
    const Pos p = upper_bound_zone(z);
    if (!valid(p)) {
        append_unchecked(z);
        return;
    }
    Block& b = blocks_[p.block];
    b.z.insert(b.z.begin() + p.idx, z);
    if (b.z.size() > 2 * kBlockZones) {
        Block tail;
        tail.z.assign(b.z.begin() + kBlockZones, b.z.end());
        b.z.resize(kBlockZones);
        recompute_block(tail);
        blocks_.insert(blocks_.begin() + p.block + 1, std::move(tail));
    }
    recompute_block(blocks_[p.block]);
    rebuild_index();
}

size_t ZoneLane::evict_before(int64_t t, uint8_t keep_level, std::vector<Zone>* out) {
    return evict_before_each(t, keep_level, [&](const Zone& z) {
        if (out) out->push_back(z);
    });
}

void ZoneLane::finish_evict(bool emptied) {
    if (emptied) {
        blocks_.erase(std::remove_if(blocks_.begin(), blocks_.end(), [](const Block& b) { return b.z.empty(); }),
                      blocks_.end());
        if (blocks_.empty()) {  // release the block tables too (many short-lived tracks)
            blocks_.shrink_to_fit();
            block_start_.clear();
            block_start_.shrink_to_fit();
        }
    }
    rebuild_index();
    // An evicted long zone must stop widening the overlapping row's search window (first_visible).
    max_dur_ = 0;
    for (const Block& b : blocks_) max_dur_ = std::max(max_dur_, b.max_dur);
}

void ZoneLane::finish_block(Block& b) {
    // Small sliced steps trim the front block of a lane again and again: reallocate only once it is under half full.
    if (b.z.size() * 2 < b.z.capacity()) b.z.shrink_to_fit();
    recompute_block(b);
    // (clear() in recompute_block keeps the capacity of the full block's groups)
    if (b.groups.size() * 2 < b.groups.capacity()) b.groups.shrink_to_fit();
}

void ZoneLane::clear() {
    blocks_.clear();
    block_start_.clear();
    pending.clear();
    size_ = 0;
    max_dur_ = 0;
    may_overlap_ = false;
}

}  // namespace svkt::reader
