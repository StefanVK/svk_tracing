// Internal definitions shared by the TraceModel implementation files (not installed).
#pragma once

#include <svkt/reader/connection.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <deque>
#include <unordered_map>
#include <vector>

namespace svkt::reader {

inline constexpr uint32_t kPageBits = 18;
inline constexpr uint32_t kPageSize = 1u << kPageBits;  // 256 KiB payload arena pages
inline constexpr uint32_t kMaxPages = (1u << (32 - kPageBits)) - 1;
// Depth lanes all tracks may allocate beyond 4 per zone stored in lanes (TraceModel::add_zone).
inline constexpr uint64_t kLaneAllowance = 65536;
// Dropped ranges kept per track; further reports fold into a neighbour (counts stay exact).
inline constexpr size_t kMaxDroppedRanges = 100000;
// Sessions (file stream ids) one source may open, and streams its Hellos may create (save_svkt writes one file
// stream id per stream, so a saved file never needs more). Beyond them a source is hostile or corrupt: further
// sessions are ignored; a Hello that would create a further stream is counted as malformed and its session's
// messages are discarded until a Hello of an already known instance.
inline constexpr size_t kMaxSessionsPerSource = 4096;
inline constexpr size_t kMaxStreamsPerSource = 4096;

// Payload encoding (model-internal, in the stream arena):
//   u32 length (of what follows) · u8 nflows · nflows x (u8 phase, u64 id) · u8 nargs ·
//   nargs x (u32 key (global string id), u8 type, value)   value: I64/U64/F64 8 bytes, Bool 1 byte,
//                                                            StrInline u16 len + bytes, StrId u32 global id
// Message text: u32 length · bytes.

// Producer id -> global id map of one session (string or source location ids). Entries hold global id + 1 so that 0
// means "not defined (yet)": a global id of 0 is a real mapping (the empty string is global string 0; a StringDef
// with empty text must not become "<str N>"). Producers number their ids from 1 up, so small ids go into a dense
// vector. It grows only in proportion to the entries stored in it (at most 4 slots per entry plus kDenseSlack): a
// hostile id such as 0xFFFFF must not commit megabytes per session (a file may hold 4096 sessions). Every other id
// goes into the hash map; an id may sit in the map and later also in the vector (it grew over it): lookup() prefers
// the vector, and a later store() of an id that fits the vector always writes there.
struct IdMap {
    static constexpr uint32_t kDenseLimit = 1u << 20;
    static constexpr size_t kDenseSlack = 256;
    std::vector<uint32_t> small;
    std::unordered_map<uint32_t, uint32_t> big;
    size_t small_used = 0;  // non-zero entries in small

    // kNone for an unknown id.
    uint32_t lookup(uint32_t id) const {
        if (id < small.size() && small[id] != 0) return small[id] - 1;
        if (big.empty()) return kNone;
        auto it = big.find(id);
        return it == big.end() ? kNone : it->second - 1;
    }
    void store(uint32_t id, uint32_t v) {
        const size_t allowed = std::min<size_t>(kDenseLimit, 4 * (small_used + 1) + kDenseSlack);
        if (id >= small.size() && id < allowed)
            small.resize(std::min(allowed, std::max<size_t>(size_t(id) + 1, small.size() * 2)), 0);
        if (id < small.size()) {
            if (small[id] == 0) ++small_used;
            small[id] = v + 1;
        } else {
            big[id] = v + 1;
        }
    }
    size_t memory_bytes() const { return small.capacity() * sizeof(uint32_t) + big.size() * 32; }
};

// Ingestion: one Session per (source, file stream id). It owns the id spaces of that connection / file stream.

struct TraceModel::Session final : DecodeHandler {
    TraceModel& m;
    Source& src;
    uint32_t file_stream_id = 0;
    uint32_t stream = kNone;
    bool in_history = false;
    // Ingest epoch (FlowIndexEntry::epoch; Instant, LogMessage, FrameMark and CounterSample carry it too): new per
    // session, and again at Hello and HistoryBegin, where a producer (re)starts sending what it retained. Points and
    // items of one epoch are never copies of each other within the dedupe tolerance: a producer sends each record
    // once per connection.
    uint32_t epoch = 0;
    void new_epoch() { epoch = ++m.next_epoch_; }
    int64_t live_span = -1;  // index into Stream::live_spans_ of this live session's span (-1 = none)
    // A Hello beyond kMaxStreamsPerSource was refused: everything up to the next Hello is discarded.
    bool discard_until_hello = false;

    IdMap str_ids;                                            // producer string id -> global string id
    std::unordered_map<uint32_t, uint32_t> str_placeholders;  // producer id -> placeholder global id
    IdMap loc_ids;                                            // producer loc id -> loc index
    std::unordered_map<uint32_t, uint32_t> loc_placeholders;  // producer loc id -> placeholder loc index

    uint64_t last_track_id = 0;
    uint32_t last_track = kNone;
    // OpenZone set tracking within the current Events message
    bool open_set_active = false;
    int open_set_last_depth = -1;
    std::vector<uint8_t> scratch;
    IngestStats* st = nullptr;

    // ---- Events deferred until the clock log covers them ----
    // Ticks are mapped to ns when a record is ingested. Ticks newer than the stream's latest ClockSync can only be
    // extrapolated from the last segment, and the producer's tick rate against its monotonic clock is not constant
    // (NTP slews CLOCK_MONOTONIC; WSL2 was measured changing it by ~5 % in steps). Extrapolated times are then off by
    // (rate change x time since the sample) - milliseconds - which reorders causally related events across
    // processes. So an Events message holding a tick beyond the latest sample waits (in arrival order, with every
    // later Events message of this stream) until a ClockSync covers it, and is then mapped by interpolation.
    // Definitions and other messages are applied immediately (producer ids are never reused within a connection,
    // so applying them early is safe). Forced out with extrapolation: at HistoryEnd / Goodbye / end of source /
    // flush_pending(), after kMaxDeferNs on a live source (producer that samples rarely), and over kMaxDeferBytes.
    // Streams whose ticks are monotonic ns (ns_per_tick 1, e.g. the Python client) map exactly and never wait.
    struct DeferredEvents {
        uint64_t max_tick = 0;
        uint64_t since_ns = 0;  // consumer monotonic time it was deferred
        std::vector<uint8_t> payload;
    };
    static constexpr uint64_t kMaxDeferNs = 250'000'000;
    static constexpr size_t kMaxDeferBytes = 64u << 20;
    std::deque<DeferredEvents> deferred;
    size_t deferred_bytes = 0;
    bool should_defer(const uint8_t* p, size_t n, uint64_t& max_tick);
    void defer(const uint8_t* p, size_t n, uint64_t max_tick);
    // Ingests deferred messages now covered by the clock log; also those deferred before force_before_ns (consumer
    // monotonic), or all of them if force_all. Stops once consumer monotonic time reaches deadline_ns (the ingest
    // budget; the caller resumes later - later Events keep queueing behind, so order is preserved). Returns false
    // if it stopped because of the deadline.
    bool drain_deferred(bool force_all, uint64_t force_before_ns = 0, uint64_t deadline_ns = ~0ull);

    Session(TraceModel& model, Source& s, uint32_t sid) : m(model), src(s), file_stream_id(sid) { new_epoch(); }

    Stream& S();
    uint32_t ensure_stream();
    uint32_t gstr(uint32_t pid);
    uint32_t gloc(uint32_t pid);
    // kind_hint: see TraceModel::get_track.
    Track& track(uint64_t track_id, int kind_hint = -1);
    int64_t ns(uint64_t ticks) { return m.stream_mut(ensure_stream()).clock.to_ns(ticks); }
    // survives: see TraceModel::alloc_payload.
    uint32_t encode_payload(const FlowsView& flows, const ArgsView& args, bool& truncated, bool survives);
    void begin_history();
    void end_history();
    // Live sessions: closes this session's live span (end of the connection).
    void close_live_span();

    void on_hello(const HelloMsg&) override;
    void on_system_info(const SystemInfoMsg&) override;
    void on_clock_sync(const ClockSyncMsg&) override;
    void on_string_def(uint32_t id, std::string_view text) override;
    void on_source_loc_def(const SourceLocDefMsg&) override;
    void on_track_def(const TrackDefMsg&) override;
    void on_events_begin(uint64_t track_id) override;
    void on_zone(uint64_t track_id, const ZoneRec&) override;
    void on_instant(uint64_t track_id, const InstantRec&) override;
    void on_counter(uint64_t track_id, const CounterRec&) override;
    void on_message(uint64_t track_id, const MessageRec&) override;
    void on_frame(uint64_t track_id, const FrameRec&) override;
    void on_flow(uint64_t track_id, const FlowRec&) override;
    void on_fiber_slice(uint64_t track_id, const FiberSliceRec&) override;
    void on_open_zone(uint64_t track_id, const OpenZoneRec&) override;
    void on_events_empty(uint64_t track_id) override;
    void on_dropped(const DroppedMsg&) override;
    void on_history_begin(uint8_t reason) override;
    void on_history_end() override;
    void on_track_end(const TrackEndMsg&) override;
    void on_tier_coverage(const TierCoverageMsg&) override;
    void on_time_offset(int64_t offset_ns) override;
    void on_stream_alignment(const StreamAlignmentMsg&) override;
    void on_malformed(uint8_t type, const char* what) override;
};

struct TraceModel::Source {
    SourceId id = 0;
    SourceKind kind = SourceKind::File;
    std::unique_ptr<FileReader> file;
    std::shared_ptr<Connection> conn;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> manual;  // (stream id, framed messages)
    bool manual_ended = false;
    std::vector<uint8_t> batch;  // current live/manual batch
    uint32_t batch_stream = 0;
    size_t batch_pos = 0;
    std::unordered_map<uint32_t, std::unique_ptr<Session>> sessions;
    bool done = false;
    bool stream_cap_logged = false;  // kMaxStreamsPerSource was reached (logged once)
};

uint64_t fnv1a(const void* p, size_t n, uint64_t h = 1469598103934665603ull);

}  // namespace svkt::reader
