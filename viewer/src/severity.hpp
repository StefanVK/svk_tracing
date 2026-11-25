// SVKT viewer: warnings and errors (the severity of records, PROTOCOL 5.1; DESIGN 4 "Warnings and errors").
//
// Colours, the steps of "next / previous problem", the bounded scan with which the timeline marks clusters of
// instants / messages that hold a warning or an error, and the per-column marks of the overview strip. No ImGui:
// unit-tested headless.
#pragma once

#include <svkt/reader/model.hpp>

#include <cstdint>
#include <vector>

namespace svkt::viewer {

// Colours (0xRRGGBB): warnings orange, errors red.
inline constexpr uint32_t kWarningRgb = 0xffa01e;
inline constexpr uint32_t kErrorRgb = 0xff3838;
inline uint32_t severity_rgb(proto::Severity s) {
    return s == proto::Severity::Error ? kErrorRgb : s == proto::Severity::Warning ? kWarningRgb : 0xb4b4b4;
}
inline bool is_problem(proto::Severity s) { return s != proto::Severity::Info; }
inline proto::Severity max_severity(proto::Severity a, proto::Severity b) { return uint8_t(a) >= uint8_t(b) ? a : b; }
// A stored severity byte (LodItem::max_severity, Block::max_severity): 3 (reserved) reads as Error.
inline proto::Severity severity_of_byte(uint8_t v) {
    return v >= 2 ? proto::Severity::Error : static_cast<proto::Severity>(v);
}

// The item that stands for a zone, of whatever severity: the starting point of a navigation from the selected zone
// (TraceModel's cursor order: time, track, kind, row, index in the row). Invalid if the zone is not available.
reader::SeverityItem severity_item_of(const reader::TraceModel& m, const reader::ZoneRef& ref);

// A navigation start that is only a time (see step_severity): not valid().
inline reader::SeverityItem severity_time_cursor(int64_t t_timeline) {
    reader::SeverityItem it;
    it.t_timeline = t_timeline;
    return it;
}

// Next / previous problem: the item with severity >= min on `track` (reader::kNone: all tracks) that follows (forward)
// or precedes `from` in TraceModel's item order (the cursor overloads of find_next_severity / find_prev_severity, so
// items sharing a time are all visited). `from` not valid(): only a time, from.t_timeline; then the first item at or
// after it (forward) / the last at or before it. Invalid if there is none.
reader::SeverityItem step_severity(const reader::TraceModel& m, const reader::SeverityItem& from, bool forward,
                                   proto::Severity min, uint32_t track = reader::kNone);

// The highest severity of the items of a time-sorted series (instants, messages) with t in [t0, t1]; stops at the
// first error, skips blocks without warnings or errors (BlockSeries::block_max_severity). Every item looked at is
// charged to `budget` (shared by a frame's clusters); when it runs out, what was found so far.
template <class Series>
proto::Severity series_max_severity(const Series& s, int64_t t0, int64_t t1, uint64_t& budget) {
    proto::Severity out = proto::Severity::Info;
    const auto& block_sev = s.block_max_severity();
    for (auto p = s.lower_bound(t0); s.valid(p) && budget > 0;) {
        if (p.block < block_sev.size() && block_sev[p.block] == 0) {  // nothing in the rest of this block
            if (s.blocks()[p.block].back().t > t1) break;
            p = typename Series::Pos{p.block + 1, 0};
            continue;
        }
        const auto& x = s.at(p);
        if (x.t > t1) break;
        --budget;
        out = max_severity(out, x.severity());
        if (out == proto::Severity::Error) break;
        s.next(p);
    }
    return out;
}

// Where the warnings and errors of the whole trace are, for the overview strip: per column of `columns` equal parts of
// [t0, t1] (timeline), the highest severity found there (Info: none). TraceModel::severity_columns: one pass over the
// items. (A find_next_severity per marked column searched every problem track each time: seconds with thousands of
// failed fibers.)
std::vector<proto::Severity> severity_columns(const reader::TraceModel& m, int64_t t0, int64_t t1, uint32_t columns);

}  // namespace svkt::viewer
