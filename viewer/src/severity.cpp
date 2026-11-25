#include "severity.hpp"

namespace svkt::viewer {

using namespace svkt::reader;

SeverityItem severity_item_of(const TraceModel& m, const ZoneRef& ref) {
    SeverityItem it;
    if (!ref.valid() || ref.track >= m.tracks().size()) return it;
    const Zone* z = m.resolve(ref);
    if (!z) return it;
    const Track& t = m.track(ref.track);
    it.kind = ItemKind::Zone;
    it.severity = z->severity();
    it.track = ref.track;
    it.stream = t.stream;
    it.t_local = z->begin;
    it.t_timeline = m.stream(t.stream).to_timeline(z->begin);
    it.zone = ref;
    // Its position in its row (the item order's last key); open zones have none.
    if (const ZoneLane* l = m.lane(ref.track, ref.lane)) {
        ZoneLane::Pos p = l->lower_bound_begin(z->begin);
        for (int n = 0; l->valid(p) && n < 65536 && &l->at(p) != z; ++n) l->next(p);
        if (l->valid(p) && &l->at(p) == z) it.index = l->index_of(p);
    }
    return it;
}

SeverityItem step_severity(const TraceModel& m, const SeverityItem& from, bool forward, proto::Severity min,
                           uint32_t track) {
    if (from.valid()) return forward ? m.find_next_severity(from, min, track) : m.find_prev_severity(from, min, track);
    // Only a time: the time overloads are strict, so start one ns outside it. Of the items sharing the time found
    // they return the first in item order going forward and the last going backward.
    return forward ? m.find_next_severity(sat_sub(from.t_timeline, 1), min, track)
                   : m.find_prev_severity(sat_add(from.t_timeline, 1), min, track);
}

std::vector<proto::Severity> severity_columns(const TraceModel& m, int64_t t0, int64_t t1, uint32_t columns) {
    return m.severity_columns(t0, t1, columns);
}

}  // namespace svkt::viewer
