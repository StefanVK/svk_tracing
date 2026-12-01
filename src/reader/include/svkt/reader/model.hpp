// SVKT reader: TraceModel - the in-memory trace database used by the viewer and the CLI (DESIGN section 2).
//
// THREAD-SAFETY CONTRACT
//   The model is NOT internally synchronised. It is mutated and queried on one thread (the UI thread). Live data
//   arrives from Connection network threads, which only push into their own bounded queues; the model pulls from
//   those queues inside ingest(budget). Call ingest() once per UI frame with a time budget, then query.
//
// DATA LAYOUT
//   TraceModel
//     streams()  : one Stream per producer process instance (keyed by Hello.instance_id; reconnects and several
//                  files of the same instance merge into the same Stream). Each has its own ClockMap, Alignment,
//                  user offset, messages, frame sets, counters.
//     tracks()   : all tracks of all streams (global index). Track = OS thread / fiber / custom track with
//                  per-depth ZoneLanes, overflow lanes, open zones, instants, TierCoverage and Dropped ranges;
//                  fiber tracks also index the slices in which threads ran them.
//     strings    : one global interned string table (ids are model-global; text lookups via str()).
//     locs       : global source-location table (interned by content, so reconnects map to the same index).
//     flows      : flat flow-point array + id -> chain index; binding to zones is resolved lazily at query time.
//
// TIMES
//   Everything stored is in stream-local monotonic ns (int64). Use Stream::to_timeline / to_local to convert;
//   the per-stream offset (alignment + user offset) is applied at query time only (see clock.hpp).
//   Query functions that take "timeline" times say so explicitly; ZoneLane / BlockSeries take local times.
#pragma once

#include <svkt/protocol.hpp>
#include <svkt/reader/clock.hpp>
#include <svkt/reader/histogram.hpp>
#include <svkt/reader/series.hpp>

#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace svkt::reader {

class Connection;
class FileReader;

inline constexpr uint32_t kNone = ~0u;

// ---------------------------------------------------------------------------------------------------------------
// Strings and source locations
// ---------------------------------------------------------------------------------------------------------------
class StringTable {
public:
    StringTable();
    // Not copyable: map_ holds views into texts_. Moving keeps the deque's storage (and thus the views) intact.
    StringTable(const StringTable&) = delete;
    StringTable& operator=(const StringTable&) = delete;
    // Not noexcept: std::deque's move constructor may allocate (MSVC's STL).
    StringTable(StringTable&&) = default;  // NOLINT(performance-noexcept-move-constructor)
    StringTable& operator=(StringTable&&) = default;
    uint32_t intern(std::string_view s);             // returns existing id for equal text
    uint32_t add_placeholder(std::string_view s);    // always a new id (text may be replaced later)
    void redefine(uint32_t id, std::string_view s);  // replace a placeholder's text
    // A non-zero id with empty text (canonical 0): a producer string defined as "" is a name, while id 0 means "none".
    uint32_t defined_empty();
    std::string_view text(uint32_t id) const {
        return id < texts_.size() ? std::string_view(texts_[id]) : std::string_view();
    }
    // Canonical id for the text of `id` (equal texts -> equal canonical ids). Use it to aggregate by name text.
    uint32_t canonical(uint32_t id) const { return id < canon_.size() ? canon_[id] : id; }
    size_t size() const { return texts_.size(); }
    size_t memory_bytes() const { return bytes_; }

private:
    // std::deque never relocates its elements, so the string_view keys of map_ (which point into the strings,
    // including SSO buffers) stay valid. A mapped string is never modified.
    std::deque<std::string> texts_;
    std::vector<uint32_t> canon_;
    std::vector<uint8_t> placeholder_;
    std::unordered_map<std::string_view, uint32_t> map_;
    size_t bytes_ = 0;
    uint32_t empty_id_ = 0;  // defined_empty(), created on first use
};

struct LocInfo {
    uint32_t name = 0, function = 0, file = 0;  // global string ids
    uint32_t line = 0;
    uint32_t color = 0;  // 0xRRGGBB, 0 = automatic
    uint8_t level = 0;
    bool defined = false;  // false: placeholder for an id whose SourceLocDef has not arrived (yet)
};

// ---------------------------------------------------------------------------------------------------------------
// Per-track data
// ---------------------------------------------------------------------------------------------------------------
// Duplicate-detection keys of the time series items: a hash of every field their operator== compares except t
// (BlockSeries::flush uses it to look up re-sent items, see series.hpp).
inline uint64_t series_hash_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

// SEVERITY
//   Every item whose record has wire flags (zones, instants, messages, counter samples, frame marks, standalone flow
//   points) keeps the record's proto::Severity in the zflags severity bits of its flags byte; read it with the item's
//   severity() (a member function, not a field: Zone and LogMessage have no spare byte). Items that differ only in
//   severity are never duplicates (operator== / ZoneLane::dup_of compare it). Track::warning_count() /
//   error_count() count them per track; TraceModel::find_next_severity / find_prev_severity / severity_items find
//   them.
struct Instant {
    int64_t t = 0;
    uint32_t name = 0, loc = 0, payload = 0;
    uint32_t hash = 0;             // payload content hash (duplicate detection across reconnects)
    uint8_t level = 0, flags = 0;  // flags: zflags (HasArgs, HasFlows, Truncated, severity bits)
    // Ingest epoch of the session that delivered the item (see FlowIndexEntry::epoch). BlockSeries::flush matches a
    // copy within the dedupe tolerance only across epochs; exact copies in any. Not part of ==, not hashed.
    // Occupies what was padding.
    uint32_t epoch = 0;
    proto::Severity severity() const { return zflags::severity(flags); }
    bool operator==(const Instant& o) const {
        return t == o.t && name == o.name && loc == o.loc && hash == o.hash && level == o.level &&
               severity() == o.severity();
    }
};
static_assert(sizeof(Instant) == 32);
inline uint64_t series_key_hash(const Instant& x) {
    return series_hash_mix(series_hash_mix(uint64_t(x.name) << 32 | x.loc, x.hash),
                           uint64_t(x.level) | uint64_t(x.severity()) << 8);
}
struct TierRange {
    int64_t t_first = 0, t_last = 0;  // local ns
    uint8_t tier = 0, min_level = 0;
    uint64_t discarded = 0;
};
struct DroppedRange {
    int64_t t_from = kTimeMin, t_to = kTimeMax;  // local ns; kTimeMin/kTimeMax when unknown
    uint64_t count = 0;
};
// A flow point index entry in a track's time index (see TraceModel::flow_point).
struct FlowIndexEntry {
    int64_t t = 0;
    uint32_t point = 0;
    // Ingest epoch of the session that delivered the point (a connection / file stream; a new epoch also starts at
    // Hello and HistoryBegin). Only points of another epoch can be re-sent copies (TraceModel::add_flow_point).
    // Occupies what was padding: the entry stays 16 bytes.
    uint32_t epoch = 0;
    bool operator==(const FlowIndexEntry&) const = default;
};
static_assert(sizeof(FlowIndexEntry) == 16);
inline uint64_t series_key_hash(const FlowIndexEntry& x) { return series_hash_mix(0, x.point); }
// A fiber slice in its fiber's slice index (Track::fiber_slices): the slice itself is a zone on the thread track
// that ran the fiber (zflags::FiberSlice). The index is not updated when that zone is evicted or merged with a
// re-sent copy: resolve entries with TraceModel::fiber_slice_ref.
struct FiberSliceEntry {
    int64_t t = 0;          // slice begin (local ns)
    int64_t end = 0;        // slice end (local ns)
    uint32_t thread = 0;    // global index of the thread track
    uint16_t depth = 0;     // the slice's depth on the thread
    uint16_t reserved = 0;  // (padding)
    bool operator==(const FiberSliceEntry&) const = default;
};
static_assert(sizeof(FiberSliceEntry) == 24);
inline uint64_t series_key_hash(const FiberSliceEntry& x) {
    return series_hash_mix(series_hash_mix(uint64_t(x.thread) << 16 | x.depth, uint64_t(x.end)), 0);
}

class Track {
public:
    uint32_t index = 0;   // global track index
    uint32_t stream = 0;  // stream index
    uint64_t id = 0;      // producer track id
    proto::TrackKind kind = proto::TrackKind::Thread;
    uint64_t os_thread_id = 0;
    uint64_t parent_track = 0;    // producer track id (0 = none)
    int64_t t_create = kTimeMin;  // local ns, kTimeMin = unknown
    int64_t t_end = kTimeMax;     // TrackEnd time (local ns), kTimeMax = still alive, or ended at an unknown time
    std::string name;
    bool defined = false;  // TrackDef received
    // TrackEnd received (PROTOCOL 4: TrackEnd t = 0 ends the track at an unknown time, so t_end stays kTimeMax).
    // A later TrackDef (metadata re-sent) does not revive it. Ended tracks are fully evictable.
    bool ended = false;

    // Zones: lanes()[d] holds the zones recorded at depth d (non-overlapping). FiberSlices live here too.
    const std::vector<ZoneLane>& lanes() const { return lanes_; }
    // Zones that overlapped a neighbour at their depth, CROSS_CONTEXT zones and zones deeper than the model's
    // max depth. Packed first-fit into rows; only the last row may overlap (ZoneLane::may_overlap()).
    const std::vector<ZoneLane>& overflow_lanes() const { return overflow_; }
    // Provisional open zones (flag zflags::Open, end = kTimeMax), sorted by depth. Draw to "now"/end of data.
    const std::vector<Zone>& open_zones() const { return open_; }
    const BlockSeries<Instant>& instants() const { return instants_; }
    const BlockSeries<FlowIndexEntry>& flow_points() const { return flow_index_; }
    // Fiber tracks: the slices in which threads ran this fiber, by begin (entries may be stale: see FiberSliceEntry).
    const BlockSeries<FiberSliceEntry>& fiber_slices() const { return slice_index_; }
    const std::vector<TierRange>& tier_coverage() const { return tiers_; }
    // Sorted by t_from; ranges with known ends are disjoint (overlapping / adjacent reports are merged). A range
    // with both ends unknown is kept as one entry (kTimeMin, kTimeMax) at the front.
    const std::vector<DroppedRange>& dropped() const { return dropped_; }
    uint64_t dropped_count() const { return dropped_count_; }  // sum of dropped()[i].count
    // Memory budget (TraceModel::evict_to): everything that ended before evicted_before() was evicted, and before
    // evicted_low_before() (>= evicted_before()) also the zones below level evicted_low_level() (local ns; kTimeMin =
    // nothing evicted). Zones that began earlier but ended later are kept. These are the horizons of the last
    // eviction step that visited this track: a step visits only tracks with something that ended before it, so they
    // may lag the stream's (nothing of the track ended in between). TraceModel::evicted_before(track) etc. give the
    // horizons in effect, common to the whole model (the same timeline time on every track).
    int64_t evicted_before() const { return evicted_before_; }
    int64_t evicted_low_before() const { return evicted_low_before_; }
    uint8_t evicted_low_level() const { return evicted_low_level_; }

    uint64_t zone_count() const { return zone_count_; }
    // Items of this track with severity Warning / Error: its zones, instants and standalone flow points, plus the
    // messages, counter samples and frame marks it recorded (kept in its stream's series). O(1): maintained at
    // ingest, duplicate removal and eviction. Items staged for a merge (late or history data, merged by the next
    // ingest() / flush_pending()) already count.
    uint64_t warning_count() const { return warnings_; }
    uint64_t error_count() const { return errors_; }
    // Items with severity >= s for s = Warning or Error (Info items are not counted: Info gives the Warning count).
    uint64_t severity_count(proto::Severity s) const {
        return s == proto::Severity::Error ? errors_ : warnings_ + errors_;
    }
    // Of those, the standalone flow points (the severity searches walk the flow index only when it is nonzero: the
    // index keeps no severity per block).
    uint32_t flow_problem_count() const { return flow_problems_; }
    // Extent of the data recorded on this track (local ns); first > last when empty.
    int64_t first_ns() const { return first_; }
    int64_t last_ns() const { return last_; }
    size_t depth_count() const { return lanes_.size(); }
    // Fiber-like (no OS thread; zones grouped and packed by name): a fiber, or an async track (one
    // operation of a group, PROTOCOL 4), which is_async() tells apart.
    bool is_fiber() const { return kind == proto::TrackKind::Fiber || kind == proto::TrackKind::Async; }
    bool is_async() const { return kind == proto::TrackKind::Async; }
    // A dead fiber's slot (TraceModel::retire): ended, nothing left, no longer found by its producer id. It keeps
    // its name and kind until a new fiber of the same kind in the same stream is created in it (the index is
    // reused, so the model's track count stays bounded by the tracks that hold data). Viewers treat it like any
    // ended, empty fiber.
    bool retired() const { return retired_; }

private:
    friend class TraceModel;
    std::vector<ZoneLane> lanes_;
    std::vector<ZoneLane> overflow_;
    std::vector<Zone> open_;
    std::vector<uint64_t> open_raw_;  // raw tick begin of each open zone (exact supersede matching)
    BlockSeries<Instant> instants_;
    BlockSeries<FlowIndexEntry> flow_index_;
    BlockSeries<FiberSliceEntry> slice_index_;
    std::vector<TierRange> tiers_;
    std::vector<DroppedRange> dropped_;
    std::vector<DroppedRange> dropped_pending_;  // reported out of time order: merged by flush_track (sort + merge)
    uint64_t dropped_count_ = 0;
    std::vector<Zone> overflow_pending_;
    int64_t evicted_before_ = kTimeMin;
    int64_t evicted_low_before_ = kTimeMin;
    uint8_t evicted_low_level_ = 0;
    int64_t instants_evicted_before_ = kTimeMin;  // instants up to this time were evicted
    // Flow index entries before this time were checked once after the low horizon passed them (TraceModel::
    // sweep_flows); the ones kept then are checked again when the everything horizon passes them.
    int64_t flows_swept_before_ = kTimeMin;
    // Before this time (a zone's end) a change of the level threshold left zones evicted by either level: points of
    // zones there are decided by looking the zone up (TraceModel::flow_point_retained).
    int64_t flows_level_mixed_before_ = kTimeMin;
    uint64_t zone_count_ = 0;
    uint64_t warnings_ = 0, errors_ = 0;  // TraceModel::count_severity
    int64_t first_ = kTimeMax, last_ = kTimeMin;
    bool dirty_ = false;  // has pending data to merge
    // Memory budget bookkeeping (TraceModel::touch): the cached size (TraceModel::track_mem_) is out of date.
    bool mem_stale_ = false;
    bool retired_ = false;  // see retired()
    // Standalone flow points with a warning or error (also in warnings_ / errors_). 32 bits: the flow store holds
    // fewer points than that, and the field fits the padding after dirty_ (no growth per track).
    uint32_t flow_problems_ = 0;
    // Position of this track's entry in its stream's held_ list (kNoHeld: none, the track holds nothing).
    static constexpr uint32_t kNoHeld = UINT32_MAX;
    uint32_t held_pos_ = kNoHeld;
    // Items of the stream's series that name this track (log messages, frame marks, counter samples), plus one per
    // counter series it started (CounterSeries::track): while nonzero the track is never retired.
    uint32_t series_refs_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// Per-stream data
// ---------------------------------------------------------------------------------------------------------------
struct LogMessage {
    int64_t t = 0;
    uint32_t track = 0;    // global track index
    uint32_t payload = 0;  // text in the stream payload arena (TraceModel::message_text)
    uint32_t color = 0;
    uint8_t level = 0, flags = 0;  // flags: zflags (Truncated, severity bits)
    uint16_t epoch = 0;            // low 16 bits of the ingest epoch (see Instant::epoch); in what was padding
    uint32_t loc = 0;
    uint32_t hash = 0;  // text hash (duplicate detection)
    proto::Severity severity() const { return zflags::severity(flags); }
    bool operator==(const LogMessage& o) const {
        return t == o.t && track == o.track && color == o.color && level == o.level && loc == o.loc && hash == o.hash &&
               severity() == o.severity();
    }
};
static_assert(sizeof(LogMessage) == 32);
inline uint64_t series_key_hash(const LogMessage& x) {
    return series_hash_mix(series_hash_mix(series_hash_mix(uint64_t(x.track) << 32 | x.color, x.loc), x.hash),
                           uint64_t(x.level) | uint64_t(x.severity()) << 8);
}
struct FrameMark {
    int64_t t = 0;
    uint32_t track = 0;
    uint8_t level = 0;
    uint8_t flags = 0;   // zflags: severity bits only; in what was padding
    uint16_t epoch = 0;  // low 16 bits of the ingest epoch (see Instant::epoch); in what was padding
    proto::Severity severity() const { return zflags::severity(flags); }
    bool operator==(const FrameMark& o) const {
        return t == o.t && track == o.track && level == o.level && severity() == o.severity();
    }
};
static_assert(sizeof(FrameMark) == 16);
inline uint64_t series_key_hash(const FrameMark& x) {
    return series_hash_mix(uint64_t(x.track) << 16 | uint64_t(x.severity()) << 8 | x.level, 0);
}
struct FrameSet {
    uint32_t name = 0;  // global string id
    BlockSeries<FrameMark> marks;
};
// A counter series is shared by all threads of a stream that plot the same name; each sample keeps the track that
// recorded it, so equal values reported by different threads at (nearly) the same time are not duplicates.
struct CounterSample {
    int64_t t = 0;
    double v = 0;
    uint32_t track = 0;  // global index of the track that recorded the sample
    uint16_t epoch = 0;  // low 16 bits of the ingest epoch (see Instant::epoch)
    uint8_t flags = 0;   // zflags: severity bits only
    uint8_t level = 0;   // proto::Level of the Counter record (kept for save_svkt; not part of the dedupe key)
    proto::Severity severity() const { return zflags::severity(flags); }
    bool operator==(const CounterSample& o) const {
        return t == o.t && v == o.v && track == o.track && severity() == o.severity();
    }
};
static_assert(sizeof(CounterSample) == 24);
inline uint64_t series_key_hash(const CounterSample& x) {
    const double v = x.v == 0 ? 0.0 : x.v;  // -0.0 == 0.0
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(v));
    std::memcpy(&bits, &v, sizeof(bits));
    return series_hash_mix(series_hash_mix(0, bits), uint64_t(x.track) | uint64_t(x.severity()) << 32);
}
// Counter series with a min/max summary pyramid: level 1 = groups of 64 samples, level 2 = blocks of 4096.
class CounterSeries {
public:
    static constexpr uint32_t kGroup = 64;
    uint32_t name = 0;   // global string id
    uint32_t track = 0;  // global index of the track that first reported it (samples carry their own track)
    const BlockSeries<CounterSample>& samples() const { return samples_; }
    // Lowest / highest value of every sample ingested so far, evicted ones included (so a plot scaled by them keeps
    // its scale when memory runs short). NaN samples are ignored; 0 / 0 while there are none.
    double min_value() const { return min_; }
    double max_value() const { return max_; }
    // LOD iteration over [t0, t1] (local ns) in buckets of bucket_ns: f(int64_t t_from, int64_t t_to, double min,
    // double max, double first, double last, uint64_t count) for each non-empty bucket. The sample before t0 is
    // included in the first bucket so lines can start at the left edge. O(buckets * (log n + 64)).
    template <class F>
    void for_each_lod(int64_t t0, int64_t t1, int64_t bucket_ns, F&& f) const;

private:
    friend class TraceModel;
    struct MinMax {
        double mn, mx;
    };
    void update_summary();
    void fold_minmax(double mn, double mx);                                   // into min_ / max_
    void range_minmax(uint64_t i, uint64_t j, double& mn, double& mx) const;  // over [i, j)
    BlockSeries<CounterSample, 4096> samples_;
    std::vector<MinMax> block_mm_;               // level 2
    std::vector<std::vector<MinMax>> group_mm_;  // level 1 per block
    double min_ = 0, max_ = 0;
    bool have_minmax_ = false;
};

struct StreamInfo {
    uint16_t protocol_version = 0;
    uint32_t minor_revision = 0;
    uint64_t capabilities = 0;
    uint32_t pid = 0;
    uint64_t instance_id = 0;
    double ns_per_tick = 1.0;
    std::string process_name, host_name, clock_domain_id, client_library;
    // SystemInfo (PROTOCOL 4): the producer machine's facts, in message order, each key once (its last value);
    // empty if the producer sent none. At most kMaxSystemInfo entries are kept.
    std::vector<std::pair<std::string, std::string>> system;
    static constexpr size_t kMaxSystemInfo = 256;

    // The value of a SystemInfo key, "" if absent.
    std::string_view system_value(std::string_view key) const {
        for (const auto& [k, v] : system)
            if (k == key) return v;
        return {};
    }
    // A numeric SystemInfo value (decimal), 0 if absent or not a number.
    uint64_t system_number(std::string_view key) const {
        const std::string_view v = system_value(key);
        if (v.empty() || v.size() > 20) return 0;
        uint64_t n = 0;
        for (char c : v) {
            if (c < '0' || c > '9') return 0;
            const uint64_t d = static_cast<uint64_t>(c - '0');
            if (n > (UINT64_MAX - d) / 10) return 0;
            n = n * 10 + d;
        }
        return n;
    }
};

class Stream {
public:
    uint32_t index = 0;
    StreamInfo info;
    bool have_hello = false;
    ClockMap clock;
    Alignment alignment;
    int64_t user_offset_ns = 0;
    std::vector<std::string> sources;  // descriptions of where data came from (file paths, endpoints)
    bool live = false;                 // currently fed by a connected live source
    bool history_complete = false;     // a HistoryEnd was seen

    int64_t to_timeline(int64_t local) const { return sat_add(sat_sub(local, alignment.offset_ns), user_offset_ns); }
    int64_t to_local(int64_t timeline) const { return sat_add(sat_sub(timeline, user_offset_ns), alignment.offset_ns); }
    // The local times whose timeline time lies in [t0, t1], as [l0, l1]; false when there are none. Use it, not
    // to_local of both bounds, for a range query: it is exact where to_timeline saturates (a stream with an extreme
    // offset has all its items at INT64_MIN or INT64_MAX, and to_local(INT64_MAX) lies before them).
    bool local_range(int64_t t0, int64_t t1, int64_t& l0, int64_t& l1) const;
    // Total offset added to local times: timeline = local + display_offset().
    int64_t display_offset() const { return sat_sub(user_offset_ns, alignment.offset_ns); }
    // Approximate wall clock (Unix-epoch ns) of a local time as this producer's own clock samples report it (the
    // nearest sample's realtime - monotonic). Without clock samples: false.
    bool wall_clock_ns(int64_t local, int64_t& out) const {
        if (clock.empty()) return false;
        out = sat_add(local, clock.realtime_offset_at(local));
        return true;
    }

    const std::vector<uint32_t>& tracks() const { return tracks_; }  // global track indices in creation order
    const BlockSeries<LogMessage>& messages() const { return messages_; }
    const std::vector<FrameSet>& frame_sets() const { return frames_; }
    const std::vector<CounterSeries>& counters() const { return counters_; }
    // Extent of all data (local ns); first > last when empty.
    int64_t first_ns() const { return first_; }
    int64_t last_ns() const { return last_; }
    // The memory budget's horizons in this stream's local time (see Track::evicted_before): before evicted_before()
    // nothing that had ended is held; before evicted_low_before() only data at or above evicted_low_level(). Counter
    // series keep whole blocks (and always their newest one), so some samples before the horizon may remain.
    int64_t evicted_before() const { return evicted_before_; }
    int64_t evicted_low_before() const { return evicted_low_before_; }
    uint8_t evicted_low_level() const { return evicted_low_level_; }
    uint64_t zone_count() const { return zones_; }
    uint64_t event_count() const { return events_; }
    uint64_t dropped_count() const { return dropped_total_; }
    uint64_t duplicates_dropped() const { return dups_; }
    // Sums of Track::warning_count() / error_count() over this stream's tracks (kept by TraceModel::count_severity).
    uint64_t warning_count() const { return warnings_; }
    uint64_t error_count() const { return errors_; }
    // Payloads (args, flows, message text) not stored because the stream's payload arena was full (4 GiB).
    uint64_t payloads_dropped() const { return payloads_dropped_; }
    uint64_t overflow_count() const { return overflow_zones_; }
    uint64_t malformed_count() const { return malformed_; }
    bool synchronized() const { return clock.synchronized(); }
    std::string display_name() const;

private:
    friend class TraceModel;
    std::vector<uint32_t> tracks_;
    std::unordered_map<uint64_t, uint32_t> track_by_id_;
    BlockSeries<LogMessage> messages_;
    std::vector<FrameSet> frames_;
    std::unordered_map<uint32_t, uint32_t> frame_by_name_;  // canonical name id -> frames_ index
    std::vector<CounterSeries> counters_;
    // canonical name id -> counters_ index; also aliases (see TraceModel::series_index) so a series keeps receiving
    // samples after a late StringDef / SourceLocDef changed the canonical id of its name.
    std::unordered_map<uint32_t, uint32_t> counter_by_name_;
    struct Page {
        std::unique_ptr<uint8_t[]> data;
        uint32_t used = 0;
        uint32_t refs = 0;
        uint32_t cap = 0;   // bytes allocated (pages grow geometrically up to 256 KiB, see alloc_payload)
        uint32_t live = 0;  // bytes of the payloads still referenced (4-byte length prefixes included)
    };
    std::vector<Page> pages_;  // payload arena (args, flows, message text); page 0 is unused (ref 0 = none)
    std::vector<uint32_t> free_pages_;
    uint32_t cur_page_ = 0;       // page being filled with payloads that low eviction steps remove
    uint32_t cur_page_keep_ = 0;  // ... with payloads they keep (see TraceModel::alloc_payload)
    uint32_t next_page_cap_ = 0;  // capacity of the next page (0 = first page)
    bool arena_full_logged_ = false;
    uint64_t payloads_dropped_ = 0;  // payloads not stored: the arena had no page left
    size_t arena_bytes_ = 0;
    size_t arena_live_ = 0;  // sum of Page::live
    int64_t first_ = kTimeMax, last_ = kTimeMin;
    int64_t evicted_before_ = kTimeMin, evicted_low_before_ = kTimeMin;
    uint8_t evicted_low_level_ = 0;
    uint64_t zones_ = 0, events_ = 0, dropped_total_ = 0, dups_ = 0, overflow_zones_ = 0, malformed_ = 0;
    uint64_t warnings_ = 0, errors_ = 0;  // TraceModel::count_severity
    // Tracks that may hold data, with the earliest end of what an eviction step could take from them (local ns;
    // kTimeMin: unknown since the track was touched, kTimeMax: nothing). key_all: anything (TraceModel::evict_key),
    // for steps of everything and the time base; key_low: the first zone ending after the track's low horizon
    // (TraceModel::evict_key_low), for low steps, which keep instants, fiber slices and what is at or above the
    // level threshold (so the fibers between the horizons, which hold only those, are not visited by every low
    // step). A step visits only the entries before its horizon, so tracks emptied long ago cost nothing
    // (contiguous: scanning 250k entries is ~1 ms, visiting 250k tracks is tens of ms).
    // key_base: the earliest end of its zones and instants (TraceModel::first_data_end), for the time base (flow
    // index and slice entries can stay far behind the horizon: a point in a long zone, a slice block kept whole).
    struct HeldTrack {
        int64_t key_all = kTimeMin;
        int64_t key_low = kTimeMin;
        int64_t key_base = kTimeMin;
        uint32_t track = 0;
        // An ended fiber with nothing left, waiting until a step's horizon passes key (its end) to be retired: no
        // data for the time base.
        bool retire_wait = false;
    };
    std::vector<HeldTrack> held_;
    // Retired fiber slots of this stream waiting for reuse (TraceModel::get_track), by kind.
    std::vector<uint32_t> free_fibers_, free_async_;
    int in_history_ = 0;  // sessions currently inside HistoryBegin..HistoryEnd (merging is deferred meanwhile)
    // Local time spans for which a live connection delivered complete (streamed) data: from its HistoryEnd to its
    // end. TierCoverage of a later connection is clipped against them (that detail was received live).
    std::vector<std::pair<int64_t, int64_t>> live_spans_;
    bool dirty_ = false;
    bool alignment_logged_ = false;
};

// ---------------------------------------------------------------------------------------------------------------
// Payload (args / flows) access
// ---------------------------------------------------------------------------------------------------------------
struct Arg {
    std::string_view key;
    proto::ArgType type = proto::ArgType::I64;
    int64_t i = 0;
    uint64_t u = 0;
    double f = 0;
    bool b = false;
    std::string_view s;  // StrInline / StrId text
};
std::string format_arg_value(const Arg& a);

struct Payload {
    std::vector<std::pair<uint8_t, uint64_t>> flows;  // (phase, flow_id)
    std::vector<Arg> args;
    bool truncated = false;
};

// ---------------------------------------------------------------------------------------------------------------
// Zone references (stable across ingest; positions are not)
// ---------------------------------------------------------------------------------------------------------------
struct ZoneRef {
    static constexpr int32_t kOpenLane = -1000000;
    uint32_t track = kNone;
    int32_t lane = 0;   // >= 0: depth lane; < 0: overflow lane (-1 - i); kOpenLane: open zone
    int64_t begin = 0;  // local ns
    bool valid() const { return track != kNone; }
    bool operator==(const ZoneRef&) const = default;
};

// ---------------------------------------------------------------------------------------------------------------
// Flows
// ---------------------------------------------------------------------------------------------------------------
struct FlowPointData {
    uint64_t flow_id = 0;
    int64_t t = 0;          // local ns: the zone's begin for zone-bound points, else the point's time
    uint32_t track = 0;     // global track index
    uint32_t next = kNone;  // next point with the same flow id (append order); TraceModel internal
    uint32_t name = 0;      // flow name (global string), 0 = none
    uint16_t depth = proto::kFlowDepthInnermost;
    uint8_t phase = 0;       // proto::FlowPhase
    uint8_t bound = 0;       // 0 standalone (bind lazily), 1 bound to a zone, 2 bound to an instant
    int64_t zone_begin = 0;  // bound == 1: begin of the zone it belongs to; bound == 2: instant time
    int64_t zone_end = 0;
    uint32_t zone_name = 0, zone_loc = 0;
    // zflags: severity bits only. The severity of a standalone Flow record; points of a zone's / instant's flows
    // block are Info (the severity belongs to that zone / instant).
    uint8_t flags = 0;
    uint8_t dead = 0;        // TraceModel internal: a free slot of the point store
    uint8_t zone_level = 0;  // bound == 1: the zone's level (eviction decides from the point alone)
    uint8_t level = 0;       // bound == 0: proto::Level of the standalone Flow record (kept for save_svkt)
    uint32_t prev = kNone;   // previous point with the same flow id; TraceModel internal
    proto::Severity severity() const { return zflags::severity(flags); }
};
static_assert(sizeof(FlowPointData) == 64, "FlowPointData must stay one cache line");
struct ResolvedFlowPoint {
    uint32_t point = kNone;  // flow point handle (TraceModel::flow_point)
    uint64_t flow_id = 0;
    uint8_t phase = 0;
    // How the point was recorded (FlowPointData::bound): 0 a standalone Flow record, 1 in a zone's flows block,
    // 2 in an instant's. With bound == false: 0 no zone contains it, 1 its zone is not retained, 2 no zone.
    uint8_t source = 0;
    uint32_t name = 0;  // the point's name (TraceModel::str), 0 = none: what the point is ("create", "wake", ...)
    uint32_t track = 0;
    uint32_t stream = 0;
    int64_t t_local = 0;
    int64_t t_timeline = 0;  // where to draw the point
    bool bound = false;      // a zone was found
    ZoneRef zone;            // valid when bound
    int64_t zone_begin_timeline = 0, zone_end_timeline = 0;
    uint16_t depth = 0;                                // depth of the bound zone (or the requested depth)
    proto::Severity severity = proto::Severity::Info;  // FlowPointData::severity() of the point
};

// Flow id -> the chain of its points (TraceModel internal). Open addressing with linear probing, no allocation per
// id. Split into 1024 shards by the top hash bits, each growing on its own: a table of tens of millions of ids never
// rehashes as a whole in one ingest() (a whole-table doubling of 15M ids took over 100 ms and held both tables).
// Ids whose chain becomes empty are erased (backward-shift deletion), so eviction never rebuilds the table.
class FlowChainMap {
public:
    struct Chain {
        uint32_t head = kNone, tail = kNone, count = 0;
    };
    static constexpr uint32_t kShardBits = 10;
    // The chain of `id`; inserts an empty one (head kNone, count 0) if there is none. The reference is valid until
    // the next insertion or erase.
    Chain& operator[](uint64_t id) {
        if (shards_.empty()) shards_.resize(size_t(1) << kShardBits);
        const uint64_t h = hash(id);
        Shard& s = shards_[h >> (64 - kShardBits)];
        if ((s.size + 1) * 2 > s.slots.size()) grow(s, (s.size + 1) * 2);
        Slot& sl = s.slots[probe(s, id, h)];
        if (!sl.used) {
            sl = Slot{id, Chain{}, 1};
            ++s.size;
            ++size_;
        }
        return sl.chain;
    }
    const Chain* find(uint64_t id) const { return const_cast<FlowChainMap*>(this)->find(id); }
    Chain* find(uint64_t id) {
        if (shards_.empty()) return nullptr;
        const uint64_t h = hash(id);
        Shard& s = shards_[h >> (64 - kShardBits)];
        if (s.slots.empty()) return nullptr;
        Slot& sl = s.slots[probe(s, id, h)];
        return sl.used ? &sl.chain : nullptr;
    }
    // Removes `id` (returns false if absent). Invalidates Chain references.
    bool erase(uint64_t id);
    size_t size() const { return size_; }
    size_t memory_bytes() const { return bytes_ + shards_.capacity() * sizeof(Shard); }
    // Empty, with the memory released.
    void reset() {
        shards_ = std::vector<Shard>();
        size_ = 0;
        bytes_ = 0;
    }

private:
    struct Slot {
        uint64_t key = 0;
        Chain chain;
        uint32_t used = 0;
    };
    struct Shard {
        std::vector<Slot> slots;  // power-of-two size (or empty), at most half full
        size_t size = 0;
    };
    // Every bit of the id reaches the slot (ids come from producers: sequential, salted per process, or anything).
    // The top bits pick the shard, the low bits the slot within it.
    static uint64_t hash(uint64_t id) {
        uint64_t h = id ^ (id >> 33);
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33;
        h *= 0xC4CEB9FE1A85EC53ull;
        h ^= h >> 33;
        return h;
    }
    static size_t probe(const Shard& s, uint64_t id, uint64_t h) {
        const size_t mask = s.slots.size() - 1;
        size_t i = size_t(h) & mask;
        while (s.slots[i].used && s.slots[i].key != id) i = (i + 1) & mask;
        return i;
    }
    void grow(Shard& s, size_t min_slots);
    std::vector<Shard> shards_;  // empty, or 1 << kShardBits
    size_t size_ = 0;
    size_t bytes_ = 0;  // slot memory of all shards
};

// Flow points (TraceModel internal) in blocks of up to 16384 (1 MiB; the block being filled grows from 64): appending
// copies at most one block (a single vector copied every point when it grew, GBs at a high memory budget), and a point
// keeps its handle (block << 14 | slot) for its lifetime, so eviction removes points one by one instead of renumbering
// all of them. Freed slots are reused by new points; a block whose points are all gone is released. Handle order is
// append order until slots are reused.
class FlowPointStore {
public:
    static constexpr uint32_t kSlotBits = 14;
    static constexpr uint32_t kBlockPoints = 1u << kSlotBits;
    static constexpr uint32_t kSlotMask = kBlockPoints - 1;
    // The last block would hold the handle kNone.
    static constexpr uint32_t kMaxBlocks = kNone >> kSlotBits;

    // The live point with this handle, or nullptr (never allocated, freed, or out of range).
    const FlowPointData* get(uint32_t h) const {
        const uint32_t b = h >> kSlotBits;
        if (b >= blocks_.size()) return nullptr;
        const Block& blk = blocks_[b];
        if (!blk.p || (h & kSlotMask) >= blk.used) return nullptr;
        const FlowPointData& p = blk.p[h & kSlotMask];
        return p.dead ? nullptr : &p;
    }
    // A live handle only.
    FlowPointData& operator[](uint32_t h) { return blocks_[h >> kSlotBits].p[h & kSlotMask]; }
    const FlowPointData& operator[](uint32_t h) const { return blocks_[h >> kSlotBits].p[h & kSlotMask]; }
    // Stores a point; returns its handle, or kNone when the store is full (about 4G points).
    uint32_t add(const FlowPointData& fp);
    // Frees a live point's slot.
    void free(uint32_t h);
    size_t size() const { return live_; }  // live points
    size_t memory_bytes() const {
        return allocated_ * sizeof(FlowPointData) + blocks_.capacity() * sizeof(Block) +
               (open_.capacity() + empty_.capacity()) * sizeof(uint32_t);
    }
    // f(uint32_t handle, const FlowPointData&) for every live point, in handle order.
    template <class F>
    void for_each(F&& f) const {
        for (uint32_t b = 0; b < blocks_.size(); ++b) {
            const Block& blk = blocks_[b];
            if (!blk.p) continue;
            for (uint32_t i = 0; i < blk.used; ++i)
                if (!blk.p[i].dead) f(static_cast<uint32_t>(b << kSlotBits | i), blk.p[i]);
        }
    }
    void clear() { *this = FlowPointStore(); }

private:
    struct Block {
        std::unique_ptr<FlowPointData[]> p;  // nullptr: released
        uint32_t cap = 0;                    // slots allocated (the block being filled grows up to kBlockPoints)
        uint32_t used = 0;                   // slots handed out so far (sequential fill)
        uint32_t live = 0;
        uint32_t free_head = kNone;  // freed slots, linked through FlowPointData::next
        bool listed = false;         // in open_
    };
    std::vector<Block> blocks_;
    std::vector<uint32_t> open_;       // blocks with freed slots (stack; entries of released blocks are skipped)
    std::vector<uint32_t> empty_;      // released block numbers, reused before new ones
    uint32_t tail_ = kNone;            // block being filled sequentially
    size_t live_ = 0, allocated_ = 0;  // live points, slots allocated
};

// ---------------------------------------------------------------------------------------------------------------
// Severity search (warnings / errors)
// ---------------------------------------------------------------------------------------------------------------
enum class ItemKind : uint8_t { Zone, Instant, Flow, Message, Counter, Frame };
constexpr const char* item_kind_name(ItemKind k) {
    switch (k) {
        case ItemKind::Zone: return "zone";
        case ItemKind::Instant: return "instant";
        case ItemKind::Flow: return "flow";
        case ItemKind::Message: return "message";
        case ItemKind::Counter: return "counter";
        case ItemKind::Frame: return "frame";
    }
    return "?";
}
// One item found by TraceModel::find_next_severity / find_prev_severity / severity_items. Like a ZoneRef it names the
// item by stable keys (track, time, kind); `index` / `flow_point` are positions valid until the model changes
// (data_generation() / flow_generation()).
struct SeverityItem {
    ItemKind kind = ItemKind::Zone;
    proto::Severity severity = proto::Severity::Info;
    uint32_t track = kNone;  // global index of the track that recorded the item; kNone = nothing found
    uint32_t stream = 0;
    int64_t t_local = 0;     // the item's time (a zone's begin), stream-local ns
    int64_t t_timeline = 0;  // the same on the timeline
    // Zone: its row and begin (for selection); TraceModel::zone_of(item) gives the zone itself (resolve(zone)
    // returns the first zone of that row with this begin).
    ZoneRef zone;
    // Counter: index into Stream::counters(); Frame: index into Stream::frame_sets(); otherwise kNone.
    uint32_t series = kNone;
    // Position in the item's series: Zone: in its row (ZoneLane::index_of); Instant: Track::instants(); Message:
    // Stream::messages(); Counter: that CounterSeries::samples(); Frame: that FrameSet::marks; Flow: in the track's
    // flow index.
    uint64_t index = 0;
    uint32_t flow_point = kNone;  // Flow: the point's handle (TraceModel::flow_point)
    bool valid() const { return track != kNone; }
};

// ---------------------------------------------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------------------------------------------
struct NameStats {
    std::string name;
    uint64_t count = 0;
    int64_t total_ns = 0, min_ns = kTimeMax, max_ns = 0;
    DurationHistogram hist;  // the same durations, for percentiles (hist.quantile(0.99)) and the distribution
    double mean_ns() const { return count ? double(total_ns) / double(count) : 0.0; }
};
struct StatsOptions {
    std::vector<uint32_t> tracks;  // global track indices; empty = all tracks
    bool clip = false;             // clip durations to the range (otherwise full durations of intersecting zones)
    bool contained_only = false;   // only zones fully inside the range
    bool include_fiber_slices = false;
    std::string filter;  // case-insensitive substring filter on the name (empty = all)
};

// ---------------------------------------------------------------------------------------------------------------
// Sources and ingestion
// ---------------------------------------------------------------------------------------------------------------
using SourceId = uint32_t;
enum class SourceKind : uint8_t { File, Live, Manual };
struct SourceInfo {
    SourceId id = 0;
    SourceKind kind = SourceKind::File;
    std::string name;   // path or endpoint
    bool done = false;  // fully read / disconnected and drained
    std::string error;
    uint64_t bytes = 0;        // bytes ingested
    uint64_t total_bytes = 0;  // file size (0 if unknown)
    std::vector<uint32_t> streams;
    std::shared_ptr<Connection> connection;  // live sources
};
struct IngestBudget {
    double max_ms = 8.0;         // stop after about this much time (checked between messages)
    uint64_t max_bytes = ~0ull;  // and/or after this many bytes
};
struct IngestStats {
    uint64_t bytes = 0, messages = 0, events = 0;
    double ms = 0;
    bool pending = false;  // more data is waiting
};

struct ModelOptions {
    int64_t dedupe_tolerance_ns = 1000;  // duplicates: same name/loc, begin and end within this tolerance
    uint32_t max_depth = 1024;           // deeper zones go to the overflow rows
    uint32_t max_overflow_lanes = 32;
    uint64_t memory_budget_bytes = 0;  // 0 = unlimited. Enforced while live sources are attached.
    bool budget_without_live = false;  // tests / tools: ingest() enforces the budget also without a live source
    // Zones and messages below this level are evicted further back in time than the rest: at most the older half
    // of the time span still held is reduced to this level and above (0 = no level preference).
    uint8_t evict_level_threshold = proto::kLevelImportant;
};

class TraceModel {
public:
    explicit TraceModel(ModelOptions opt = {});
    ~TraceModel();
    TraceModel(const TraceModel&) = delete;
    TraceModel& operator=(const TraceModel&) = delete;

    // ---- sources ----
    SourceId add_connection(std::shared_ptr<Connection> c);
    // Opens a file; its contents are ingested incrementally by ingest(). Returns kNone on error.
    SourceId add_file(const std::string& path, std::string* error = nullptr);
    // Blocking: opens and ingests a whole file.
    bool load_file(const std::string& path, std::string* error = nullptr);
    // In-memory .svkt image (tests).
    SourceId add_file_image(std::vector<uint8_t> bytes, const std::string& name, std::string* error = nullptr);
    // A source fed explicitly with framed wire messages (tests/tools).
    SourceId add_manual_source(const std::string& name);
    void feed(SourceId src, uint32_t stream_id, const uint8_t* framed_messages, size_t n);
    void end_manual_source(SourceId src);
    // Stops a live connection (data is kept) or closes a file.
    void close_source(SourceId src);
    const std::vector<SourceInfo>& sources() const { return sources_info_; }

    // Pulls queued data from all sources within the budget, merges late data, updates alignment, enforces the
    // memory budget. Call once per frame on the model thread.
    IngestStats ingest(const IngestBudget& budget = {});
    // Ingest until every file source is done and no live data is queued (tests/CLI).
    void ingest_all();
    // Merges all staged / late data now (ingest() merges incrementally within its time budget and reports
    // IngestStats::pending while merging remains). Use before saving or exporting a model that is being ingested.
    // Also merges what a stream that is still inside its history received so far (later history data merges into
    // it at HistoryEnd). A file source that is still being read contributes only what was read.
    void flush_pending();

    // ---- data ----
    const std::vector<std::unique_ptr<Stream>>& streams() const { return streams_; }
    const Stream& stream(uint32_t i) const { return *streams_[i]; }
    const std::vector<std::unique_ptr<Track>>& tracks() const { return tracks_; }
    const Track& track(uint32_t i) const { return *tracks_[i]; }
    const Track* find_track(uint32_t stream, uint64_t track_id) const;
    const StringTable& strings() const { return strings_; }
    std::string_view str(uint32_t id) const { return strings_.text(id); }
    const std::vector<LocInfo>& locs() const { return locs_; }
    const LocInfo& loc(uint32_t i) const { return i < locs_.size() ? locs_[i] : locs_[0]; }

    // Name of a zone (runtime name, source-location name or, for fiber slices, the fiber's track name).
    std::string_view zone_name(const Zone& z) const;
    uint32_t zone_name_id(const Zone& z) const;  // canonical string id of zone_name (0 for fiber slices w/o name)
    // 0xRRGGBB: the source location's color, else a stable hash of the name.
    uint32_t zone_color(const Zone& z) const;
    Payload payload(uint32_t stream, uint32_t ref) const;
    // The arguments of a payload in recorded order, without allocating (scans over many zones): f(const Arg&) returns
    // false to stop. The Arg and its string views are valid during the call only.
    template <class F>
    void for_each_arg(uint32_t stream, uint32_t ref, F&& f) const;
    std::string_view message_text(uint32_t stream, const LogMessage& m) const;

    // ---- timeline ----
    // Union of all streams' data on the timeline; first > last when the model is empty.
    int64_t timeline_first() const;
    int64_t timeline_last() const;
    // "Now" on the timeline for live data (consumer monotonic clock), or timeline_last() if nothing is live.
    int64_t timeline_now() const;
    bool any_live() const;
    // Approximate wall clock (Unix-epoch ns) of a timeline time, for axes and cursors that belong to no stream: the
    // clock of the first stream with clock samples (Stream::wall_clock_ns), else the consumer's own clock (the
    // timeline is the consumer's monotonic clock). *stream receives the stream used, or UINT32_MAX for the
    // consumer's clock.
    int64_t timeline_wall_clock_ns(int64_t timeline, uint32_t* stream = nullptr) const;

    // ---- alignment ----
    void set_user_offset(uint32_t stream, int64_t offset_ns);
    // Sets a manual alignment (method Manual, final).
    void set_manual_alignment(uint32_t stream, int64_t offset_ns);
    // Applies a pending Ping refinement of a live stream (explicit, logged step). Returns true if applied.
    bool apply_alignment_refinement(uint32_t stream);
    // Re-runs automatic alignment for a stream (clears a manual alignment).
    void reset_alignment(uint32_t stream);

    // ---- zone references ----
    ZoneRef make_ref(uint32_t track, int32_t lane, const Zone& z) const { return ZoneRef{track, lane, z.begin}; }
    const Zone* resolve(const ZoneRef& r) const;
    const ZoneLane* lane(uint32_t track, int32_t lane) const;
    // Innermost zone containing local time t on a track (searching depth lanes, then open zones).
    ZoneRef zone_at(uint32_t track, int64_t t_local, uint16_t depth = proto::kFlowDepthInnermost) const;
    // The slice zone an entry of fiber track `fiber`'s slice index stands for, on its thread track; invalid when that
    // zone is no longer retained (evicted) or not merged yet.
    ZoneRef fiber_slice_ref(uint32_t fiber, const FiberSliceEntry& e) const;
    // The retained slice of fiber track `fiber` that contains local time t (a fiber runs on one thread at a time),
    // else an invalid ref. O(log slices).
    ZoneRef fiber_slice_at(uint32_t fiber, int64_t t_local) const;

    // ---- flows ----
    // Flow points are named by handles (FlowIndexEntry::point, ResolvedFlowPoint::point, SeverityItem::flow_point). A
    // handle stays valid while its point is retained; memory-budget eviction frees points one by one and their slots
    // are reused by later points, so a handle kept across ingest() may name another point (or none) afterwards:
    // re-read handles from the model (track indices, flow_chain) rather than keeping them.
    // The live point with this handle, or nullptr.
    const FlowPointData* flow_point(uint32_t handle) const { return flows_.get(handle); }
    size_t flow_point_count() const { return flows_.size(); }  // live points
    // Points added so far (monotonic; changes whenever a point is added, also after eviction).
    uint64_t flow_points_added() const { return flow_points_added_; }
    // f(uint32_t handle, const FlowPointData&) for the live points added after flow_points_added() was `since`
    // (oldest first; a point evicted meanwhile is skipped, a handle reused meanwhile may be visited twice). Returns
    // false without calling f if those points are no longer all known (more than kRecentFlowPoints were added since).
    static constexpr size_t kRecentFlowPoints = size_t(1) << 16;
    template <class F>
    bool for_each_flow_point_since(uint64_t since, F&& f) const {
        if (since > flow_points_added_) return false;
        if (flow_points_added_ - since > recent_flows_.size()) return false;
        for (uint64_t i = since; i < flow_points_added_; ++i) {
            const uint32_t h = recent_flows_[i % kRecentFlowPoints];
            if (const FlowPointData* p = flows_.get(h)) f(h, *p);
        }
        return true;
    }
    // f(uint32_t handle, const FlowPointData&) for every live point, in handle order (append order unless eviction
    // freed slots that later points reused).
    template <class F>
    void for_each_flow_point(F&& f) const {
        flows_.for_each(f);
    }
    // All points of a flow (at most the first 100000 stored), bound lazily, sorted by phase then timeline time
    // (PROTOCOL 5.4).
    std::vector<ResolvedFlowPoint> flow_chain(uint64_t flow_id) const;
    // The first max_points of that order only: the order needs no binding, so only the returned points are bound
    // (a chain of 100000 points costs milliseconds to bind in full).
    std::vector<ResolvedFlowPoint> flow_chain(uint64_t flow_id, size_t max_points) const;
    // Number of points stored for a flow id (changes when points are added or evicted).
    uint32_t flow_chain_size(uint64_t flow_id) const;
    // Flow ids attached to a zone (its own flows block + standalone points that bind to it).
    std::vector<uint64_t> zone_flows(const ZoneRef& r) const;
    // Flow ids with at least one point on the given tracks within [t0, t1] (timeline). Empty tracks = all.
    std::vector<uint64_t> flows_in_range(int64_t t0, int64_t t1, const std::vector<uint32_t>& tracks = {}) const;
    ResolvedFlowPoint resolve_flow_point(uint32_t point) const;
    // Tests: checks the flow tables (every live point on its chain once with consistent links and counts, in its
    // track's index once, index entries naming live points of that track and time; no point that is not retained
    // left before its track's everything horizon on a merged track). O(all points). Returns false with a reason.
    bool check_flows(std::string* why = nullptr) const;
    // Number of flow points removed by memory-budget eviction so far.
    uint64_t evicted_flow_points() const { return evicted_flow_points_; }
    // Changes when all flow points go at once (clear()). Eviction does not change it: it removes points one by one
    // (flow_chain_size(), data_generation() change), and caches keyed by flow id stay usable.
    uint64_t flow_generation() const { return flow_generation_; }
    // Changes whenever ingested data may have changed: ingest() that read or merged anything, flush_pending(),
    // eviction, clear(). Lazy flow binding (PROTOCOL 5.4) depends on zones that can arrive after their flow points,
    // so results derived from flow_chain() / zone_flows() are stale once this changes (alignment changes are
    // separate: Stream::display_offset()).
    uint64_t data_generation() const { return data_generation_; }

    // ---- severity (warnings / errors) ----
    // The nearest retained item with severity >= min_severity strictly after (next) / strictly before (prev) the
    // timeline time t, on one track (global index) or on all tracks (track = kNone). Zones (depth and overflow rows)
    // are found at their begin; open zones and fiber slices have no severity. Several items at the hit's time: the
    // first of them in item order (timeline time, track, ItemKind, zone row, series, index) going forward, the last
    // going backward. Invalid (valid() == false) if there is none.
    // Cost: tracks without such items are skipped (Track::severity_count), and every series (zone rows, instants,
    // messages, counter samples, frame marks) skips blocks without them; min_severity Info matches every item.
    SeverityItem find_next_severity(int64_t t, proto::Severity min_severity = proto::Severity::Warning,
                                    uint32_t track = kNone) const;
    SeverityItem find_prev_severity(int64_t t, proto::Severity min_severity = proto::Severity::Warning,
                                    uint32_t track = kNone) const;
    // Stepping from an item found before: the next / previous item in item order, so that items sharing one
    // timestamp (a coarse producer clock) are all visited. Invalid if `after` / `before` is invalid or there is none.
    SeverityItem find_next_severity(const SeverityItem& after, proto::Severity min_severity = proto::Severity::Warning,
                                    uint32_t track = kNone) const;
    SeverityItem find_prev_severity(const SeverityItem& before, proto::Severity min_severity = proto::Severity::Warning,
                                    uint32_t track = kNone) const;
    // The retained items with severity >= min_severity whose time (a zone's begin) lies in [t0, t1] (timeline), on
    // one track or all (kNone), sorted in item order; at most the first max_items.
    std::vector<SeverityItem> severity_items(int64_t t0, int64_t t1,
                                             proto::Severity min_severity = proto::Severity::Warning,
                                             uint32_t track = kNone, size_t max_items = SIZE_MAX) const;
    // [t0, t1] (timeline) split into `columns` equal columns: per column the highest severity of the items that
    // severity_items(t0, t1, Warning, track) reports there (Info: none). For an overview strip: one pass over the
    // items, no search per column; cost ~ tracks + blocks holding warnings or errors + the items themselves.
    std::vector<proto::Severity> severity_columns(int64_t t0, int64_t t1, uint32_t columns,
                                                  uint32_t track = kNone) const;
    // The zone of a Zone item (by its row position, so also when another zone of that row has the same begin);
    // nullptr if it is not a zone or no longer exists.
    const Zone* zone_of(const SeverityItem& item) const;
    // Sums of Track::warning_count() / error_count() over all tracks (O(streams): Stream::warning_count()).
    uint64_t total_warnings() const;
    uint64_t total_errors() const;

    // ---- statistics ----
    // Per-name statistics over zones intersecting [t0, t1] (timeline), keyed by name text, sorted by total desc.
    std::vector<NameStats> range_statistics(int64_t t0, int64_t t1, const StatsOptions& opt = {}) const;

    // ---- memory ----
    // Approximate bytes held by the model. O(streams + tracks changed since the last call): the per-track part is
    // cached (TraceModel::touch marks a track whose data changed) and a few cached tracks are re-measured per call.
    size_t memory_usage() const;
    // The same by a walk over every track (O(tracks)); equal to memory_usage() when the cache is exact (tests).
    size_t memory_usage_walk() const;
    // The eviction horizons in effect on a track: the later of its own (Track::evicted_before etc.) and its stream's.
    int64_t evicted_before(const Track& t) const {
        return std::max(t.evicted_before_, streams_[t.stream]->evicted_before_);
    }
    int64_t evicted_low_before(const Track& t) const {
        return std::max(t.evicted_low_before_, streams_[t.stream]->evicted_low_before_);
    }
    uint8_t evicted_low_level(const Track& t) const {
        const Stream& s = *streams_[t.stream];
        return s.evicted_low_before_ > t.evicted_low_before_ ? s.evicted_low_level_ : t.evicted_low_level_;
    }
    // Dead fibers retired by eviction so far, and the retired slots now waiting for reuse (tracks().size() minus
    // these is the number of tracks in use). track_reuse_generation() changes whenever a retired slot is reused
    // for a new fiber (caches keyed by track index, e.g. a fiber's label, are then out of date).
    uint64_t tracks_retired() const { return tracks_retired_; }
    size_t retired_slots() const;
    uint64_t track_reuse_generation() const { return track_reuse_gen_; }
    void set_memory_budget(uint64_t bytes, uint8_t level_threshold = proto::kLevelImportant);
    // Evicts until memory_usage() <= target (normally done by ingest()). Returns bytes freed (approx). Eviction
    // advances a common time horizon over all tracks and streams (oldest data first, everywhere alike; see
    // ModelOptions::evict_level_threshold), never into the last keep_recent_ns before the newest data (ingest()
    // keeps the last second). Payload refs of retained zones / instants / messages may change (arena compaction):
    // re-read them from the model, not from copies taken before the call.
    size_t evict_to(size_t target_bytes, int64_t keep_recent_ns = 0);
    // Time spent enforcing the memory budget inside ingest() (eviction and compaction; not the throttled checks).
    struct BudgetStats {
        uint64_t calls = 0;  // ingest() calls that evicted or compacted
        double last_ms = 0, max_ms = 0, total_ms = 0;
    };
    const BudgetStats& budget_stats() const { return budget_stats_; }

    // ---- misc ----
    uint64_t total_zones() const;
    uint64_t total_events() const;
    std::vector<std::string> take_log();  // alignment / connection log lines
    const ModelOptions& options() const { return opt_; }
    void clear();

private:
    struct Session;
    struct Source;

    Stream& stream_mut(uint32_t i) { return *streams_[i]; }
    Track& track_mut(uint32_t i) { return *tracks_[i]; }
    uint32_t new_stream();
    // kind_hint (a TrackDef's kind, or Fiber for a fiber slice): a new Fiber / Async track reuses a retired slot
    // of that kind in the stream (see Track::retired); -1: unknown, a new slot.
    uint32_t get_track(uint32_t stream, uint64_t track_id, int kind_hint = -1);
    uint32_t intern_loc(const LocInfo& li);
    // survives: the item is kept by low eviction steps (instants; zones and messages at or above the threshold).
    uint32_t alloc_payload(Stream& s, const uint8_t* data, size_t n, bool survives = false);
    void release_payload(Stream& s, uint32_t ref);
    const uint8_t* payload_ptr(const Stream& s, uint32_t ref, size_t* len) const;
    void add_zone(Track& t, Zone z, bool history);
    void insert_overflow(Track& t, const Zone& z);
    // Merges a track's staged data. Lanes are merged one by one until deadline_ns (consumer monotonic; ~0 = no
    // limit; at least one lane per call). Returns true when the track is fully merged (no longer dirty).
    bool flush_track(Track& t, uint64_t deadline_ns = ~0ull);
    // Merges dirty tracks until deadline_ns (monotonic; ~0 = no limit; at least one lane per call).
    // Returns true when nothing mergeable is left. Streams inside a history are skipped unless include_history
    // (flush_pending()).
    bool flush_all(uint64_t deadline_ns = ~0ull, bool include_history = false);
    uint64_t ingest_deadline_ns_ = ~0ull;  // end of the current ingest() budget (consumer monotonic), ~0 = none
    void add_flow_point(FlowPointData fp, uint32_t epoch);
    // Track::warning_count() / error_count() of `track`: +1 (add) or -1 for an item of severity s (Info: no-op).
    void count_severity(uint32_t track, proto::Severity s, bool add);
    // Data of `t` may change: its cached size is re-measured by the next memory_usage(), and its held_ entry is
    // visited by the next eviction step (key kTimeMin). Called wherever ingest reaches a track (Session::track,
    // get_track, add_flow_point, flush_track); eviction marks what it changes itself (mark_mem_stale).
    void touch(Track& t);
    void mark_mem_stale(const Track& t) const {
        if (!t.mem_stale_) {
            const_cast<Track&>(t).mem_stale_ = true;
            mem_stale_list_.push_back(t.index);
        }
    }
    size_t track_bytes(const Track& t) const;  // the track's part of memory_usage()
    size_t memory_fixed_bytes() const;         // memory_usage() without the tracks
    // Earliest end (local ns) of what an eviction step could remove from t: zones (a lane's first zone; overflow rows:
    // about first), instants, flow index entries and fiber slice entries. kTimeMin while it has unmerged data,
    // kTimeMax when there is none of these.
    int64_t evict_key(const Track& t) const;
    // Earliest end of t's merged zones (a lane's first zone; overflow rows: about) and instants; kTimeMax: none.
    static int64_t first_data_end(const Track& t);
    // End of the first zone that ends at or after t's low horizon in effect (overflow rows: about; kTimeMin while
    // it has unmerged data, kTimeMax when there is none): what a low step can take next.
    int64_t evict_key_low(const Track& t) const;
    // Nothing at all is left on t (no data, open zones, pending data or index entries).
    static bool holds_nothing(const Track& t);
    void drop_held(Stream& s, uint32_t pos);  // removes held_[pos] (the last entry moves there)
    // An ended fiber with nothing left that nothing names any more (series_refs_, flow points, fiber slices).
    static bool retirable(const Track& t);
    // The time (local ns) after which nothing of t can still arrive deferred: its end, else its last data, else its
    // creation; kTimeMax when none is known (never retired).
    static int64_t retire_time(const Track& t);
    // Frees its storage, forgets its producer id and queues its slot for reuse (see Track::retired).
    void retire(Track& t);
    void series_ref(uint32_t track, bool add) {
        if (track >= tracks_.size()) return;
        Track& t = *tracks_[track];
        if (add) {
            ++t.series_refs_;
        } else if (t.series_refs_ > 0) {
            --t.series_refs_;
            // The step that emptied this fiber visited it before evicting the stream's series (messages, frame
            // marks, counter samples): it left the held list unretired. Back to it, so a later step retires it.
            if (t.series_refs_ == 0 && t.ended && t.is_fiber() && !t.retired_ && t.held_pos_ == Track::kNoHeld)
                touch(t);
        }
    }
    // Drops a fiber's slice index entries whose thread zone is gone (front blocks only).
    void prune_slices(Track& t);
    SeverityItem find_severity(int64_t t, bool forward, proto::Severity min_severity, uint32_t track) const;
    SeverityItem step_severity(const SeverityItem& cur, bool forward, proto::Severity min_severity,
                               uint32_t track) const;
    // f(const SeverityItem&) for every item severity_items reports in [t0, t1], unordered (model_query.cpp only).
    template <class F>
    void for_each_severity_item(int64_t t0, int64_t t1, proto::Severity min_severity, uint32_t track, F&& f) const;
    void add_dropped(Track& t, DroppedRange r);
    void merge_dropped_pending(Track& t);  // merges Track::dropped_pending_ into dropped_ (flush_track)
    // Index of the counter / frame series named `name` (taken from location `loc` when the record had no name id),
    // creating it with `create` if new. Keyed by the canonical text id plus stable aliases (the raw placeholder id,
    // the location index), so late definitions never split a series.
    template <class Create>
    uint32_t series_index(std::unordered_map<uint32_t, uint32_t>& map, uint32_t name, uint32_t loc, bool from_loc,
                          uint32_t& series_name, Create&& create, uint32_t count);
    void update_alignments();
    void log(std::string line);
    bool ingest_source(Source& src, const IngestBudget& b, IngestStats& st, uint64_t t_start);
    void process_message(Source& src, uint32_t stream_id, uint8_t type, const uint8_t* p, size_t n, IngestStats& st);
    void finish_source(Source& src, IngestStats* st = nullptr);
    void enforce_budget();
    // Moves the payloads left on mostly unreferenced arena pages of `s` to fresh pages, freeing the old ones (see
    // model.cpp). Returns the arena bytes freed.
    size_t compact_payloads(Stream& s);
    // One eviction step: on every track and stream, removes what ended before the timeline time h - everything
    // (keep_level ZoneLane::kEvictAll) or only the zones and messages below keep_level.
    void evict_horizon(int64_t h, uint8_t keep_level);
    // After an eviction step: drops the flow points of track t whose data is gone, checking the merged index entries
    // in [from, to) (local ns). Returns the number dropped. Cost: the entries in that range.
    size_t sweep_flows(Track& t, int64_t from, int64_t to);
    // Unlinks a point from its chain (erasing an emptied id) and frees its slot; its index entry must be gone.
    void drop_flow_point(uint32_t h);
    bool flow_point_retained(const FlowPointData& f) const;
    const Zone* find_zone_for_flow(const FlowPointData& fp, ZoneRef* ref) const;

    ModelOptions opt_;
    StringTable strings_;
    std::vector<LocInfo> locs_;
    std::unordered_map<std::string, uint32_t> loc_by_key_;
    std::vector<std::unique_ptr<Stream>> streams_;
    std::unordered_map<uint64_t, uint32_t> stream_by_instance_;
    std::vector<std::unique_ptr<Track>> tracks_;
    std::vector<std::unique_ptr<Source>> sources_;
    std::vector<SourceInfo> sources_info_;
    FlowPointStore flows_;
    using FlowChain = FlowChainMap::Chain;
    FlowChainMap flow_map_;
    std::vector<uint32_t> dirty_tracks_;
    std::vector<std::string> log_;
    uint64_t evicted_flow_points_ = 0;
    uint64_t flow_points_added_ = 0;
    // Handles of the last kRecentFlowPoints points added (ring by flow_points_added_; grows to that size).
    std::vector<uint32_t> recent_flows_;
    std::vector<uint32_t> sweep_dropped_;  // sweep_flows scratch
    uint64_t flow_generation_ = 0;
    uint64_t data_generation_ = 0;
    uint32_t next_epoch_ = 0;  // ingest epochs of sessions (FlowIndexEntry::epoch)
    size_t cached_memory_ = 0;
    // Per-track part of memory_usage(): cached size per track index, their sum, the tracks to re-measure, and the
    // round-robin cursor of the re-check (a missed touch only delays a correction).
    mutable std::vector<size_t> track_mem_;
    mutable size_t track_mem_sum_ = 0;
    mutable std::vector<uint32_t> mem_stale_list_;
    mutable size_t mem_check_next_ = 0;
    uint64_t tracks_retired_ = 0;
    uint64_t track_reuse_gen_ = 0;
    bool retired_any_ = false;           // evict_horizon: sessions' cached track lookups must be dropped
    uint64_t next_budget_check_ns_ = 0;  // enforce_budget: consumer monotonic time of the next check
    size_t budget_stuck_usage_ = 0;      // usage after an eviction that could not reach the budget (0 = none)
    bool evict_unfinished_ = false;      // the last evict_to ran out of steps / time before reaching its target
    // enforce_budget runs a pass in slices (evict_to with a deadline and steps of a few MiB); the pace measured by
    // the earlier slices of the pass carries over.
    struct EvictPace {
        double rate = 0;   // bytes freed per ns by the last step of this kind (0: it freed nothing)
        int64_t step = 0;  // that step's length (0: none yet)
    };
    EvictPace pace_[2];  // low steps, steps of everything
    bool evict_slice_ = false;
    bool evict_catch_up_ = false;  // more than a band over the budget: longer slices, larger steps
    bool compacting_ = false;      // compact_payloads is moving a payload (alloc_payload: a failure drops nothing)
    uint64_t evict_deadline_ns_ = 0;
    uint64_t evict_log_ns_ = 0;  // a sliced pass logs at most every 5 s (with what was evicted since)
    size_t evict_log_bytes_ = 0;
    double evict_ns_per_byte_ = 0;  // measured cost of eviction steps (0: none yet); sizes the steps of slices
    BudgetStats budget_stats_;
    size_t rr_next_ = 0;  // round-robin start so one busy source cannot starve the others
    // Depth lanes allocated over all tracks, and zones routed to depth lanes (see add_zone: lane allowance).
    uint64_t lanes_total_ = 0;
    uint64_t lane_zones_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// TraceModel::for_each_arg
// ---------------------------------------------------------------------------------------------------------------
template <class F>
void TraceModel::for_each_arg(uint32_t stream, uint32_t ref, F&& f) const {
    if (stream >= streams_.size()) return;
    size_t n = 0;
    const uint8_t* p = payload_ptr(*streams_[stream], ref, &n);
    if (!p) return;
    proto::Reader r(p, n);
    const uint8_t nf = r.u8();
    for (unsigned i = 0; i < nf && r.ok(); ++i) {  // the flows block: (phase, flow id) each
        r.u8();
        r.u64();
    }
    const uint8_t na = r.u8();
    for (unsigned i = 0; i < na && r.ok(); ++i) {
        Arg a;
        a.key = strings_.text(r.u32());
        a.type = static_cast<proto::ArgType>(r.u8());
        switch (a.type) {
            case proto::ArgType::I64: a.i = r.i64(); break;
            case proto::ArgType::U64: a.u = r.u64(); break;
            case proto::ArgType::F64: a.f = r.f64(); break;
            case proto::ArgType::Bool: a.b = r.u8() != 0; break;
            case proto::ArgType::StrInline: a.s = r.str(); break;
            case proto::ArgType::StrId: a.s = strings_.text(r.u32()); break;
            default: return;
        }
        if (!r.ok() || !f(static_cast<const Arg&>(a))) return;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// CounterSeries::for_each_lod
// ---------------------------------------------------------------------------------------------------------------
template <class F>
void CounterSeries::for_each_lod(int64_t t0, int64_t t1, int64_t bucket_ns, F&& f) const {
    const auto& s = samples_;
    if (s.empty()) return;
    if (bucket_ns < 1) bucket_ns = 1;
    if (t0 < s.front().t) t0 = s.front().t;
    uint64_t i = s.lower_bound_index(t0);
    if (i > 0) --i;  // include the sample before the range
    const uint64_t n = s.size();
    while (i < n) {
        const CounterSample& first = s[i];
        if (first.t > t1) break;
        // Bucket boundaries aligned to t0 so buckets are stable while panning by whole buckets.
        // Unsigned arithmetic: first.t - t0 may exceed the int64 range (times are wire-controlled). The result lies
        // in [t0, first.t], so converting back is exact.
        int64_t bstart = sat_sub(t0, bucket_ns);
        if (first.t >= t0) {
            const uint64_t span = uint64_t(first.t) - uint64_t(t0);
            bstart = int64_t(uint64_t(t0) + span / uint64_t(bucket_ns) * uint64_t(bucket_ns));
        }
        int64_t bend = sat_add(bstart, bucket_ns);
        uint64_t j = s.lower_bound_index(bend);
        if (j <= i) j = i + 1;
        double mn, mx;
        range_minmax(i, j, mn, mx);
        f(first.t, s[j - 1].t, mn, mx, first.v, s[j - 1].v, j - i);
        i = j;
    }
}

}  // namespace svkt::reader
