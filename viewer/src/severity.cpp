#include "severity.hpp"

#include <algorithm>
#include <cmath>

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
    std::vector<proto::Severity> out(columns, proto::Severity::Info);
    if (columns == 0 || t1 < t0) return out;
    // Column width (ns), > 0. (The difference in int64 first: absolute times near 1e18 have a double ulp of 128 ns.)
    const int64_t d = sat_sub(t1, t0);
    const double w = ((d == INT64_MAX ? double(t1) - double(t0) : double(d)) + 1.0) / double(columns);
    auto column_of = [&](int64_t t) {
        return uint32_t(std::clamp(std::floor(double(sat_sub(t, t0)) / w), 0.0, double(columns - 1)));
    };
    // Errors first, then warnings (a column whose first problem is a warning may still hold an error later).
    for (const proto::Severity min : {proto::Severity::Error, proto::Severity::Warning}) {
        int64_t t = sat_sub(t0, 1);
        for (uint32_t guard = 0; guard <= columns; ++guard) {
            const SeverityItem it = m.find_next_severity(t, min);
            if (!it.valid() || it.t_timeline > t1) break;
            const uint32_t c = column_of(it.t_timeline);
            out[c] = max_severity(out[c], it.severity);
            // Continue after this column: its last time is t0 + ceil((c + 1) * w) - 1 (find_next is strict).
            const double end = std::ceil(double(c + 1) * w) - 1.0;
            const int64_t next = end >= 9.2e18 ? kTimeMax : sat_add(t0, int64_t(end));
            if (next >= t1) break;
            t = std::max(next, it.t_timeline);
        }
    }
    return out;
}

}  // namespace svkt::viewer
