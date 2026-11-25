// Related zones: transitive closure over nesting and flow arrows (see related.hpp).
#include <svkt/reader/related.hpp>

#include <algorithm>

namespace svkt::reader {

void RelatedSearch::reset(const TraceModel& m, const ZoneRef& start, RelatedDirection dir, size_t max_zones) {
    start_ = start;
    dir_ = dir;
    max_zones_ = max_zones;
    flow_gen_ = m.flow_generation();
    data_gen_ = m.data_generation();
    queue_.clear();
    head_ = 0;
    cur_ = Current{};
    seen_.clear();
    zones_.clear();
    points_.clear();
    flows_.clear();
    flow_seen_.clear();
    chains_.clear();
    truncated_ = false;
    full_ = false;
    if (const Zone* z = m.resolve(start)) {
        seen_.insert(start);
        queue_.push_back(Node{start, z->depth, false, false});
    }
}

bool RelatedSearch::run(const TraceModel& m, size_t max_work) {
    size_t work = 0;
    while (!full_) {
        if (!cur_.active) {
            if (head_ >= queue_.size()) break;
            const Node n = queue_[head_++];  // a copy: expansion appends to queue_
            start_node(m, n);
            ++work;
        } else {
            work += step(m, max_work > work ? max_work - work : 1);
        }
        if (work >= max_work) break;
    }
    if (full_) {
        head_ = queue_.size();
        cur_.active = false;
    }
    return done();
}

bool RelatedSearch::add_zone(const ZoneRef& r, const Zone& z, bool anc_covered, bool desc_covered, bool up_only) {
    if (full_) return false;
    if (seen_.count(r)) return true;
    if (zones_.size() >= max_zones_) {
        truncated_ = full_ = true;
        return false;
    }
    seen_.insert(r);
    queue_.push_back(Node{r, z.depth, anc_covered, desc_covered, up_only});
    zones_.push_back(RelatedZone{r, z.end, z.depth});
    return true;
}

bool RelatedSearch::add(const TraceModel& m, const ZoneRef& r, bool anc_covered, bool desc_covered) {
    if (full_) return false;
    if (seen_.count(r)) return true;
    const Zone* z = m.resolve(r);
    return z ? add_zone(r, *z, anc_covered, desc_covered) : true;
}

const Zone* RelatedSearch::resolve(const TraceModel& m, ZoneRef& r, uint16_t depth) const {
    if (const Zone* z = m.resolve(r)) return z;
    // An open zone that closed since it was queued now lives in its depth lane (or an overflow row).
    if (r.lane != ZoneRef::kOpenLane || r.track >= m.tracks().size()) return nullptr;
    const Track& t = m.track(r.track);
    if (depth < t.lanes().size()) {
        if (const Zone* z = t.lanes()[depth].find_begin(r.begin)) {
            r.lane = int32_t(depth);
            return z;
        }
    }
    for (size_t i = 0; i < t.overflow_lanes().size(); ++i) {
        if (const Zone* z = t.overflow_lanes()[i].find_begin(r.begin)) {
            if (z->depth != depth) continue;
            r.lane = -1 - int32_t(i);
            return z;
        }
    }
    return nullptr;
}

void RelatedSearch::start_node(const TraceModel& m, const Node& n) {
    cur_.active = false;
    ZoneRef r = n.ref;
    const Zone* z = resolve(m, r, n.depth);
    if (!z) return;  // evicted meanwhile
    cur_ = Current{};
    cur_.active = true;
    cur_.n = n;
    cur_.n.ref = r;
    cur_.z = *z;
}

void RelatedSearch::note_flow(uint64_t id) {
    if (flow_seen_.insert(id).second) flows_.push_back(id);
}

RelatedSearch::Chain& RelatedSearch::chain(const TraceModel& m, uint64_t id, bool* fresh) {
    auto it = chains_.find(id);
    *fresh = it == chains_.end();
    if (!*fresh) return it->second;
    Chain& c = chains_[id];
    const std::vector<ResolvedFlowPoint> pts = m.flow_chain(id, kMaxChainPoints);
    if (m.flow_chain_size(id) > pts.size()) truncated_ = true;
    const uint32_t n = static_cast<uint32_t>(pts.size());
    c.refs.reserve(n);
    for (const ResolvedFlowPoint& p : pts) c.refs.push_back(p.bound ? p.zone : ZoneRef{});
    // Nearest bound point with a different zone on each side: a zone holding many consecutive points of the chain
    // (a loop recording steps) must not make every visit walk over its own points.
    c.prev.assign(n, kNone);
    c.next.assign(n, kNone);
    uint32_t last = kNone;
    for (uint32_t k = 0; k < n; ++k) {
        if (!c.refs[k].valid()) continue;
        if (last != kNone) c.prev[k] = c.refs[last] == c.refs[k] ? c.prev[last] : last;
        last = k;
    }
    last = kNone;
    for (uint32_t k = n; k-- > 0;) {
        if (!c.refs[k].valid()) continue;
        if (last != kNone) c.next[k] = c.refs[last] == c.refs[k] ? c.next[last] : last;
        last = k;
    }
    if (n > 32)
        for (uint32_t k = 0; k < n; ++k)
            if (c.refs[k].valid()) c.pos[c.refs[k]].push_back(k);
    // Points without a zone, linked to each other so that zoneless() reads only them.
    if (std::any_of(c.refs.begin(), c.refs.end(), [](const ZoneRef& r) { return !r.valid(); })) {
        c.uprev.assign(n, kNone);
        c.unext.assign(n, kNone);
        c.utrack.assign(n, kNone);
        c.ut.assign(n, 0);
        c.umark.assign(n, 0);
        last = kNone;
        for (uint32_t k = 0; k < n; ++k) {
            c.uprev[k] = last;
            if (c.refs[k].valid()) continue;
            c.utrack[k] = pts[k].track;
            c.ut[k] = pts[k].t_local;
            last = k;
        }
        last = kNone;
        for (uint32_t k = n; k-- > 0;) {
            c.unext[k] = last;
            if (!c.refs[k].valid()) last = k;
        }
    }
    return c;
}

// The points without a zone on one side of point k (a point of the zone being expanded), up to the neighbouring
// zone's point or the chain's end: the flow passes them on its way to / from this zone. A point already reached from
// that side ends the walk: the walk that marked it began at a point of this same zone (every zone point between a
// point and its prev / next belongs to that point's zone) and went on to the same neighbour. So a zone that records
// many points of one chain does not read the same stretch once per point.
size_t RelatedSearch::zoneless(Chain& ch, uint64_t id, uint32_t k, uint8_t side) {
    if (ch.umark.empty()) return 0;
    const bool before = side == kBefore;
    const uint32_t stop = before ? ch.prev[k] : ch.next[k];
    size_t work = 0;
    for (uint32_t j = before ? ch.uprev[k] : ch.unext[k]; j != kNone; j = before ? ch.uprev[j] : ch.unext[j]) {
        if (stop != kNone && (before ? j < stop : j > stop)) break;
        if (ch.umark[j] & side) break;
        ++work;
        note_flow(id);
        if (!ch.umark[j]) {
            if (points_.size() < max_zones_) points_.push_back(RelatedPoint{id, ch.utrack[j], ch.ut[j]});
            else truncated_ = true;
        }
        ch.umark[j] |= side;
    }
    return work;
}

size_t RelatedSearch::step(const TraceModel& m, size_t budget) {
    const bool prec = dir_ != RelatedDirection::Following;
    const bool fol = dir_ != RelatedDirection::Preceding;
    size_t work = 1;
    switch (cur_.phase) {
        case Phase::Ancestors:
            if (prec && !cur_.n.anc_covered) work = ancestors(m);
            cur_.phase = Phase::SliceParent;
            break;
        case Phase::SliceParent:
            // Not covered by an ancestor on the fiber: that one may have begun in another slice.
            if (prec) work = slice_parent(m);
            cur_.phase = Phase::FlowPoints;
            break;
        case Phase::FlowPoints: work = flow_points(m, budget); break;
        case Phase::Arrows: work = arrows(m, budget); break;
        case Phase::Descendants:
            if (fol && !cur_.n.desc_covered) work = descendants(m, budget);  // continues with SliceChildren
            else cur_.phase = Phase::SliceChildren;
            break;
        case Phase::SliceChildren:
            // Not covered by a scan on the thread: the slice's children are on its fiber's track.
            if (fol && (cur_.z.flags & zflags::FiberSlice) && cur_.z.loc < m.tracks().size())
                work = descendants(m, budget);
            else cur_.active = false;
            break;
    }
    return std::max<size_t>(work, 1);
}

// The zone containing this zone's begin at every lower depth (as TraceModel::zone_at with an explicit depth: the
// depth lane, else the latest-beginning overflow zone at that depth, else an open zone), in one pass over the
// overflow rows instead of one per depth (depths are 16-bit wire values).
size_t RelatedSearch::ancestors(const TraceModel& m) {
    const Current& c = cur_;
    const uint32_t ti = c.n.ref.track;
    const Track& t = m.track(ti);
    const int64_t tb = c.z.begin;
    const size_t zd = c.z.depth;
    const size_t L = std::min(zd, t.lanes().size());
    // Above a slice reached from its fiber (Connected): the ancestors without their other descendants.
    const bool up = c.n.up_only;
    size_t work = 1;
    std::vector<uint8_t> found(L, 0);
    for (size_t d = 0; d < L; ++d) {
        ++work;
        const Zone* a = t.lanes()[d].find_containing(tb);
        if (!a) continue;
        found[d] = 1;
        // An ancestor that contains this zone entirely has its own ancestors among these; its descendants are not
        // covered (siblings of this zone).
        if (!add_zone(ZoneRef{ti, int32_t(d), a->begin}, *a, a->end >= c.z.end, up, up)) return work;
    }
    struct Best {
        ZoneRef ref;
        const Zone* z = nullptr;
    };
    std::unordered_map<uint32_t, Best> best;  // depth -> overflow zone
    for (size_t i = 0; i < t.overflow_lanes().size(); ++i) {
        t.overflow_lanes()[i].for_each_visible(tb, tb, [&](const Zone& o) {
            ++work;
            if (o.depth >= zd || (o.depth < L && found[o.depth])) return;
            Best& b = best[o.depth];
            if (!b.z || o.begin >= b.z->begin) b = Best{ZoneRef{ti, -1 - int32_t(i), o.begin}, &o};
        });
    }
    for (const auto& [d, b] : best)
        if (!add_zone(b.ref, *b.z, false, up, up)) return work;
    std::unordered_set<uint32_t> open_found;
    for (const Zone& o : t.open_zones()) {
        ++work;
        if (o.depth >= zd || o.begin > tb || (o.depth < L && found[o.depth]) || best.count(o.depth) ||
            !open_found.insert(o.depth).second)
            continue;
        if (!add_zone(ZoneRef{ti, ZoneRef::kOpenLane, o.begin}, o, false, up, up)) return work;
    }
    return work;
}

// The slice in which a fiber zone began (the fiber's slice index). In Connected it is reached upward: see up_only.
size_t RelatedSearch::slice_parent(const TraceModel& m) {
    const Current& c = cur_;
    const uint32_t ti = c.n.ref.track;
    if (m.track(ti).fiber_slices().empty()) return 1;  // no fiber, or no slice retained
    const ZoneRef s = m.fiber_slice_at(ti, c.z.begin);
    if (!s.valid()) return 2;
    if (const Zone* z = m.resolve(s)) add_zone(s, *z, false, false, dir_ == RelatedDirection::Connected);
    return 2;
}

// The zone's flow ids (as TraceModel::zone_flows: its own flows block plus the standalone points inside it that
// bind to it), reading the track's flow index incrementally.
size_t RelatedSearch::flow_points(const TraceModel& m, size_t budget) {
    Current& c = cur_;
    const Track& t = m.track(c.n.ref.track);
    size_t work = 0;
    if (!c.fp_started) {
        c.fp_started = true;
        c.ids.clear();
        // From the model, not c.z: eviction may have moved the payload since c.z was copied (arena compaction).
        const Zone* z = m.resolve(c.n.ref);
        if (z && z->payload) {
            const Payload p = m.payload(t.stream, z->payload);
            for (const auto& f : p.flows) c.ids.push_back(f.second);
        }
        c.fp_t = c.z.begin;
        c.fp_skip = 0;
        c.fp_gen = t.flow_points().evict_generation();
        ++work;
    }
    const auto& idx = t.flow_points();
    // Eviction removed index entries since the last call: the count of entries read at fp_t no longer applies, so
    // read the zone's range again (ids found twice are merged below).
    if (idx.evict_generation() != c.fp_gen) {
        c.fp_gen = idx.evict_generation();
        c.fp_t = c.z.begin;
        c.fp_skip = 0;
    }
    // Skipping what an earlier call read is not charged to the budget: every call must make progress.
    auto p = idx.lower_bound(c.fp_t);
    size_t skipped = 0;
    for (uint64_t k = 0; k < c.fp_skip && idx.valid(p) && idx.at(p).t == c.fp_t; ++k) {
        idx.next(p);
        ++skipped;
    }
    for (; idx.valid(p); idx.next(p)) {
        const FlowIndexEntry& e = idx.at(p);
        if (e.t > c.z.end) break;
        if (work >= budget) {
            if (e.t != c.fp_t) {
                c.fp_t = e.t;
                c.fp_skip = 0;
            }
            return work + skipped;
        }
        ++work;
        if (e.t == c.fp_t) {
            ++c.fp_skip;
        } else {
            c.fp_t = e.t;
            c.fp_skip = 1;
        }
        const FlowPointData* fpp = m.flow_point(e.point);
        if (!fpp) continue;
        const FlowPointData& fp = *fpp;
        if (fp.bound != 0) continue;  // zone-bound points are in the flows block
        const ResolvedFlowPoint rp = m.resolve_flow_point(e.point);
        if (rp.bound && rp.zone == c.n.ref) c.ids.push_back(fp.flow_id);
    }
    std::sort(c.ids.begin(), c.ids.end());
    c.ids.erase(std::unique(c.ids.begin(), c.ids.end()), c.ids.end());
    c.id_i = 0;
    c.phase = Phase::Arrows;
    return work + skipped;
}

// Flow arrows: the nearest bound point (of another zone) before / after each of this zone's points in every chain,
// and the points without a zone on the way there.
size_t RelatedSearch::arrows(const TraceModel& m, size_t budget) {
    Current& c = cur_;
    const bool prec = dir_ != RelatedDirection::Following;
    const bool fol = dir_ != RelatedDirection::Preceding;
    size_t work = 0;
    while (c.id_i < c.ids.size()) {
        if (work >= budget) return work;
        const uint64_t id = c.ids[c.id_i++];
        bool fresh = false;
        Chain& ch = chain(m, id, &fresh);
        work += 1 + (fresh ? ch.refs.size() : 0);
        auto visit = [&](uint32_t k) {
            ++work;
            if (prec) work += zoneless(ch, id, k, kBefore);
            if (fol) work += zoneless(ch, id, k, kAfter);
            if (prec && ch.prev[k] != kNone) {
                note_flow(id);
                if (!add(m, ch.refs[ch.prev[k]], false, false)) return false;
            }
            if (fol && ch.next[k] != kNone) {
                note_flow(id);
                if (!add(m, ch.refs[ch.next[k]], false, false)) return false;
            }
            return true;
        };
        if (ch.refs.size() > 32) {
            auto it = ch.pos.find(c.n.ref);
            if (it == ch.pos.end()) continue;
            for (uint32_t k : it->second)
                if (!visit(k)) return work;
        } else {
            for (uint32_t k = 0; k < ch.refs.size(); ++k)
                if (ch.refs[k] == c.n.ref && !visit(k)) return work;
        }
    }
    c.phase = Phase::Descendants;
    return work;
}

// Descendants: deeper zones inside [begin, end] on this track, resuming by begin time plus the number of zones with
// that begin already examined (lane positions change when the model ingests).
size_t RelatedSearch::descendants(const TraceModel& m, size_t budget) {
    // Everything nested in a descendant is a descendant too, and the ancestors of a descendant in a depth lane are
    // the scanned zone, its ancestors (looked up when wanted) and zones between them, which are descendants as
    // well: both are covered. Overflow rows (CROSS_CONTEXT, overlapping input) get no such shortcut.
    // A slice's children: every zone of its fiber that begins in it, at any depth. One that also ends in it has
    // its own descendants inside the slice, so in this scan (covered); one that outlives it does not.
    Current& sc = cur_;
    const bool kids = sc.phase == Phase::SliceChildren;
    const uint32_t ti = kids ? sc.z.loc : sc.n.ref.track;
    const Track& t = m.track(ti);
    const int64_t zb = sc.z.begin, ze = sc.z.end;
    const uint16_t zd = sc.z.depth;
    // The end of a scan: the descendants go on with the slice's children (step decides whether there are any).
    auto finish = [&] {
        if (kids) {
            sc.active = false;
        } else {
            sc.phase = Phase::SliceChildren;
            sc.li = 0;
            sc.lane_started = false;
        }
    };
    size_t work = 0, skipped = 0;
    while (work < budget) {
        const size_t nl = t.lanes().size(), no = t.overflow_lanes().size();
        const size_t first = kids ? 0 : size_t(zd) + 1;
        const size_t A = nl > first ? nl - first : 0;
        const ZoneLane* lane = nullptr;
        int32_t lane_id = 0;
        if (sc.li < A) {
            lane = &t.lanes()[first + sc.li];
            lane_id = int32_t(first + sc.li);
        } else if (sc.li < A + no) {
            lane = &t.overflow_lanes()[sc.li - A];
            lane_id = -1 - int32_t(sc.li - A);
        } else {
            // Open zones (few), then done. Only an open zone has open descendants; a slice (always closed) can hold
            // the begin of a fiber zone that is still open.
            if (kids) {
                for (const Zone& o : t.open_zones()) {
                    ++work;
                    if (o.begin >= zb && o.begin <= ze &&
                        !add_zone(ZoneRef{ti, ZoneRef::kOpenLane, o.begin}, o, false, false)) {
                        sc.active = false;
                        return work + skipped;
                    }
                }
            } else if (ze == kTimeMax) {
                for (const Zone& o : t.open_zones()) {
                    ++work;
                    if (o.depth > zd && o.begin >= zb &&
                        !add_zone(ZoneRef{ti, ZoneRef::kOpenLane, o.begin}, o, false, true)) {
                        sc.active = false;
                        return work + skipped;
                    }
                }
            }
            finish();
            return work + skipped;
        }
        if (!sc.lane_started) {
            sc.lane_started = true;
            sc.resume_begin = zb;  // zones beginning before the scanned zone cannot be inside it
            sc.resume_skip = 0;
        }
        // Skipping what an earlier call examined is not charged to the budget: every call must make progress.
        ZoneLane::Pos p = lane->lower_bound_begin(sc.resume_begin);
        for (uint64_t k = 0; k < sc.resume_skip && lane->valid(p) && lane->at(p).begin == sc.resume_begin; ++k) {
            lane->next(p);
            ++skipped;
        }
        bool lane_done = true;
        for (; lane->valid(p); lane->next(p)) {
            const Zone& z = lane->at(p);
            if (z.begin > ze) break;
            if (work >= budget) {
                lane_done = false;
                if (z.begin != sc.resume_begin) {
                    sc.resume_begin = z.begin;
                    sc.resume_skip = 0;
                }
                break;
            }
            ++work;
            if (z.begin == sc.resume_begin) {
                ++sc.resume_skip;
            } else {
                sc.resume_begin = z.begin;
                sc.resume_skip = 1;
            }
            bool added = true;
            if (kids) {
                added = add_zone(ZoneRef{ti, lane_id, z.begin}, z, false, lane_id >= 0 && z.end <= ze);
            } else {
                if (z.depth <= zd || z.end > ze) continue;
                added = add_zone(ZoneRef{ti, lane_id, z.begin}, z, lane_id >= 0, true);
            }
            if (!added) {
                sc.active = false;
                return work + skipped;
            }
        }
        if (!lane_done) break;
        ++sc.li;
        sc.lane_started = false;
        ++work;
    }
    return work + skipped;
}

std::vector<RelatedZone> related_zones(const TraceModel& m, const ZoneRef& start, RelatedDirection dir,
                                       size_t max_zones, bool* truncated) {
    RelatedSearch s;
    s.reset(m, start, dir, max_zones);
    s.run(m);
    if (truncated) *truncated = s.truncated();
    return s.zones();
}

}  // namespace svkt::reader
