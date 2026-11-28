// Streamer: the per-connection producer side of a live stream (DESIGN 1.7), independent of
// sockets. It writes complete, framed PROTOCOL messages into out(); the server drains that buffer
// into the socket and calls pump() again when it runs low (backpressure).
//
// History (on connect)
// --------------------
// start() reads the global chunk completion counter, then takes a snapshot (snapshot.hpp:
// complete and duplicate-free under concurrent recording/demotion) and emits Hello, the clock
// log, HistoryBegin{0} and TierCoverage. pump() then encodes the snapshot's records
// incrementally (bounded output per call), followed by the OpenZone sets (minus zones whose
// Zone record was sent), TrackEnd for tracks not alive at the snapshot (a thread that exited after
// the cut is ended by track maintenance, after its live records) and HistoryEnd. Per source thread
// the highest seq of the snapshot becomes the live cursor. Between the counter read and the snapshot,
// start() also reads the seq floor (ThreadSlot::seq_floor) of every thread that is Active and was
// attached before the cut: its cursor starts at max(floor, highest snapshot seq), so a thread that
// had no record in the history (attached, nothing recorded yet, or its records aged out) still has
// a baseline and its records lost from tier 0 before the walk reached them are a gap. A thread
// attached after the cut starts at seq 0.
//
// Live streaming
// --------------
// Each live pass (one per stream interval):
//   1. lists the threads' current (writing) chunks,
//   2. walks tier-0 chunks closed since the last pass (FIFO = completion order) and copies the
//      bytes not yet streamed (per-chunk offsets keyed by (index, generation)),
//   3. if tier 0 is caught up, copies the new bytes of the writing chunks listed in step 1.
// Listing the writing chunks *before* tier 0 guarantees per-source seq order: a chunk that is
// closed between the two listings is found in tier 0 and processed before its successor.
// Per source thread a record is emitted iff seq > cursor; a jump (seq > cursor + 1) means
// records were lost from tier 0 before they could be streamed (slow consumer) -> a gap.
//
// Exited threads
// --------------
// A thread that exits has no later record that could reveal a jump: if its last tier-0 chunks
// are recycled before they are streamed, nothing else would notice. Track maintenance therefore
// observes thread exits (thread table, under the pool lock: the exiting thread closed its last
// chunk into tier 0 before, in the same lock hold that marked it Exited, and its final seq is no
// longer written). After the next live pass that completes the tier-0 walk, every record of the
// thread was either streamed or recycled out of tier 0, so a final seq above the cursor is a gap
// [cursor + 1, final] (recovered / reported like any other). The observation also runs while
// track maintenance waits (history being sent, output queue full: observe_exits). If the slot
// was reused before the exit was observed, the final seq comes from the graveyard (bury_locked
// stores it): the exit scan also reads the entries buried since its previous run (a thread never
// seen in this connection gets a seq-0 cursor there, as in source()), and track maintenance's
// lookup carries it. Only a thread evicted from the graveyard (4 x max_threads burials) has no
// final seq: an open gap then recovers what is still in the lower tiers. The thread's TrackEnd
// and cursor wait until the exit is resolved and its gaps are recovered. An exited thread none
// of whose records was seen yet (one that started before the cut, or a track defined only by its
// OpenZone set at the history end) gets a source too, so its TrackEnd also waits for the next
// complete tier-0 walk; its cursor is the seq floor (attached before the cut), seq 0 (after it),
// or none (an unknown track, or a thread that had exited by the floor scan: all its records
// preceded the snapshot); without a cursor its exit is not resolved against a final seq.
//
// Recovery (DESIGN 1.7 "recovered from the tiers they were demoted into")
// -----------------------------------------------------------------------
// A gap's records were in tier-0 chunks closed after the source's checkpoint `ck` (the tier-0
// cursor before the pass that last advanced the source's cursor), so their demoted copies are in
// a tier >= 1 demotion chunk or in a tier >= 1 FIFO chunk closed after ck. One pass after a gap
// was found (so in-flight demotions have finished; also postponed while a chunk is mid-demotion),
// a recovery round scans those chunks in data-flow order (D1, F1, D2, F2, ...) and emits every
// record inside a gap (out of order; consumers sort). A round is resumable: each live pass scans
// at most ~4 MiB of chunks and adds at most high_water / 2 of output, then continues where it
// stopped in the next pass, so the output queued per connection stays bounded however large the
// lower tiers are. A tier's scan is bounded by the completion seq read when the round reaches it
// (chunks closed into it later only hold records already scanned in a lower tier or in its
// demotion chunk; the tier's mutex is passed first, so a demotion in flight into it has finished),
// so a round ends however fast the tiers fill. Gaps found meanwhile wait for the
// next round; so does the rest of a gap that was open when the round began and was bounded
// during it (records of that range may have reached a tier after the round scanned it, so only
// the holes below what was found count as lost). What is not found is truly
// lost: Dropped{source, count, t_from, t_to} with the end times of the records bracketing the gap.
#pragma once

#include "core.hpp"
#include "encoder.hpp"
#include "snapshot.hpp"

#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace svkt::detail {

struct StreamCounters {
    uint64_t records_sent = 0;       // records encoded (after the stream level filter)
    uint64_t records_lost = 0;       // reported in Dropped messages
    uint64_t records_recovered = 0;  // emitted from lower tiers after their tier-0 chunk was recycled
    uint64_t dropped_messages = 0;
    uint64_t recovery_scans = 0;
    uint64_t gaps = 0;
    uint64_t live_passes = 0;
    uint64_t history_records = 0;
};

class Streamer {
public:
    explicit Streamer(Global& g);

    // Begins a new connection's stream (new id space): snapshot + Hello, clock log, HistoryBegin,
    // TierCoverage. `caps` = Hello capabilities.
    void start(uint64_t caps);
    // Releases per-connection memory (connection closed).
    void stop() noexcept;
    bool active() const { return active_; }
    bool in_history() const { return history_; }

    // Appends output until out().size() >= high_water or there is nothing more to send right now.
    // In history mode it continues the history; otherwise it runs one live pass (+ recovery).
    void pump(size_t high_water);

    // Periodic messages (live; the server decides the cadence).
    void clock_sync();              // ClockSync with a fresh bracketed sample
    void system_info_if_changed();  // SystemInfo again when set_system_info changed it since the last one sent
    void open_zones();              // OpenZone sets of tracks whose open-zone stack changed (~10 Hz)
    void track_maintenance();       // TrackDef re-send on rename, TrackEnd for ended tracks (~1 Hz)
    // Only the thread-exit observation of track_maintenance (emits nothing): ~1 Hz while track maintenance
    // cannot run (history being sent, output queue full).
    void observe_exits();

    // Control replies (written immediately into out()).
    void pong(uint64_t token, uint64_t consumer_ns);
    void response(uint32_t request_id, uint8_t status, std::string_view message);
    void goodbye();
    void set_min_level(uint8_t level);
    uint8_t min_level() { return enc_.options().min_level; }

    std::vector<uint8_t>& out() { return enc_.out(); }
    WireEncoder& encoder() { return enc_; }
    const StreamCounters& counters() const { return c_; }

    // Tests: called by start() right after the history snapshot was taken, before anything is encoded.
    void (*test_after_snapshot)(void*) = nullptr;
    void* test_after_snapshot_arg = nullptr;
    // Tests: called by each live pass right after it listed the writing chunks.
    void (*test_after_listing)(void*) = nullptr;
    void* test_after_listing_arg = nullptr;
    // Tests: chunks a recovery step may scan per pass (0: the default, ~4 MiB worth).
    uint32_t test_recover_max_chunks = 0;

private:
    struct LRef {
        uint32_t idx;
        uint32_t gen;
        uint64_t owner;      // source thread of single-source chunks (0 for demotion chunks)
        uint64_t close_seq;  // 0 for writing / open demotion chunks
    };
    struct ChunkPos {
        uint32_t gen = 0xFFFFFFFFu;
        uint32_t off = 0;
    };
    struct Gap {
        uint64_t lo, hi;  // seq range [lo, hi]; hi = ~0 for an open gap (upper end unknown)
        uint64_t t_from, t_to;
        uint64_t ck;    // tier >= 1 chunks closed after this completion seq may hold the records
        uint64_t pass;  // pass in which the gap was found
        uint64_t found = 0;
        uint64_t max_found = 0;
        uint64_t t_max_found = 0;
        bool open_in_round = false;  // open when its recovery round began (it may be bounded during the round)
    };
    enum class ExitState : uint8_t { None, Pending, Resolved };
    struct Src {
        // Seqs here (cursor, Gap::lo/hi/max_found) are extended to 64 bits (ext_seq): record seqs are 40 bits and
        // wrap, so they are never compared directly.
        uint64_t cursor = 0;  // highest seq streamed (or passed by the level filter)
        uint64_t last_t = 0;  // end time of the record at cursor
        uint64_t ck = 0;
        bool baseline = false;  // cursor is meaningful (gaps can be detected)
        // Thread exit (see "Exited threads" in the header comment).
        ExitState exit = ExitState::None;
        bool final_known = false;  // final_seq40 is the thread's last assigned seq
        uint64_t final_seq40 = 0;
        uint64_t t_exit = 0;
        uint64_t exit_pass = 0;  // pass_ when the exit was observed
        std::vector<Gap> gaps;
    };
    struct ExitCand {
        uint32_t slot;
        uint64_t track, seq40, t_create, t_exit;
    };

    void history_step(size_t high_water);
    void finish_history();
    void live_pass(size_t high_water);
    bool process_tier0(size_t high_water, uint64_t ck);
    void process_chunk(const LRef& r, uint64_t ck);
    void on_record(const rec::View& v, uint64_t ck);
    bool emit(const rec::View& v);
    Src& source(uint64_t src);
    static uint64_t ext_seq(const Src& s, uint64_t seq40);
    void add_gap(Src& s, uint64_t lo, uint64_t hi, uint64_t t_from, uint64_t t_to);
    void suspect(uint64_t owner);
    void scan_exits();
    void scan_graveyard();
    void observe_exit_cands();
    void on_exit_observed(Src& s, bool final_known, uint64_t final_seq40, uint64_t t_exit);
    void resolve_exits();
    // `now`: a fresh lookup of the (ended or unknown) track.
    bool exit_pending(uint64_t src, const TrackInfo& now);
    // A source created to follow the exit of a thread none of whose records was seen yet.
    Src& exit_source(uint64_t track, bool known, uint64_t t_create);
    // Seq floors read by start() (see "History (on connect)" in the header comment): per thread slot, the track
    // that was Active and attached before the cut (0: none) and its ThreadSlot::seq_floor (40 bits).
    struct Floor {
        uint64_t track = 0;
        uint64_t seq40 = 0;
    };
    void read_floors(uint32_t lim);
    bool has_floor(uint64_t src) const;
    // Gives a new source of a thread with a floor its baseline (cursor = floor, checkpoint = hist_ck_).
    bool apply_floor(uint64_t src, Src& s);
    using SrcMap = std::unordered_map<uint64_t, Src>;
    // Drops the cursor of a source whose exit was resolved (records it in exit_done_).
    SrcMap::iterator erase_src(SrcMap::iterator it);
    // (src, seq) pairs emitted during one recovery scan
    struct SeenKey {
        uint64_t src, seq;
        bool operator==(const SeenKey& o) const { return src == o.src && seq == o.seq; }
    };
    struct SeenKeyHash {
        size_t operator()(const SeenKey& k) const noexcept {
            uint64_t h = (k.src * 0x9E3779B97F4A7C15ull) ^ (k.seq + 0x632BE59BD9B4E019ull);
            h ^= h >> 31;
            return static_cast<size_t>(h * 0xBF58476D1CE4E5B9ull);
        }
    };
    // One step of the current recovery round (starting one if gaps wait): returns once out + pending reaches
    // `budget` or a chunk-count bound (at least one chunk per call).
    void recover(size_t budget);
    void finish_recovery();
    void scan_for_gaps(const LRef& r);
    bool demotion_in_flight();
    // A recovery round: the gaps found before pass `pass` are recovered over as many passes as the output and
    // scan bounds need, scanning D1, F1, D2, F2, ... in data-flow order from where the previous step stopped.
    struct Recovery {
        bool active = false;
        uint64_t pass = 0;          // gaps with Gap::pass < pass belong to this round
        uint64_t ck = 0;            // tier >= 1 chunks closed after this completion seq may hold their records
        uint32_t tier = 1;          // tier being scanned
        bool demo_done = false;     // its demotion chunk was scanned
        uint64_t after = 0;         // its FIFO chunks closed up to this completion seq were scanned
        uint64_t until = 0;         // ... and those closed after this one are not scanned (tier_start)
        LRef from{kNone, 0, 0, 0};  // FIFO entry the scan of the tier continues after
        // (src, seq) emitted in this round: one entry per recovered record (tens of bytes each, up to the records
        // the tiers >= 1 hold), freed when the round ends.
        std::unordered_set<SeenKey, SeenKeyHash> seen;
        std::unordered_set<uint64_t> seen_chunks;  // (generation, index) scanned in this round
    };
    Recovery rec_;

    // listings (pool lock, no allocation under it: vectors are reserved beforehand)
    void list_writing(std::vector<LRef>& out);
    bool list_tier0_new(std::vector<LRef>& out, size_t max);  // true: more entries may follow
    // Up to `max` chunks of the tier's FIFO with after < close_seq <= until, in FIFO order, starting after `from`
    // (or at the head if it left the FIFO). Returns true when no chunk of that range is left after the listed ones.
    // `skip`: an entry up to which the FIFO was handled (`from` or a later entry at or below `after`).
    bool list_fifo_range(uint32_t tier, const LRef& from, uint64_t after, uint64_t until, size_t max,
                         std::vector<LRef>& out, LRef& skip);
    // A recovery round reaches `tier`: its demotion chunk (false: none) and the completion seq bounding its FIFO.
    bool tier_start(uint32_t tier, LRef& demo, uint64_t& until);
    // The newest chunk of the tier's FIFO closed at or before `after` (kNone: none, start at the head).
    LRef fifo_start(uint32_t tier, uint64_t after);

    Global& g_;
    WireEncoder enc_;
    StreamCounters c_;
    bool active_ = false;
    bool history_ = false;

    // history
    Snapshot snap_;
    size_t hist_chunk_ = 0, hist_off_ = 0;
    struct OpenKey {
        uint64_t track, t_begin;
        uint16_t depth;
        bool operator==(const OpenKey& o) const { return track == o.track && t_begin == o.t_begin && depth == o.depth; }
    };
    struct OpenKeyHash {
        size_t operator()(const OpenKey& k) const noexcept {
            uint64_t h =
                k.track * 0x9E3779B97F4A7C15ull ^ (k.t_begin + 0x632BE59BD9B4E019ull) ^ (uint64_t(k.depth) << 48);
            h ^= h >> 29;
            return static_cast<size_t>(h * 0xBF58476D1CE4E5B9ull);
        }
    };
    std::unordered_set<OpenKey, OpenKeyHash> hist_open_;
    uint64_t hist_start_ticks_ = 0;
    uint64_t hist_ck_ = 0;
    // Per thread slot (16 bytes each, per connection; an entry is cleared when its source is dropped).
    std::vector<Floor> floor_;

    // live
    uint64_t pass_ = 0;
    uint64_t t0_cursor_ = 0;          // completion seq of the newest tier-0 chunk handled
    LRef t0_anchor_{kNone, 0, 0, 0};  // that chunk (continue the FIFO walk after it)
    LRef t0_visit_{kNone, 0, 0, 0};   // last tier-0 entry visited by list_tier0_new
    uint64_t t0_visits_ = 0;          // entries visited in the current process_tier0 call
    std::vector<ChunkPos> pos_;       // per chunk index: streamed offset of generation gen
    std::unordered_map<uint64_t, Src> srcs_;
    uint64_t cache_src_ = 0;
    Src* cache_src_ptr_ = nullptr;  // srcs_[cache_src_]; reset whenever srcs_ entries are erased
    uint64_t gap_count_ = 0;        // gaps pending recovery (all sources)
    uint32_t recovery_postponed_ = 0;
    std::vector<uint8_t> buf_;
    std::vector<LRef> wl_, fl_, rl_;
    // exited threads
    std::vector<uint64_t> exit_seen_;  // per thread slot: track whose exit the slot scan observed (0 = none)
    // Per thread slot: newest track of the slot whose source was dropped after its exit was resolved (0 = none).
    // Track ids of one slot grow with each reuse, and a slot's previous thread is buried (graveyard) before the
    // next one can even exit, so a graveyard entry with a track <= this was handled.
    std::vector<uint64_t> exit_done_;
    std::vector<ExitCand> exit_cand_;
    uint64_t grave_seen_ = 0;     // graveyard burials (Global::grave_total) looked at
    uint32_t pending_exits_ = 0;  // sources in ExitState::Pending

    // open zones: last set sent per track
    std::unordered_map<uint64_t, std::vector<OpenZoneInfo>> open_sent_;
    std::vector<OpenZoneInfo> oz_;
};

}  // namespace svkt::detail
