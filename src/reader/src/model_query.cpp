// TraceModel queries: zone references, flow binding, range statistics.
#include "model_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace svkt::reader {

const ZoneLane* TraceModel::lane(uint32_t track, int32_t lane) const {
    if (track >= tracks_.size()) return nullptr;
    const Track& t = *tracks_[track];
    if (lane >= 0) return static_cast<size_t>(lane) < t.lanes_.size() ? &t.lanes_[static_cast<size_t>(lane)] : nullptr;
    if (lane == ZoneRef::kOpenLane) return nullptr;
    size_t oi = static_cast<size_t>(-1 - lane);
    return oi < t.overflow_.size() ? &t.overflow_[oi] : nullptr;
}

const Zone* TraceModel::resolve(const ZoneRef& r) const {
    if (r.track >= tracks_.size()) return nullptr;
    if (r.lane == ZoneRef::kOpenLane) {
        for (const Zone& z : tracks_[r.track]->open_)
            if (z.begin == r.begin) return &z;
        return nullptr;
    }
    const ZoneLane* l = lane(r.track, r.lane);
    return l ? l->find_begin(r.begin) : nullptr;
}

ZoneRef TraceModel::fiber_slice_ref(uint32_t fiber, const FiberSliceEntry& e) const {
    if (e.thread >= tracks_.size()) return {};
    const Track& tr = *tracks_[e.thread];
    auto is_slice = [&](const Zone* z) { return z && (z->flags & zflags::FiberSlice) && z->loc == fiber; };
    if (e.depth < tr.lanes_.size()) {
        const ZoneLane& l = tr.lanes_[e.depth];
        if (const Zone* z = l.find_begin(e.t, ~0u, fiber); is_slice(z))
            return ZoneRef{e.thread, int32_t(e.depth), z->begin};
        // A re-sent copy merged with this one may have kept a begin a few ns off (dedupe tolerance).
        if (const Zone* z = l.find_containing(e.t); is_slice(z) && z->depth == e.depth)
            return ZoneRef{e.thread, int32_t(e.depth), z->begin};
    }
    // Overlapping a neighbour at its depth (or deeper than the model's limit): an overflow row.
    for (size_t i = 0; i < tr.overflow_.size(); ++i)
        if (const Zone* z = tr.overflow_[i].find_begin(e.t, ~0u, fiber); is_slice(z) && z->depth == e.depth)
            return ZoneRef{e.thread, -1 - int32_t(i), z->begin};
    return {};
}

ZoneRef TraceModel::fiber_slice_at(uint32_t fiber, int64_t t) const {
    if (fiber >= tracks_.size()) return {};
    const auto& ix = tracks_[fiber]->slice_index_;
    // The last slices beginning at or before t (a fiber's slices do not overlap; a few more for re-sent copies and
    // evicted ones).
    uint64_t i = ix.lower_bound_index(sat_add(t, 1));
    for (int k = 0; k < 8 && i > 0; ++k) {
        const FiberSliceEntry& e = ix[--i];
        if (e.end < t) continue;
        if (const ZoneRef r = fiber_slice_ref(fiber, e); r.valid()) return r;
    }
    return {};
}

ZoneRef TraceModel::zone_at(uint32_t track, int64_t t, uint16_t depth) const {
    ZoneRef out;
    if (track >= tracks_.size()) return out;
    const Track& tr = *tracks_[track];
    // Zones in the overflow rows (CROSS_CONTEXT, overlapping a neighbour at their depth, deeper than the model's
    // limit) keep their protocol depth and bind like any other zone (PROTOCOL 5.4). Calls f(row, zone) for every
    // overflow zone containing t, in begin order per row.
    auto for_overflow = [&](auto&& f) {
        for (size_t i = 0; i < tr.overflow_.size(); ++i)
            tr.overflow_[i].for_each_visible(t, t, [&](const Zone& z) { f(-1 - int32_t(i), z); });
    };
    if (depth != proto::kFlowDepthInnermost) {
        if (depth < tr.lanes_.size()) {
            if (const Zone* z = tr.lanes_[depth].find_containing(t)) return ZoneRef{track, int32_t(depth), z->begin};
        }
        // The latest-beginning overflow zone at this depth (like find_containing).
        const Zone* best = nullptr;
        for_overflow([&](int32_t row, const Zone& z) {
            if (z.depth != depth || (best && z.begin < best->begin)) return;
            best = &z;
            out = ZoneRef{track, row, z.begin};
        });
        if (best) return out;
        for (const Zone& o : tr.open_)
            if (o.depth == depth && o.begin <= t) return ZoneRef{track, ZoneRef::kOpenLane, o.begin};
        return out;
    }
    // Innermost: the deepest containing zone (depth lanes, overflow rows); open zones compete by depth.
    int best_depth = -1;
    for (size_t d = tr.lanes_.size(); d-- > 0;) {
        if (const Zone* z = tr.lanes_[d].find_containing(t)) {
            out = ZoneRef{track, int32_t(d), z->begin};
            best_depth = int(d);
            break;
        }
    }
    int64_t best_begin = kTimeMin;
    for_overflow([&](int32_t row, const Zone& z) {
        if (int(z.depth) < best_depth || (int(z.depth) == best_depth && (out.lane >= 0 || z.begin < best_begin)))
            return;
        best_depth = z.depth;
        best_begin = z.begin;
        out = ZoneRef{track, row, z.begin};
    });
    for (const Zone& o : tr.open_) {
        if (o.begin <= t && int(o.depth) > best_depth) {
            best_depth = o.depth;
            out = ZoneRef{track, ZoneRef::kOpenLane, o.begin};
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Flows (PROTOCOL 5.4): binding is resolved lazily at query time and never cached.
// ---------------------------------------------------------------------------------------------------------------
const Zone* TraceModel::find_zone_for_flow(const FlowPointData& fp, ZoneRef* ref) const {
    if (fp.track >= tracks_.size()) return nullptr;
    const Track& t = *tracks_[fp.track];
    if (fp.bound == 2) return nullptr;  // bound to an instant
    if (fp.bound == 1) {
        // The zone that carried the flows block: look it up by (depth, begin, name, loc).
        if (fp.depth < t.lanes_.size()) {
            if (const Zone* z = t.lanes_[fp.depth].find_begin(fp.zone_begin, fp.zone_name, fp.zone_loc)) {
                if (ref) *ref = ZoneRef{fp.track, int32_t(fp.depth), z->begin};
                return z;
            }
        }
        for (size_t i = 0; i < t.overflow_.size(); ++i) {
            if (const Zone* z = t.overflow_[i].find_begin(fp.zone_begin, fp.zone_name, fp.zone_loc)) {
                if (ref) *ref = ZoneRef{fp.track, -1 - int32_t(i), z->begin};
                return z;
            }
        }
        return nullptr;
    }
    ZoneRef r = zone_at(fp.track, fp.t, fp.depth);
    if (!r.valid()) return nullptr;
    if (ref) *ref = r;
    return resolve(r);
}

ResolvedFlowPoint TraceModel::resolve_flow_point(uint32_t point) const {
    ResolvedFlowPoint out;
    const FlowPointData* fpp = flows_.get(point);
    if (!fpp) return out;
    const FlowPointData& fp = *fpp;
    const Track& t = *tracks_[fp.track];
    const Stream& s = *streams_[t.stream];
    out.point = point;
    out.flow_id = fp.flow_id;
    out.phase = fp.phase;
    out.source = fp.bound;
    out.name = fp.name;
    out.track = fp.track;
    out.stream = t.stream;
    out.t_local = fp.t;
    out.t_timeline = s.to_timeline(fp.t);
    out.depth = fp.depth;
    out.severity = fp.severity();
    ZoneRef ref;
    if (const Zone* z = find_zone_for_flow(fp, &ref)) {
        out.bound = true;
        out.zone = ref;
        out.depth = z->depth;
        out.zone_begin_timeline = s.to_timeline(z->begin);
        out.zone_end_timeline = z->end == kTimeMax ? kTimeMax : s.to_timeline(z->end);
    }
    return out;
}

std::vector<ResolvedFlowPoint> TraceModel::flow_chain(uint64_t flow_id) const { return flow_chain(flow_id, 100000); }

std::vector<ResolvedFlowPoint> TraceModel::flow_chain(uint64_t flow_id, size_t max_points) const {
    std::vector<ResolvedFlowPoint> out;
    const FlowChain* chain = flow_map_.find(flow_id);
    if (!chain || max_points == 0) return out;
    // Ordered by phase first (begin, steps, end), then time among equal phases (cross-host clock error must not
    // reverse arrows), then storage order. The key needs no binding: select first, bind only what is returned.
    struct Key {
        uint8_t phase;
        int64_t t;
        uint32_t seq;
        uint32_t point;
    };
    std::vector<Key> keys;
    keys.reserve(std::min<size_t>(chain->count, 100000));
    for (uint32_t i = chain->head; i != kNone && keys.size() < 100000; i = flows_[i].next) {
        const FlowPointData& fp = flows_[i];
        const Stream& s = *streams_[tracks_[fp.track]->stream];
        keys.push_back(Key{fp.phase, s.to_timeline(fp.t), static_cast<uint32_t>(keys.size()), i});
    }
    auto less = [](const Key& a, const Key& b) {
        if (a.phase != b.phase) return a.phase < b.phase;
        if (a.t != b.t) return a.t < b.t;
        return a.seq < b.seq;
    };
    if (keys.size() > max_points) {
        std::partial_sort(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(max_points), keys.end(), less);
        keys.resize(max_points);
    } else {
        std::sort(keys.begin(), keys.end(), less);
    }
    out.reserve(keys.size());
    for (const Key& k : keys) out.push_back(resolve_flow_point(k.point));
    return out;
}

uint32_t TraceModel::flow_chain_size(uint64_t flow_id) const {
    const FlowChain* chain = flow_map_.find(flow_id);
    return chain ? chain->count : 0;
}

std::vector<uint64_t> TraceModel::zone_flows(const ZoneRef& r) const {
    std::vector<uint64_t> ids;
    const Zone* z = resolve(r);
    if (!z) return ids;
    const Track& t = *tracks_[r.track];
    if (z->payload) {
        Payload p = payload(t.stream, z->payload);
        for (auto& [ph, id] : p.flows) ids.push_back(id);
    }
    // Standalone flow points on this track inside the zone that bind to exactly this zone.
    int64_t end = z->end;
    t.flow_index_.for_range(z->begin, end, [&](const FlowIndexEntry& e) {
        const FlowPointData& fp = flows_[e.point];
        if (fp.bound != 0) return;
        ZoneRef br;
        if (find_zone_for_flow(fp, &br) && br == r) ids.push_back(fp.flow_id);
    });
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

std::vector<uint64_t> TraceModel::flows_in_range(int64_t t0, int64_t t1, const std::vector<uint32_t>& tracks) const {
    std::vector<uint64_t> ids;
    auto visit = [&](const Track& t) {
        const Stream& s = *streams_[t.stream];
        t.flow_index_.for_range(s.to_local(t0), s.to_local(t1),
                                [&](const FlowIndexEntry& e) { ids.push_back(flows_[e.point].flow_id); });
    };
    if (tracks.empty()) {
        for (const auto& tp : tracks_) visit(*tp);
    } else {
        for (uint32_t ti : tracks)
            if (ti < tracks_.size()) visit(*tracks_[ti]);
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

// ---------------------------------------------------------------------------------------------------------------
// Severity search (warnings / errors)
// ---------------------------------------------------------------------------------------------------------------
namespace {

bool at_least(proto::Severity s, proto::Severity min) { return uint8_t(s) >= uint8_t(min); }

// True if block bi of `s` holds no item with severity >= want (only item types with a severity keep the maximum).
template <class T, uint32_t K>
bool block_below(const BlockSeries<T, K>& s, size_t bi, uint8_t want) {
    if constexpr (BlockSeries<T, K>::kHasSeverity) return s.block_max_severity()[bi] < want;
    else return false;
}

// Index of the item of `s` nearest to local time t that passes pred - forward: the first with x.t > t; backward: the
// last with x.t < t - scanning no further than stop(x.t) allows. Blocks without an item of severity >= want are
// skipped whole. ~0ull if none.
template <class T, uint32_t K, class Stop, class Pred>
uint64_t series_nearest(const BlockSeries<T, K>& s, int64_t t, bool forward, uint8_t want, Stop&& stop, Pred&& pred) {
    using Pos = typename BlockSeries<T, K>::Pos;
    if (s.empty()) return ~0ull;
    const auto& blocks = s.blocks();
    auto index = [&](size_t bi, size_t i) {
        return s.index_of(Pos{static_cast<uint32_t>(bi), static_cast<uint32_t>(i)});
    };
    if (forward) {
        if (t == kTimeMax) return ~0ull;
        const Pos b = s.lower_bound(t + 1);
        for (size_t bi = b.block; bi < blocks.size(); ++bi) {
            const auto& blk = blocks[bi];
            const size_t from = bi == b.block ? b.idx : 0;
            if (from >= blk.size() || stop(blk[from].t)) return ~0ull;
            if (block_below(s, bi, want)) continue;
            for (size_t i = from; i < blk.size(); ++i) {
                if (stop(blk[i].t)) return ~0ull;
                if (pred(blk[i])) return index(bi, i);
            }
        }
        return ~0ull;
    }
    const Pos e = s.lower_bound(t);  // the items before it have x.t < t
    for (size_t bi = std::min<size_t>(e.block, blocks.size() - 1) + 1; bi-- > 0;) {
        const auto& blk = blocks[bi];
        const size_t n = bi == e.block ? e.idx : blk.size();
        if (n == 0) continue;
        if (stop(blk[n - 1].t)) return ~0ull;
        if (block_below(s, bi, want)) continue;
        for (size_t i = n; i-- > 0;) {
            if (stop(blk[i].t)) return ~0ull;
            if (pred(blk[i])) return index(bi, i);
        }
    }
    return ~0ull;
}

// f(item, index) for the items of `s` with t in [l0, l1], skipping blocks without an item of severity >= want.
template <class T, uint32_t K, class F>
void series_range(const BlockSeries<T, K>& s, int64_t l0, int64_t l1, uint8_t want, F&& f) {
    const auto& blocks = s.blocks();
    const auto b = s.lower_bound(l0);
    for (size_t bi = b.block; bi < blocks.size(); ++bi) {
        const auto& blk = blocks[bi];
        const size_t from = bi == b.block ? b.idx : 0;
        if (from >= blk.size() || blk[from].t > l1) return;
        if (block_below(s, bi, want)) continue;
        for (size_t i = from; i < blk.size(); ++i) {
            if (blk[i].t > l1) return;
            f(blk[i], s.index_of({static_cast<uint32_t>(bi), static_cast<uint32_t>(i)}));
        }
    }
}

// Total order of SeverityItems: timeline time, track, kind, then the item's position (zone row, series, index).
bool item_before(const SeverityItem& a, const SeverityItem& b) {
    if (a.t_timeline != b.t_timeline) return a.t_timeline < b.t_timeline;
    if (a.track != b.track) return a.track < b.track;
    if (a.kind != b.kind) return a.kind < b.kind;
    if (a.zone.lane != b.zone.lane) return a.zone.lane < b.zone.lane;
    if (a.series != b.series) return a.series < b.series;
    return a.index < b.index;
}

// The local times of `s` whose timeline time lies in [t0, t1], as [l0, l1]; false when there are none.
// Stream::to_timeline is monotone but saturates, and to_local does not invert it there: with an extreme offset a
// stream's items all sit at INT64_MIN or INT64_MAX on the timeline, and to_local(INT64_MAX) lies before them. So a
// bound that to_local does not give exactly is searched for (64 steps of to_timeline).
bool local_range(const Stream& s, int64_t t0, int64_t t1, int64_t& l0, int64_t& l1) {
    if (t0 > t1) return false;
    auto unbias = [](uint64_t u) { return static_cast<int64_t>(u ^ (1ull << 63)); };  // 0 -> INT64_MIN
    // The first local time whose timeline time is >= t; false when there is none.
    auto first_at_least = [&](int64_t t, int64_t& out) {
        const int64_t guess = s.to_local(t);
        if (s.to_timeline(guess) >= t && (guess == kTimeMin || s.to_timeline(guess - 1) < t)) {
            out = guess;
            return true;
        }
        if (s.to_timeline(kTimeMax) < t) return false;
        uint64_t lo = 0, hi = ~0ull;
        while (lo < hi) {
            const uint64_t mid = lo + (hi - lo) / 2;
            if (s.to_timeline(unbias(mid)) >= t) hi = mid;
            else lo = mid + 1;
        }
        out = unbias(lo);
        return true;
    };
    if (!first_at_least(t0, l0)) return false;
    int64_t after = 0;  // the first local time beyond t1
    if (t1 == kTimeMax || !first_at_least(t1 + 1, after)) l1 = kTimeMax;
    else if (after == kTimeMin) return false;
    else l1 = after - 1;
    return l0 <= l1;
}

// The local time from which the strict searches (ZoneLane::find_severity, series_nearest) find the items of `s`
// after (forward) / before timeline time t; false when no local time of `s` lies there (see local_range).
bool search_from(const Stream& s, int64_t t, bool forward, int64_t& tl) {
    int64_t l0 = 0, l1 = 0;
    if (forward) {
        if (t == kTimeMax || !local_range(s, t + 1, kTimeMax, l0, l1)) return false;
        tl = l0 == kTimeMin ? kTimeMin : l0 - 1;
    } else {
        if (t == kTimeMin || !local_range(s, kTimeMin, t - 1, l0, l1)) return false;
        tl = l1 == kTimeMax ? kTimeMax : l1 + 1;
    }
    return true;
}

}  // namespace

SeverityItem TraceModel::find_next_severity(int64_t t, proto::Severity min_severity, uint32_t track) const {
    return find_severity(t, true, min_severity, track);
}

SeverityItem TraceModel::find_prev_severity(int64_t t, proto::Severity min_severity, uint32_t track) const {
    return find_severity(t, false, min_severity, track);
}

SeverityItem TraceModel::find_next_severity(const SeverityItem& after, proto::Severity min_severity,
                                            uint32_t track) const {
    return step_severity(after, true, min_severity, track);
}

SeverityItem TraceModel::find_prev_severity(const SeverityItem& before, proto::Severity min_severity,
                                            uint32_t track) const {
    return step_severity(before, false, min_severity, track);
}

SeverityItem TraceModel::step_severity(const SeverityItem& cur, bool forward, proto::Severity min,
                                       uint32_t only) const {
    if (!cur.valid()) return {};
    // The neighbour of cur among the items at its own time (in item order), else the nearest one at another time.
    const std::vector<SeverityItem> same =
        severity_items(cur.t_timeline, cur.t_timeline, min, only, std::numeric_limits<size_t>::max());
    if (forward) {
        for (const SeverityItem& x : same)
            if (item_before(cur, x)) return x;
    } else {
        for (auto it = same.rbegin(); it != same.rend(); ++it)
            if (item_before(*it, cur)) return *it;
    }
    return find_severity(cur.t_timeline, forward, min, only);
}

const Zone* TraceModel::zone_of(const SeverityItem& it) const {
    if (it.kind != ItemKind::Zone || !it.valid()) return nullptr;
    const ZoneLane* l = lane(it.zone.track, it.zone.lane);
    if (!l) return nullptr;
    const ZoneLane::Pos p = l->pos_of(it.index);
    if (!l->valid(p) || l->at(p).begin != it.zone.begin) return resolve(it.zone);  // the model changed since
    return &l->at(p);
}

SeverityItem TraceModel::find_severity(int64_t t, bool forward, proto::Severity min, uint32_t only) const {
    SeverityItem best;
    if (only != kNone && only >= tracks_.size()) return best;
    // Tracks whose counts rule out a hit are skipped (Info matches every item: nothing to skip).
    auto counted = [&](const Track& tr) { return min == proto::Severity::Info || tr.severity_count(min) > 0; };
    auto make = [&](ItemKind kind, proto::Severity sev, uint32_t ti, int64_t local) {
        SeverityItem it;
        it.kind = kind;
        it.severity = sev;
        it.track = ti;
        it.stream = tracks_[ti]->stream;
        it.t_local = local;
        it.t_timeline = streams_[it.stream]->to_timeline(local);
        return it;
    };
    auto consider = [&](const SeverityItem& it) {
        if (!best.valid()) {
            best = it;
            return;
        }
        if (it.t_timeline != best.t_timeline) {
            if (forward ? it.t_timeline < best.t_timeline : it.t_timeline > best.t_timeline) best = it;
            return;
        }
        // Tie: the first in item order going forward, the last going backward (so that stepping with the
        // SeverityItem overloads from here visits the other items at that time).
        if (forward ? item_before(it, best) : item_before(best, it)) best = it;
    };
    const uint8_t want = static_cast<uint8_t>(min);
    // Items of stream s at local time `local` cannot beat the best hit any more (equal times still can: ties).
    auto stop_for = [&](const Stream& s) {
        return [&best, &s, forward](int64_t local) {
            if (!best.valid()) return false;
            const int64_t tt = s.to_timeline(local);
            return forward ? tt > best.t_timeline : tt < best.t_timeline;
        };
    };

    auto visit_track = [&](const Track& tr) {
        if (!counted(tr)) return;
        const Stream& s = *streams_[tr.stream];
        int64_t tl = 0;
        if (!search_from(s, t, forward, tl)) return;
        auto rows = [&](const std::vector<ZoneLane>& lanes, bool overflow) {
            for (size_t i = 0; i < lanes.size(); ++i) {
                const ZoneLane& l = lanes[i];
                const ZoneLane::Pos p = l.find_severity(tl, forward, min);
                if (!l.valid(p)) continue;
                const Zone& z = l.at(p);
                SeverityItem it = make(ItemKind::Zone, z.severity(), tr.index, z.begin);
                it.zone = ZoneRef{tr.index, overflow ? -1 - int32_t(i) : int32_t(i), z.begin};
                it.index = l.index_of(p);
                consider(it);
            }
        };
        rows(tr.lanes_, false);
        rows(tr.overflow_, true);
        const uint64_t ii = series_nearest(tr.instants_, tl, forward, want, stop_for(s),
                                           [&](const Instant& x) { return at_least(x.severity(), min); });
        if (ii != ~0ull) {
            const Instant& x = tr.instants_[ii];
            SeverityItem it = make(ItemKind::Instant, x.severity(), tr.index, x.t);
            it.index = ii;
            consider(it);
        }
        // The flow index keeps no severity per block (every entry would be looked up): only tracks with such points.
        const uint64_t fi =
            min != proto::Severity::Info && tr.flow_problems_ == 0
                ? ~0ull
                : series_nearest(tr.flow_index_, tl, forward, want, stop_for(s), [&](const FlowIndexEntry& e) {
                      const FlowPointData* fp = flows_.get(e.point);
                      return fp && fp->bound == 0 && at_least(fp->severity(), min);
                  });
        if (fi != ~0ull) {
            const FlowIndexEntry& e = tr.flow_index_[fi];
            SeverityItem it = make(ItemKind::Flow, flows_[e.point].severity(), tr.index, e.t);
            it.flow_point = e.point;
            it.index = fi;
            consider(it);
        }
    };
    // Messages, counter samples and frame marks are kept per stream, each with the track that recorded it.
    auto visit_stream = [&](const Stream& s) {
        auto track_ok = [&](uint32_t ti) {
            return only == kNone ? ti < tracks_.size() && counted(*tracks_[ti]) : ti == only;
        };
        int64_t tl = 0;
        if (!search_from(s, t, forward, tl)) return;
        const uint64_t mi = series_nearest(s.messages_, tl, forward, want, stop_for(s), [&](const LogMessage& x) {
            return at_least(x.severity(), min) && track_ok(x.track);
        });
        if (mi != ~0ull) {
            const LogMessage& x = s.messages_[mi];
            SeverityItem it = make(ItemKind::Message, x.severity(), x.track, x.t);
            it.index = mi;
            consider(it);
        }
        for (uint32_t ci = 0; ci < s.counters_.size(); ++ci) {
            const auto& samples = s.counters_[ci].samples_;
            const uint64_t k = series_nearest(samples, tl, forward, want, stop_for(s), [&](const CounterSample& x) {
                return at_least(x.severity(), min) && track_ok(x.track);
            });
            if (k == ~0ull) continue;
            const CounterSample& x = samples[k];
            SeverityItem it = make(ItemKind::Counter, x.severity(), x.track, x.t);
            it.series = ci;
            it.index = k;
            consider(it);
        }
        for (uint32_t fi = 0; fi < s.frames_.size(); ++fi) {
            const auto& marks = s.frames_[fi].marks;
            const uint64_t k = series_nearest(marks, tl, forward, want, stop_for(s), [&](const FrameMark& x) {
                return at_least(x.severity(), min) && track_ok(x.track);
            });
            if (k == ~0ull) continue;
            const FrameMark& x = marks[k];
            SeverityItem it = make(ItemKind::Frame, x.severity(), x.track, x.t);
            it.series = fi;
            it.index = k;
            consider(it);
        }
    };

    if (only != kNone) {
        visit_track(*tracks_[only]);
        if (counted(*tracks_[only])) visit_stream(*streams_[tracks_[only]->stream]);
        return best;
    }
    for (const auto& tp : tracks_) visit_track(*tp);
    for (const auto& sp : streams_) {
        const bool any = std::any_of(sp->tracks_.begin(), sp->tracks_.end(),
                                     [&](uint32_t ti) { return ti < tracks_.size() && counted(*tracks_[ti]); });
        if (any) visit_stream(*sp);
    }
    return best;
}

template <class F>
void TraceModel::for_each_severity_item(int64_t t0, int64_t t1, proto::Severity min, uint32_t only, F&& f) const {
    if (t0 > t1 || (only != kNone && only >= tracks_.size())) return;
    const uint8_t want = static_cast<uint8_t>(min);
    auto counted = [&](const Track& tr) { return min == proto::Severity::Info || tr.severity_count(min) > 0; };
    auto make = [&](ItemKind kind, proto::Severity sev, uint32_t ti, int64_t local) {
        SeverityItem it;
        it.kind = kind;
        it.severity = sev;
        it.track = ti;
        it.stream = tracks_[ti]->stream;
        it.t_local = local;
        it.t_timeline = streams_[it.stream]->to_timeline(local);
        return it;
    };
    auto visit_track = [&](const Track& tr) {
        if (!counted(tr)) return;
        const Stream& s = *streams_[tr.stream];
        int64_t l0 = 0, l1 = 0;
        if (!local_range(s, t0, t1, l0, l1)) return;
        auto rows = [&](const std::vector<ZoneLane>& lanes, bool overflow) {
            for (size_t i = 0; i < lanes.size(); ++i) {
                const ZoneLane& l = lanes[i];
                for (ZoneLane::Pos p = l.lower_bound_begin(l0); l.valid(p);) {
                    const Zone& z = l.at(p);
                    if (z.begin > l1) break;
                    if (l.blocks()[p.block].max_severity < want) {  // nothing in the rest of this block
                        p = ZoneLane::Pos{p.block + 1, 0};
                        continue;
                    }
                    if (at_least(z.severity(), min)) {
                        SeverityItem it = make(ItemKind::Zone, z.severity(), tr.index, z.begin);
                        it.zone = ZoneRef{tr.index, overflow ? -1 - int32_t(i) : int32_t(i), z.begin};
                        it.index = l.index_of(p);
                        f(it);
                    }
                    l.next(p);
                }
            }
        };
        rows(tr.lanes_, false);
        rows(tr.overflow_, true);
        series_range(tr.instants_, l0, l1, want, [&](const Instant& x, uint64_t idx) {
            if (!at_least(x.severity(), min)) return;
            SeverityItem it = make(ItemKind::Instant, x.severity(), tr.index, x.t);
            it.index = idx;
            f(it);
        });
        // The flow index keeps no severity per block: walked only when the track has such points.
        if (min == proto::Severity::Info || tr.flow_problems_ > 0)
            series_range(tr.flow_index_, l0, l1, want, [&](const FlowIndexEntry& e, uint64_t idx) {
                const FlowPointData* fp = flows_.get(e.point);
                if (!fp || fp->bound != 0 || !at_least(fp->severity(), min)) return;
                SeverityItem it = make(ItemKind::Flow, fp->severity(), tr.index, e.t);
                it.flow_point = e.point;
                it.index = idx;
                f(it);
            });
    };
    auto visit_stream = [&](const Stream& s) {
        auto ok = [&](proto::Severity sev, uint32_t ti) {
            if (!at_least(sev, min)) return false;
            return only == kNone ? ti < tracks_.size() && counted(*tracks_[ti]) : ti == only;
        };
        int64_t l0 = 0, l1 = 0;
        if (!local_range(s, t0, t1, l0, l1)) return;
        series_range(s.messages_, l0, l1, want, [&](const LogMessage& x, uint64_t idx) {
            if (!ok(x.severity(), x.track)) return;
            SeverityItem it = make(ItemKind::Message, x.severity(), x.track, x.t);
            it.index = idx;
            f(it);
        });
        for (uint32_t ci = 0; ci < s.counters_.size(); ++ci)
            series_range(s.counters_[ci].samples_, l0, l1, want, [&](const CounterSample& x, uint64_t idx) {
                if (!ok(x.severity(), x.track)) return;
                SeverityItem it = make(ItemKind::Counter, x.severity(), x.track, x.t);
                it.series = ci;
                it.index = idx;
                f(it);
            });
        for (uint32_t fi = 0; fi < s.frames_.size(); ++fi)
            series_range(s.frames_[fi].marks, l0, l1, want, [&](const FrameMark& x, uint64_t idx) {
                if (!ok(x.severity(), x.track)) return;
                SeverityItem it = make(ItemKind::Frame, x.severity(), x.track, x.t);
                it.series = fi;
                it.index = idx;
                f(it);
            });
    };
    if (only != kNone) {
        visit_track(*tracks_[only]);
        if (counted(*tracks_[only])) visit_stream(*streams_[tracks_[only]->stream]);
        return;
    }
    for (const auto& tp : tracks_) visit_track(*tp);
    for (const auto& sp : streams_) {
        const bool any = std::any_of(sp->tracks_.begin(), sp->tracks_.end(),
                                     [&](uint32_t ti) { return ti < tracks_.size() && counted(*tracks_[ti]); });
        if (any) visit_stream(*sp);
    }
}

std::vector<SeverityItem> TraceModel::severity_items(int64_t t0, int64_t t1, proto::Severity min, uint32_t only,
                                                     size_t max_items) const {
    std::vector<SeverityItem> out;
    if (max_items == 0) return out;
    for_each_severity_item(t0, t1, min, only, [&](const SeverityItem& it) {
        out.push_back(it);
        // Keeps memory bounded for a small max_items over many hits (e.g. min Info): only the first max_items survive.
        if (out.size() < 4096 || out.size() / 2 < max_items) return;
        std::nth_element(out.begin(), out.begin() + std::ptrdiff_t(max_items), out.end(), item_before);
        out.resize(max_items);
    });
    std::sort(out.begin(), out.end(), item_before);
    if (out.size() > max_items) out.resize(max_items);
    return out;
}

std::vector<proto::Severity> TraceModel::severity_columns(int64_t t0, int64_t t1, uint32_t columns,
                                                          uint32_t only) const {
    std::vector<proto::Severity> out(columns, proto::Severity::Info);
    if (columns == 0 || t1 < t0) return out;
    // Column width (ns), > 0. (The difference in int64 first: absolute times near 1e18 have a double ulp of 128 ns.)
    // (A range wider than INT64_MAX saturates the difference: then in double, where the ulp no longer matters.)
    auto span = [](int64_t a, int64_t b) {
        const int64_t d = sat_sub(a, b);
        return d == INT64_MAX ? double(a) - double(b) : double(d);
    };
    const double w = (span(t1, t0) + 1.0) / double(columns);
    for_each_severity_item(t0, t1, proto::Severity::Warning, only, [&](const SeverityItem& it) {
        const auto c = uint32_t(std::clamp(std::floor(span(it.t_timeline, t0) / w), 0.0, double(columns - 1)));
        if (uint8_t(it.severity) > uint8_t(out[c])) out[c] = it.severity;
    });
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Range statistics keyed by name text
// ---------------------------------------------------------------------------------------------------------------
std::vector<NameStats> TraceModel::range_statistics(int64_t t0, int64_t t1, const StatsOptions& opt) const {
    struct Acc {
        int64_t total = 0;
        DurationHistogram hist;     // also the count, minimum and maximum
        const Zone* rep = nullptr;  // a zone of the key (names the accumulator)
    };
    // Accumulators by the zone's raw name reference: z.name if set, else its source location (1 << 32 | loc) or,
    // for a fiber slice, its fiber track (2 << 32 | loc). The texts are resolved once per key afterwards: per zone
    // only a multiply and (usually) one probe of an open-addressing table, at most half full, of indices into accs.
    constexpr uint64_t kEmptyKey = ~0ull;
    struct Slot {
        uint64_t key = kEmptyKey;
        uint32_t acc = 0;
    };
    std::vector<Acc> accs;
    std::vector<Slot> table(64);
    int shift = 64 - 6;  // table.size() == 1 << (64 - shift)
    auto slot_of = [&](uint64_t key) {
        size_t i = static_cast<size_t>((key * 0x9e3779b97f4a7c15ull) >> shift);
        while (table[i].key != key && table[i].key != kEmptyKey) i = (i + 1) & (table.size() - 1);
        return i;
    };
    auto add_key = [&](uint64_t key, const Zone& z) -> Acc& {
        if ((accs.size() + 1) * 2 > table.size()) {
            std::vector<Slot> old(table.size() * 2);
            old.swap(table);
            --shift;
            for (const Slot& s : old)
                if (s.key != kEmptyKey) table[slot_of(s.key)] = s;
        }
        table[slot_of(key)] = Slot{key, static_cast<uint32_t>(accs.size())};
        accs.push_back(Acc{0, {}, &z});
        return accs.back();
    };
    auto visit_track = [&](const Track& t) {
        const Stream& s = *streams_[t.stream];
        const int64_t l0 = s.to_local(t0), l1 = s.to_local(t1);
        auto visit_lane = [&](const ZoneLane& lane) {
            lane.for_each_visible(l0, l1, [&](const Zone& z) {
                const bool fiber = (z.flags & zflags::FiberSlice) != 0;
                if (fiber && !opt.include_fiber_slices) return;
                if (opt.contained_only && (z.begin < l0 || z.end > l1)) return;
                int64_t d = opt.clip ? sat_sub(std::min(z.end, l1), std::max(z.begin, l0)) : z.duration();
                if (d < 0) d = 0;
                const uint64_t key = z.name ? z.name : ((fiber ? 2ull : 1ull) << 32 | z.loc);
                const Slot& sl = table[slot_of(key)];
                Acc& a = sl.key == key ? accs[sl.acc] : add_key(key, z);  // used before the next add_key
                a.total = sat_add(a.total, d);
                a.hist.add(d);
            });
        };
        for (const ZoneLane& l : t.lanes_) visit_lane(l);
        for (const ZoneLane& l : t.overflow_) visit_lane(l);
    };
    if (opt.tracks.empty()) {
        for (const auto& tp : tracks_) visit_track(*tp);
    } else {
        for (uint32_t ti : opt.tracks)
            if (ti < tracks_.size()) visit_track(*tracks_[ti]);
    }
    std::string filter = opt.filter;
    std::transform(filter.begin(), filter.end(), filter.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    auto passes = [&](std::string_view name) {
        if (filter.empty()) return true;
        std::string n(name);
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return n.find(filter) != std::string::npos;
    };
    // Merge by text: a canonical string id (zone_name_id) for named zones, the fiber's track name for unnamed fiber
    // slices. Several keys can share a text (a name and a source location's name, placeholders resolved later to
    // distinct ids of equal text), so the merge by text honours "keyed by text".
    std::unordered_map<std::string, Acc> merged;
    for (Acc& a : accs) {
        const Zone& z = *a.rep;
        const bool by_track = (z.flags & zflags::FiberSlice) && !z.name;
        Acc& dst = merged[std::string(by_track ? zone_name(z) : strings_.text(zone_name_id(z)))];
        dst.total = sat_add(dst.total, a.total);
        if (dst.hist.empty()) dst.hist = std::move(a.hist);  // the usual case: one key per text
        else dst.hist.merge(a.hist);
    }
    std::vector<NameStats> out;
    out.reserve(merged.size());
    for (auto& [name, a] : merged) {
        if (!passes(name)) continue;
        NameStats ns;
        ns.name = name;
        ns.count = a.hist.count();
        ns.total_ns = a.total;
        ns.min_ns = a.hist.min_value();
        ns.max_ns = a.hist.max_value();
        ns.hist = std::move(a.hist);
        out.push_back(std::move(ns));
    }
    std::sort(out.begin(), out.end(), [](const NameStats& a, const NameStats& b) {
        return a.total_ns != b.total_ns ? a.total_ns > b.total_ns : a.name < b.name;
    });
    return out;
}

}  // namespace svkt::reader
