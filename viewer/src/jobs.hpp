// SVKT viewer: incremental, time-budgeted queries over the TraceModel.
//
// The model is single-threaded (UI thread) and may hold tens of millions of zones, so anything that scans zones
// (range statistics, find, the filtered message list) runs as a resumable job: advance() does at most `budget_ms`
// of work per frame and resumes next frame. Positions inside lanes are not stable across ingest(), so jobs resume
// by time (begin of the next unprocessed zone) plus a count of already processed zones with that same begin.
#pragma once

#include <svkt/reader/model.hpp>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace svkt::viewer {

// Deadline helper: checks the clock only every 512 calls.
class WorkBudget {
public:
    explicit WorkBudget(double ms);
    bool expired();

private:
    uint64_t deadline_ns_;
    uint32_t n_ = 0;
    bool expired_ = false;
};

// Resumable iteration over all zone rows (depth lanes then overflow rows) of a list of tracks within a local-time
// range. Calls visit(track_index, lane_id, zone) for zones intersecting [l0, l1] of the track's stream.
class ZoneScan {
public:
    struct Range {
        int64_t t0 = reader::kTimeMin, t1 = reader::kTimeMax;  // timeline range
    };
    void reset(const reader::TraceModel& m, const std::vector<uint32_t>& tracks, Range r);
    // Returns true when the scan is complete.
    template <class F>
    bool run(const reader::TraceModel& m, WorkBudget& budget, F&& visit);
    double progress() const;
    bool done() const { return ti_ >= tracks_.size(); }
    uint64_t visited() const { return visited_; }

private:
    std::vector<uint32_t> tracks_;
    Range range_;
    size_t ti_ = 0;
    size_t li_ = 0;  // lane index: [0, lanes) depth lanes, then overflow rows
    bool lane_started_ = false;
    int64_t resume_begin_ = 0;
    uint64_t resume_skip_ = 0;  // zones with begin == resume_begin_ already visited
    uint64_t visited_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// Range statistics (per name text)
// ---------------------------------------------------------------------------------------------------------------
struct StatsRow {
    std::string name;      // "<unnamed>" for the zones without a name (unnamed set)
    bool unnamed = false;  // (a zone really named "<unnamed>" has a row of its own)
    uint64_t count = 0;
    int64_t total_ns = 0, min_ns = 0, max_ns = 0;
    reader::DurationHistogram hist;  // the same durations: percentiles and the distribution tooltip
    double mean_ns() const { return count ? double(total_ns) / double(count) : 0.0; }
};

// Changes whenever range statistics over timeline times may change without the parameters changing: zones added or
// evicted, or a process moved on the timeline (user offset, alignment). O(streams).
uint64_t stats_data_version(const reader::TraceModel& m);

class StatsJob {
public:
    struct Params {
        int64_t t0 = 0, t1 = 0;           // timeline range
        std::vector<uint32_t> tracks;     // empty = all tracks (or all tracks of `stream`)
        uint32_t stream = reader::kNone;  // restrict to one stream (resolved when the job starts; cheap to compare)
        bool include_fiber_slices = false;
        bool clip = false;  // clip durations to the range
        bool operator==(const Params&) const = default;
    };
    void start(const reader::TraceModel& m, const Params& p);
    // Advances; returns true when finished (results() then holds this run's results).
    bool advance(const reader::TraceModel& m, double budget_ms);
    bool running() const { return running_; }
    bool has_results() const { return has_results_; }
    double progress() const { return running_ ? scan_.progress() : 1.0; }
    const Params& params() const { return params_; }  // of the running / last started job
    const Params& result_params() const { return result_params_; }
    const std::vector<StatsRow>& results() const { return results_; }
    uint64_t zones_in_results() const { return result_zones_; }
    uint64_t data_version() const { return data_version_; }  // stats_data_version() when started
    double last_duration_ms() const { return last_ms_; }

private:
    struct Acc {
        uint64_t count = 0;
        int64_t total = 0, mn = reader::kTimeMax, mx = 0;
        reader::DurationHistogram hist;
    };
    Params params_, result_params_;
    ZoneScan scan_;
    std::unordered_map<uint32_t, Acc> by_id_;
    std::unordered_map<std::string, Acc> by_text_;
    std::vector<StatsRow> results_;
    uint64_t result_zones_ = 0, zones_ = 0;
    uint64_t data_version_ = 0;
    uint64_t started_ns_ = 0;
    double last_ms_ = 0;
    bool running_ = false, has_results_ = false;
};

// ---------------------------------------------------------------------------------------------------------------
// Find zones by name or argument
// ---------------------------------------------------------------------------------------------------------------
struct FindHit {
    reader::ZoneRef ref;
    int64_t begin_tl = 0, end_tl = 0;  // timeline times when found (alignment may change later)
    int64_t duration = 0;
    uint32_t name = 0;  // canonical string id (0 for fiber slices: see track)
    uint16_t depth = 0;
    bool by_arg = false;  // the name does not match: one of its arguments does
    proto::Severity severity = proto::Severity::Info;
};

// Whether an argument matches a find query (lower case): the query is part of its key, of its value as the panels
// show it (format_arg_value), or of "key=value"; exact: it equals one of the three. Case-insensitive.
bool arg_matches(const reader::Arg& a, std::string_view needle_lower, bool exact);

class FindJob {
public:
    static constexpr size_t kMaxHits = 50000;
    // Which kMaxHits matches the list keeps when there are more: the first ones of the display sort order, so a
    // sorted list always starts with the true first matches of that order.
    enum class Keep : uint8_t { Earliest, Latest, Shortest, Longest };
    // include_args: a zone also matches when one of its arguments does (arg_matches). skip_streams: processes not
    // searched (sorted stream indices; the viewer passes the hidden ones unless asked to search them too).
    // min_severity: only zones with at least this severity (Warning: warnings and errors); with an empty query, every
    // such zone (tracks without one are not scanned: Track::severity_count). Info with an empty query: no search.
    void start(const reader::TraceModel& m, const std::string& query, bool exact, bool include_fiber_slices,
               Keep keep = Keep::Earliest, bool include_args = false, std::vector<uint32_t> skip_streams = {},
               proto::Severity min_severity = proto::Severity::Info);
    // The zones named exactly `name` (case-sensitive, the way Statistics tells names apart; empty: the zones without
    // a name), not by a part of it nor by an argument: "Find all with this name" and a click on a Statistics row.
    void start_name(const reader::TraceModel& m, const std::string& name, bool include_fiber_slices,
                    Keep keep = Keep::Earliest, std::vector<uint32_t> skip_streams = {},
                    proto::Severity min_severity = proto::Severity::Info);
    // The same search again (text or name) with another keep order or other skipped processes.
    void restart(const reader::TraceModel& m, Keep keep, std::vector<uint32_t> skip_streams);
    bool advance(const reader::TraceModel& m, double budget_ms);
    void clear();
    bool running() const { return running_; }
    bool has_results() const { return has_results_; }
    double progress() const { return running_ ? scan_.progress() : 1.0; }
    const std::string& query() const { return query_; }
    bool exact() const { return exact_; }
    bool fiber_slices() const { return fibers_; }
    bool args() const { return args_; }
    bool by_name() const { return by_name_; }  // started by start_name: query() is the name
    Keep keep() const { return keep_; }
    proto::Severity min_severity() const { return min_severity_; }
    // A search was started (a query, a name, or a severity filter) and not cleared.
    bool active() const { return by_name_ || !query_.empty() || min_severity_ != proto::Severity::Info; }
    const std::vector<uint32_t>& skip_streams() const { return skip_streams_; }
    // An argument that matches the query of the running / last search (whatever include_args was; none by name).
    bool arg_matches(const reader::Arg& a) const { return !by_name_ && viewer::arg_matches(a, needle_, exact_); }
    // Sorted by begin once finished; beyond kMaxHits matches only the first kMaxHits by keep() are kept.
    const std::vector<FindHit>& hits() const { return hits_; }
    uint64_t total_matches() const { return total_; }
    uint64_t matches_by_arg() const { return by_arg_; }  // of them: matched by an argument, not by the name
    int64_t total_ns() const { return total_ns_; }
    int64_t min_ns() const { return min_ns_; }
    int64_t max_ns() const { return max_ns_; }
    bool truncated() const { return total_ > hits_.size(); }
    // Changes whenever hits() changes (start, finish, clear): views that sort hits() re-sort on a change.
    uint64_t generation() const { return generation_; }

private:
    void begin(const reader::TraceModel& m);  // starts the search set up in the members
    bool name_matches(const reader::TraceModel& m, uint32_t id);
    std::string query_, needle_;
    std::vector<uint32_t> skip_streams_;
    bool exact_ = false, fibers_ = false, args_ = false, by_name_ = false;
    Keep keep_ = Keep::Earliest;
    proto::Severity min_severity_ = proto::Severity::Info;
    ZoneScan scan_;
    std::vector<int8_t> match_;  // per string id: -1 unknown, 0 no, 1 yes
    std::vector<FindHit> hits_;
    uint64_t total_ = 0, by_arg_ = 0;
    int64_t total_ns_ = 0, min_ns_ = 0, max_ns_ = 0;
    uint64_t generation_ = 0;
    bool running_ = false, has_results_ = false;
};

// ---------------------------------------------------------------------------------------------------------------
// Message log index (all streams merged by timeline time, filtered)
// ---------------------------------------------------------------------------------------------------------------
struct MessageRow {
    int64_t t_tl = 0;
    uint32_t stream = 0;
    uint64_t index = 0;  // position in Stream::messages() when indexed (a hint: see MessageIndex::resolve)
    // Identity of the message (positions shift when late messages are merged in or old blocks are evicted).
    int64_t t_local = 0;
    uint32_t track = 0;
    uint32_t hash = 0;
};

class MessageIndex {
public:
    // Messages containing `text` (case-insensitive), of at least `min_level` and `min_severity`.
    void set_filter(const std::string& text, uint8_t min_level, proto::Severity min_severity = proto::Severity::Info);
    // Rebuilds (incrementally, within the budget) when the filter or the data changed. Rebuilds triggered only by new
    // data are throttled to `min_interval_ms`.
    void update(const reader::TraceModel& m, double budget_ms, double min_interval_ms = 250);
    const std::vector<MessageRow>& rows() const { return rows_; }
    bool building() const { return building_; }
    uint64_t total_messages() const { return seen_total_; }
    // Row closest to a timeline time (for "jump to time" from the timeline); returns rows().size() if empty.
    size_t row_near(int64_t t_tl) const;
    // The message a row refers to, or nullptr if it is gone (evicted). Rows store positions, which shift when late
    // messages are merged in or front blocks are evicted until the next (throttled) rebuild: a row whose position
    // no longer holds its message is looked up by time, so the panel never shows another message's data.
    static const reader::LogMessage* resolve(const reader::TraceModel& m, const MessageRow& r);

private:
    uint64_t signature(const reader::TraceModel& m) const;
    bool merge_step(WorkBudget& budget);  // true when the merge is complete
    void finish_build(const reader::TraceModel& m);
    std::string filter_;
    uint8_t min_level_ = 0;
    proto::Severity min_severity_ = proto::Severity::Info;
    bool dirty_ = true;
    bool building_ = false;
    uint64_t built_sig_ = ~0ull;
    uint64_t pending_sig_ = 0;
    uint64_t last_build_ns_ = 0;
    uint64_t seen_total_ = 0;
    // build state
    size_t bs_ = 0;    // stream being scanned
    uint64_t bi_ = 0;  // message index within it
    std::vector<std::vector<MessageRow>> per_stream_;
    // Merge phase (also budgeted): k-way merge of the per-stream lists (each sorted by time) into next_rows_.
    bool merging_ = false;
    std::vector<size_t> merge_pos_;
    std::vector<MessageRow> next_rows_;
    std::vector<MessageRow> rows_;
};

// ---------------------------------------------------------------------------------------------------------------
// ZoneScan::run
// ---------------------------------------------------------------------------------------------------------------
template <class F>
bool ZoneScan::run(const reader::TraceModel& m, WorkBudget& budget, F&& visit) {
    using namespace reader;
    while (ti_ < tracks_.size()) {
        const uint32_t ti = tracks_[ti_];
        if (ti >= m.tracks().size()) {
            ++ti_;
            continue;
        }
        const Track& t = m.track(ti);
        int64_t l0 = 0, l1 = 0;
        if (!m.stream(t.stream).local_range(range_.t0, range_.t1, l0, l1)) {  // nothing of this stream in the range
            ++ti_;
            li_ = 0;
            lane_started_ = false;
            continue;
        }
        const size_t nl = t.lanes().size(), no = t.overflow_lanes().size();
        while (li_ < nl + no) {
            const ZoneLane& lane = li_ < nl ? t.lanes()[li_] : t.overflow_lanes()[li_ - nl];
            const int32_t lane_id = li_ < nl ? int32_t(li_) : -1 - int32_t(li_ - nl);
            ZoneLane::Pos p;
            uint64_t skip = 0;
            if (!lane_started_) {
                p = lane.first_visible(l0);
                lane_started_ = true;
            } else {
                p = lane.lower_bound_begin(resume_begin_);
                skip = resume_skip_;
            }
            int64_t run_begin = kTimeMin;
            uint64_t run_count = 0;
            for (; lane.valid(p); lane.next(p)) {
                const Zone& z = lane.at(p);
                if (z.begin > l1) break;
                if (skip > 0 && z.begin == resume_begin_) {
                    --skip;
                    ++run_count;
                    run_begin = z.begin;
                    continue;
                }
                skip = 0;
                if (budget.expired()) {
                    resume_begin_ = z.begin;
                    resume_skip_ = z.begin == run_begin ? run_count : 0;
                    return false;
                }
                if (z.begin != run_begin) {
                    run_begin = z.begin;
                    run_count = 0;
                }
                ++run_count;
                ++visited_;
                if (z.end >= l0) visit(ti, lane_id, z);
            }
            ++li_;
            lane_started_ = false;
        }
        ++ti_;
        li_ = 0;
        lane_started_ = false;
    }
    return true;
}

}  // namespace svkt::viewer
