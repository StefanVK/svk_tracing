// WireEncoder: converts internal records (rec::View) and metadata into PROTOCOL messages.
//
// Used by svkt::save (single-stream .svkt file) and designed for reuse by the live streamer.
//
// Internal API
// ------------
//   WireEncoder enc(g, opts);
//   enc.hello(caps);                 // Hello (process/host/clock-domain/ns_per_tick from Global)
//   enc.clock_log(samples);          // ClockSync for every sample
//   enc.history_begin(reason);       // HistoryBegin (0 connect, 1 snapshot file)
//   enc.tier_coverage(ci);           // TierCoverage (TrackDef for the source thread first)
//   enc.add(view);                   // one record -> definitions (StringDef/SourceLocDef/TrackDef,
//                                    //  emitted immediately) + record appended to the per-track
//                                    //  pending Events batch (flushed at ~256 KiB per track or
//                                    //  when all pending batches exceed opts.max_pending)
//   enc.open_zones(track, p, n);     // flushes the track's pending batch, then one Events message
//                                    //  with the complete OpenZone set (outermost first)
//   enc.dropped(...), enc.track_end(...), enc.clock_sync(s)
//   enc.flush();                     // emit all pending Events messages
//   enc.history_end();
//   enc.out()                        // complete, framed messages; the caller drains this buffer
//                                    //  (write to file/socket) and clears it whenever convenient.
//
// Streaming notes (for the live server):
//  * One encoder per connection (string/loc ids are connection-scoped). reset() forgets all
//    interned ids/definitions (new connection) without reallocating.
//  * opts.min_level implements SetStreamLevel (records below are skipped; add() returns false).
//  * Track definitions are lazy: the first record/coverage/open-zone set referencing a track
//    sends its TrackDef (resolve_track(): thread table / graveyard; for fibers the fiber table, the
//    snapshot's fiber-table captures and FiberEnd records, DESIGN 1.8). FiberEnd records (internal
//    kind rec::kRecFiberEnd) are consumed by add() as metadata, never encoded or level-filtered.
//    resend_track_if_renamed(track) re-sends a thread's TrackDef when its name_version changed.
//  * Interned strings are bounded (opts.intern_max_entries / intern_max_bytes); when full the
//    table is cleared and texts are re-sent with new (never reused) ids, as PROTOCOL 1 allows.
//  * The encoder does not track seq numbers; streaming cursors (per-thread last seq, per-chunk
//    streamed offset, recovery from lower tiers, Dropped ranges) belong to the caller, which
//    has rec::View::src / seq for every record.
//  * With opts.file_stream_prefix every message is preceded by `u32 stream_id` (PROTOCOL 8).
#pragma once

#include "clock.hpp"
#include "core.hpp"
#include "record.hpp"
#include "snapshot.hpp"

#include <svkt/protocol.hpp>

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace svkt::detail {

struct EncoderOptions {
    bool file_stream_prefix = false;
    uint32_t stream_id = 0;
    uint8_t min_level = 0;
    size_t events_split = proto::kEventsSplitSize;
    size_t max_pending = 4u << 20;
    size_t intern_max_entries = 65536;
    size_t intern_max_bytes = 8u << 20;
};

class WireEncoder {
public:
    WireEncoder(Global& g, const EncoderOptions& opts);

    std::vector<uint8_t>& out() { return out_; }
    EncoderOptions& options() { return opts_; }

    void hello(uint64_t capabilities);  // Hello, then SystemInfo
    // SystemInfo: the machine's entries and the application's (set_system_info) as they are now. Skipped when
    // there are none unless even_if_empty (a resend after the last application entry was removed).
    void system_info(bool even_if_empty);
    // The AppInfo version of the last SystemInfo written.
    uint64_t system_info_version() const { return system_info_version_; }
    void clock_sync(const clk::Sample& s);
    void clock_log(const std::vector<clk::Sample>& samples);
    void history_begin(uint8_t reason);
    void history_end();
    void tier_coverage(const CoverageInfo& ci);
    void dropped(uint64_t source_track, uint64_t count, uint64_t t_from, uint64_t t_to);
    void track_end(uint64_t track, uint64_t t);

    // Converts and batches one record. Returns false if it was filtered (level) or malformed.
    bool add(const rec::View& v);
    // Sends the complete open-zone set of `track` (entries outermost first). With allow_empty, a set that is empty
    // (n == 0 or everything below the stream level) is sent as an Events message without records (PROTOCOL 5.1).
    void open_zones(uint64_t track, const OpenZoneInfo* entries, size_t n, bool allow_empty = false);
    // Emits all pending Events batches.
    void flush();
    void flush_track(uint64_t track);

    void ensure_track(uint64_t track);
    // Fiber metadata (DESIGN 1.8).
    // Snapshot mode (saves, connect history): the snapshot's fiber-table captures and every FiberEnd
    // record of the snapshot are loaded up front (a compact copy: the streamer frees history chunks
    // progressively), so a fiber track is defined with its final metadata before its first record, and
    // a fiber that is provably not alive at the capture resolves as ended (the caller sends TrackEnd
    // after its records; t = 0 if its end time is unknown).
    void preload_fibers(const Snapshot& s);
    // Live mode: the fiber table first (alive fibers, renames), then a FIFO-bounded cache of ended
    // fibers (fed by FiberEnd records and, at the switch, by the newest ended fibers of the history).
    void end_snapshot_mode();
    // Current metadata of a track (TrackInfo::busy: alive, name not readable right now).
    TrackInfo resolve_track(uint64_t track);
    void resend_track_if_renamed(uint64_t track);
    // Re-sends the TrackDef of a defined track if `now` (a fresh resolve_track) has another name.
    void refresh_track(uint64_t track, const TrackInfo& now);
    // Forgets a defined track (after its TrackEnd): a later record re-sends its TrackDef. Keeps the
    // per-connection track map bounded under thread/fiber churn. A fiber track that was defined
    // without metadata is remembered (FIFO-bounded): if its FiberEnd record arrives later, its real
    // TrackDef and TrackEnd are sent then.
    void forget_track(uint64_t track);
    // Bound of the live ended-fiber cache and of the remembered anonymous fibers (per connection).
    static constexpr size_t kLiveFiberMetaCap = 16384;
    size_t live_fiber_cache_size() const { return fiber_meta_.size(); }
    size_t anon_forgotten_size() const { return anon_forgotten_.size(); }
    bool snapshot_mode() const { return snapshot_mode_; }
    const std::unordered_map<uint64_t, TrackInfo>& tracks() const { return tracks_; }
    void reset();

    uint64_t records_encoded() const { return records_; }
    // Bytes of records batched but not yet emitted into out() (see flush()).
    size_t pending_bytes() const { return pending_total_; }

private:
    size_t begin_msg(proto::Msg type);
    void end_msg(size_t token);
    uint32_t intern(std::string_view s);
    uint32_t ensure_loc(uint32_t loc);
    uint32_t flow_name(uint32_t loc);
    void send_track_def(uint64_t track, const TrackInfo& info);
    void encode_record(std::vector<uint8_t>& buf, const rec::View& v);
    size_t encode_fast(uint8_t* dst, const rec::View& v);
    void fiber_end(const rec::View& v);
    void cache_ended_fiber(uint64_t track, TrackInfo info);
    void remember_anon(uint64_t track);

    Global& g_;
    EncoderOptions opts_;
    uint64_t system_info_version_ = 0;
    std::vector<uint8_t> out_;
    std::unordered_map<std::string, uint32_t> strings_;
    size_t string_bytes_ = 0;
    uint32_t next_string_ = 1;
    std::vector<uint8_t> loc_sent_;  // indexed by loc id: 0 = not sent, 1 = sent, 2 = unknown
    // Indexed by loc id: the string id of the loc's name for Flow records (flow_name); 0 = not looked up yet,
    // kNoFlowName = the loc has no name.
    static constexpr uint32_t kNoFlowName = 0xFFFFFFFFu;
    std::vector<uint32_t> loc_flow_name_;
    std::unordered_map<uint64_t, TrackInfo> tracks_;
    // Snapshot mode (preload_fibers): one entry per fiber track, sorted by track; names in snap_names_.
    struct SnapFiber {
        uint64_t track, parent, t_create, t_end;
        uint32_t name_off;
        uint8_t name_len;
        uint8_t ended;  // 1: not alive at the capture
        uint8_t prio;   // 0 start capture, 1 end capture, 2 FiberEnd record (higher wins)
        uint8_t busy;   // alive, name not read (Busy entry)
    };
    std::vector<SnapFiber> snap_meta_;
    std::string snap_names_;
    bool snapshot_mode_ = false;
    uint32_t untracked_at_capture_ = 0;
    // Live mode: ended fibers (FIFO-bounded) and fibers forgotten while undefined (FIFO-bounded).
    std::unordered_map<uint64_t, TrackInfo> fiber_meta_;
    std::deque<uint64_t> fiber_meta_fifo_;
    std::unordered_set<uint64_t> anon_forgotten_;
    std::deque<uint64_t> anon_fifo_;
    struct Pending {
        std::vector<uint8_t> bytes;
    };
    std::unordered_map<uint64_t, Pending> pending_;
    Pending* cache_pending_ = nullptr;  // pending_[cache_track_]
    uint64_t cache_track_ = 0;
    size_t pending_total_ = 0;
    uint64_t records_ = 0;
    std::vector<uint8_t> tmp_;
    // scratch for payload decoding
    struct ArgTmp {
        uint32_t key;
        rec::Item item;
    };
    std::vector<ArgTmp> args_;
    std::vector<std::pair<uint8_t, uint64_t>> flows_;
};

}  // namespace svkt::detail
