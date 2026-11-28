#include "streamer.hpp"

#include <algorithm>

namespace svkt::detail {

using proto::Msg;
using proto::Writer;

namespace {

// Record seq numbers are 40 bits (record.hpp) and wrap after 2^40 records of one thread. The streamer keeps
// per-source cursors in an extended 64-bit space: the first seq seen of a source maps to kSeqMod + seq, later
// ones to the value nearest to the cursor modulo 2^40 (the records of one thread that are retained or in flight
// span far fewer than 2^39 seqs). Starting at kSeqMod keeps "older than the cursor" from underflowing.
constexpr uint64_t kSeqMod = 1ull << 40;

inline uint64_t unwrap_seq(uint64_t ref, uint64_t seq40) {
    const uint64_t d = (seq40 - ref) & (kSeqMod - 1);
    return d < kSeqMod / 2 ? ref + d : ref - (kSeqMod - d);
}

template <class C>
void release(C& c) noexcept {
    try {
        C().swap(c);
    } catch (...) {
        c.clear();  // (MSVC allocates in the default constructors of unordered containers)
    }
}

// FIFO entries / thread slots visited per pool-lock hold (application threads switching chunks
// wait for the lock).
constexpr int kListBatch = 256;

}  // namespace

Streamer::Streamer(Global& g) : g_(g), enc_(g, EncoderOptions{}) {
    // Smaller per-track batches than file saves: output reaches the socket sooner and the
    // amount generated beyond the caller's high-water mark stays small.
    enc_.options().max_pending = 1u << 20;
}

void Streamer::stop() noexcept {
    active_ = false;
    history_ = false;
    cache_src_ptr_ = nullptr;
    gap_count_ = 0;
    release(snap_.chunks);
    release(snap_.open_zones);
    release(snap_.coverage);
    release(snap_.clocks);
    snap_ = Snapshot{};
    release(hist_open_);
    release(srcs_);
    release(open_sent_);
    release(exit_seen_);
    release(exit_done_);
    release(exit_cand_);
    release(floor_);
    release(rec_.seen);
    release(rec_.seen_chunks);
    rec_.active = false;
    grave_seen_ = 0;
    pending_exits_ = 0;
    enc_.reset();
    enc_.out().clear();
    try {
        enc_.out().shrink_to_fit();
        enc_.out().reserve(1u << 20);
    } catch (...) {
    }
}

void Streamer::start(uint64_t caps) {
    stop();
    enc_.options().min_level = 0;
    active_ = true;
    history_ = true;
    pos_.assign(g_.nchunks, ChunkPos{});
    buf_.resize(g_.chunk_size);
    pass_ = 0;
    t0_anchor_ = LRef{kNone, 0, 0, 0};
    t0_visit_ = t0_anchor_;
    recovery_postponed_ = 0;

    // The completion counter is read *before* the snapshot: every chunk closed later is handled
    // by the live passes (records already in the snapshot are skipped by the seq cursors).
    uint32_t floor_lim = 0;
    {
        BulkLock lk(g_.mu);
        floor_lim = std::min(g_.next_unused, g_.max_threads);
        hist_ck_ = g_.close_seq;
        // Taken in the same lock hold: a thread that exits (t_exit) or attaches later has a later time stamp
        // (both are sampled under the pool lock: t_create in attach_slow, t_exit also when the exit was handed
        // off, drain_exits_locked).
        hist_start_ticks_ = now();
        // Threads buried later had their slot reused after the cut (an exit before it is skipped by t_exit).
        grave_seen_ = g_.grave_total;
        // The newest tier-0 chunk at this point is where the live passes continue (list_tier0_new); without
        // this anchor the first passes would walk the whole tier-0 FIFO under the pool lock to skip the chunks
        // the snapshot covers - on every pass while no new chunk closes.
        const uint32_t tail = g_.tiers[0].tail;
        if (tail != kNone)
            t0_anchor_ = LRef{tail, g_.chunks[tail].generation.load(std::memory_order_relaxed),
                              g_.chunks[tail].owner_track.load(std::memory_order_relaxed), g_.chunks[tail].close_seq};
        t0_visit_ = t0_anchor_;
    }
    t0_cursor_ = hist_ck_;
    // After the hold above, before the snapshot: the seq floors of the threads attached before the cut.
    read_floors(floor_lim);
    take_snapshot(snap_);
    if (test_after_snapshot) test_after_snapshot(test_after_snapshot_arg);
    enc_.preload_fibers(snap_);  // fiber metadata of the history (DESIGN 1.8)

    enc_.hello(caps);
    enc_.clock_log(snap_.clocks);
    enc_.history_begin(0);
    for (const CoverageInfo& ci : snap_.coverage) enc_.tier_coverage(ci);
    hist_open_.reserve(snap_.open_zones.size());
    for (const auto& oz : snap_.open_zones) hist_open_.insert({oz.track, oz.t_begin, oz.depth});
    hist_chunk_ = hist_off_ = 0;
}

bool Streamer::emit(const rec::View& v) {
    if (!enc_.add(v)) return false;
    ++c_.records_sent;
    return true;
}

void Streamer::pump(size_t high_water) {
    if (!active_) return;
    if (history_) history_step(high_water);
    else live_pass(high_water);
}

// ---------------------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------------------
void Streamer::history_step(size_t high_water) {
    rec::View v;
    while (hist_chunk_ < snap_.chunks.size()) {
        SnapChunk& c = snap_.chunks[hist_chunk_];
        const uint8_t* p = c.bytes.data();
        const size_t n = c.bytes.size();
        while (hist_off_ < n) {
            if (enc_.out().size() + enc_.pending_bytes() >= high_water) {
                enc_.flush();
                return;
            }
            if (!rec::decode(p + hist_off_, n - hist_off_, c.owner_track, v)) {
                hist_off_ = n;
                break;
            }
            hist_off_ += v.size;
            if (v.kind == static_cast<uint8_t>(proto::Rec::Zone) && !hist_open_.empty())
                hist_open_.erase({v.track, v.t0, v.depth});
            Src& s = source(v.src);
            const uint64_t seq = ext_seq(s, v.seq);
            // (>=: the record at a seq floor gives the cursor its end time; the snapshot has no duplicates)
            if (!s.baseline || seq >= s.cursor) {
                s.cursor = seq;
                s.last_t = rec::end_time(v);
            }
            s.baseline = true;
            s.ck = hist_ck_;
            ++c_.history_records;
            emit(v);
        }
        SnapBytes().swap(c.bytes);  // release history memory progressively (to the OS, see SnapAllocator)
        ++hist_chunk_;
        hist_off_ = 0;
    }
    finish_history();
}

void Streamer::finish_history() {
    enc_.flush();
    // Open zones at snapshot time, minus those whose Zone record was part of the history.
    std::vector<OpenZoneInfo> group;
    const auto& oz = snap_.open_zones;
    for (size_t i = 0; i < oz.size();) {
        size_t j = i + 1;
        while (j < oz.size() && oz[j].track == oz[i].track) ++j;
        group.clear();
        for (size_t k = i; k < j; ++k)
            if (hist_open_.count({oz[k].track, oz[k].t_begin, oz[k].depth})) group.push_back(oz[k]);
        enc_.open_zones(oz[i].track, group.data(), group.size());
        open_sent_[oz[i].track].assign(oz.begin() + static_cast<ptrdiff_t>(i), oz.begin() + static_cast<ptrdiff_t>(j));
        i = j;
    }
    // Tracks not alive at the snapshot (PROTOCOL 4). A thread's TrackDef reflects the time it was encoded: one that
    // exited after the cut (t_exit later than hist_start_ticks_, both sampled under the pool lock) still has live
    // records to come, so its TrackEnd waits for track maintenance (after them).
    std::vector<std::pair<uint64_t, uint64_t>> ended;
    for (const auto& kv : enc_.tracks())
        if (kv.second.ended && (is_fiber_track(kv.first) || kv.second.t_end <= hist_start_ticks_))
            ended.push_back({kv.first, kv.second.t_end});
    for (const auto& e : ended) {
        enc_.track_end(e.first, e.second);
        enc_.forget_track(e.first);
    }
    enc_.end_snapshot_mode();
    enc_.history_end();
    snap_ = Snapshot{};
    hist_open_ = {};
    history_ = false;
}

// ---------------------------------------------------------------------------------------
// Listings
// ---------------------------------------------------------------------------------------
void Streamer::list_writing(std::vector<LRef>& out) {
    out.clear();
    out.reserve(g_.max_threads);
    // In slot ranges of kListBatch per pool-lock hold (max_threads can be large). Every slot is
    // still observed before tier 0 is listed, which is all the ordering argument needs.
    for (uint32_t base = 0;; base += static_cast<uint32_t>(kListBatch)) {
        BulkLock lk(g_.mu);
        const uint32_t lim = std::min(g_.next_unused, g_.max_threads);
        if (base >= lim) break;
        const uint32_t end = std::min(lim, base + static_cast<uint32_t>(kListBatch));
        for (uint32_t i = base; i < end; ++i) {
            // validated (see writing_chunk_locked): never another thread's or a demotion chunk
            uint32_t gen = 0;
            uint64_t owner = 0;
            const uint32_t c = writing_chunk_locked(g_, i, &gen, &owner);
            if (c != kNone) out.push_back({c, gen, owner, 0});
        }
    }
}

bool Streamer::list_tier0_new(std::vector<LRef>& out, size_t max) {
    out.clear();
    out.reserve(max);
    BulkLock lk(g_.mu);
    uint32_t cur = g_.tiers[0].head;
    // Resume after the last chunk visited by the previous call if it is still in tier 0 with the
    // same generation (everything after it in the FIFO is newer); otherwise from the head, skipping
    // what was handled already. Every visited entry counts toward the per-hold limit, and a batch
    // ends early when an application thread waits for the pool lock.
    if (t0_visit_.idx != kNone) {
        const ChunkHdr& a = g_.chunks[t0_visit_.idx];
        if (a.generation.load(std::memory_order_relaxed) == t0_visit_.gen &&
            a.state.load(std::memory_order_relaxed) == ChunkState::Closed && a.tier == 0)
            cur = a.next;
    }
    for (int n = 0; n < kListBatch && cur != kNone && out.size() < max; ++n) {
        const ChunkHdr& c = g_.chunks[cur];
        const uint32_t gen = c.generation.load(std::memory_order_relaxed);
        const uint64_t owner = c.owner_track.load(std::memory_order_relaxed);
        if (c.close_seq > t0_cursor_) out.push_back({cur, gen, owner, c.close_seq});
        t0_visit_ = LRef{cur, gen, owner, c.close_seq};
        ++t0_visits_;
        cur = c.next;
        if (g_.mu.app_waiting()) break;
    }
    return cur != kNone;  // more entries may follow
}

bool Streamer::list_fifo_range(uint32_t tier, const LRef& from, uint64_t after, uint64_t until, size_t max,
                               std::vector<LRef>& out, LRef& skip) {
    out.clear();
    out.reserve(max);
    skip = from;
    // FIFO order == completion order: walk forward after `from` if it is still in this FIFO; otherwise it was
    // recycled, which happens oldest first, so the walk restarts at the head (the close_seq filter skips what was
    // handled). In batches so the pool lock is never held for long; between batches the walk continues after the
    // last entry visited in the same way.
    LRef last = from;
    for (;;) {
        BulkLock lk(g_.mu);
        uint32_t cur = g_.tiers[tier].head;
        if (last.idx != kNone) {
            const ChunkHdr& a = g_.chunks[last.idx];
            if (a.generation.load(std::memory_order_relaxed) == last.gen &&
                a.state.load(std::memory_order_relaxed) == ChunkState::Closed && a.tier == tier)
                cur = a.next;
        }
        const uint64_t lo = out.empty() ? after : out.back().close_seq;
        for (int n = 0; n < kListBatch; ++n) {
            if (cur == kNone) return true;
            const ChunkHdr& c = g_.chunks[cur];
            if (c.close_seq > until) return true;  // closed after the range (FIFO order: so is the rest)
            const LRef r{cur, c.generation.load(std::memory_order_relaxed),
                         c.owner_track.load(std::memory_order_relaxed), c.close_seq};
            if (c.close_seq > lo) {
                if (out.size() >= max) return false;
                out.push_back(r);
            } else if (out.empty()) {
                skip = r;  // handled already: the next call may start after it
            }
            last = r;
            cur = c.next;
            if (g_.mu.app_waiting()) break;
        }
    }
}

bool Streamer::tier_start(uint32_t tier, LRef& demo, uint64_t& until) {
    // Barrier (as in take_snapshot): a demotion into this tier holds its mutex from taking its source chunk out of
    // the tier below until every qualifying record is appended here, so a chunk taken before the scan of that tier
    // finished (and therefore not scanned there) has all its records in this tier's demotion chunk or FIFO after
    // it. Acquired without ever parking (R1; application threads only try tier mutexes) and released at once:
    // demotions that start later take chunks the scan of the lower tier has seen.
    polite_lock(g_.tiers[tier].mu);
    g_.tiers[tier].mu.unlock();
    BulkLock lk(g_.mu);
    // Every chunk of the tier's FIFO now has close_seq <= until; chunks closed into it later hold records that
    // were in a lower tier (already scanned) or in its demotion chunk (scanned now) when this round got here.
    until = g_.close_seq;
    const uint32_t c = g_.tiers[tier].demo;
    if (c == kNone) return false;
    demo = {c, g_.chunks[c].generation.load(std::memory_order_relaxed), 0, 0};
    return true;
}

Streamer::LRef Streamer::fifo_start(uint32_t tier, uint64_t after) {
    // Walks back from the newest end to the newest chunk closed at or before `after` (completion order), in
    // batches; between batches the walk continues before the last entry visited if it is still in this FIFO,
    // otherwise that entry was recycled, which happens oldest first, so the walk may as well start at the head.
    LRef last{kNone, 0, 0, 0};
    for (bool first = true;; first = false) {
        BulkLock lk(g_.mu);
        uint32_t cur = g_.tiers[tier].tail;
        if (!first) {
            const ChunkHdr& a = g_.chunks[last.idx];
            if (a.generation.load(std::memory_order_relaxed) != last.gen ||
                a.state.load(std::memory_order_relaxed) != ChunkState::Closed || a.tier != tier)
                return LRef{kNone, 0, 0, 0};
            cur = a.prev;
        }
        for (int n = 0; n < kListBatch; ++n) {
            if (cur == kNone) return LRef{kNone, 0, 0, 0};  // every chunk is newer: start at the head
            const ChunkHdr& c = g_.chunks[cur];
            last = LRef{cur, c.generation.load(std::memory_order_relaxed),
                        c.owner_track.load(std::memory_order_relaxed), c.close_seq};
            if (c.close_seq <= after) return last;
            cur = c.prev;
            if (g_.mu.app_waiting()) break;
        }
    }
}

bool Streamer::demotion_in_flight() {
    // O(1): chunks taken for recycling whose records are still being copied / accounted for. The
    // counter is decremented (release) after the copy, so once it reads 0 (acquire) every record a
    // recycler moved to the next tier before this call is visible to the recovery scan.
    return g_.recycles_in_flight.load(std::memory_order_acquire) != 0;
}

// ---------------------------------------------------------------------------------------
// Live passes
// ---------------------------------------------------------------------------------------
Streamer::Src& Streamer::source(uint64_t src) {
    if (src == cache_src_ && cache_src_ptr_) return *cache_src_ptr_;  // records come in runs per source
    auto ins = srcs_.try_emplace(src);
    cache_src_ = src;
    cache_src_ptr_ = &ins.first->second;
    Src& s = ins.first->second;
    if (ins.second) {
        // First record of a source in this connection. If the thread started after the history
        // snapshot, all of its records belong to the live stream: seq 1 is the baseline, so even
        // its first records are reported if they were lost - also when it has exited meanwhile (its
        // first chunks may have left tier 0 before the walk reached its last one). A source is
        // never seen again once dropped: that happens only after its exit was resolved, i.e. after
        // a complete tier-0 walk that followed the exit, and recovery only emits for kept sources.
        // A thread that was attached before the cut has a seq floor (start()): every record above it
        // gets a close_seq above hist_ck_, so it is streamed or its loss is a gap, like those of a
        // thread started later. Otherwise (started before the cut and already Exited at the floor
        // scan: all its records were committed before the snapshot, so they are in it or its
        // TierCoverage accounts for them) the first record seen sets the cursor.
        if (apply_floor(src, s)) return s;
        TrackInfo ti = lookup_track(g_, src);
        if (ti.known && ti.t_create >= hist_start_ticks_) {
            s.baseline = true;
            s.cursor = kSeqMod;  // seq 0: nothing recorded yet
            s.last_t = ti.t_create;
            s.ck = hist_ck_;
        }
    }
    return s;
}

// Seq floors (DESIGN 1.7 "History on connect"). Runs after the hold that read hist_ck_ and hist_start_ticks_ and
// before the snapshot: a slot Active here and attached before that hold has every record above its floor in its
// writing chunk or in a chunk closed after hist_ck_ (the floor is stored before the closed-list push, DESIGN 1.3),
// and every record up to it committed before the snapshot. A thread attached at or after that hold has
// t_create >= hist_start_ticks_ (seq-0 rule in source()); one Exited here needs no floor. No allocation under the
// pool lock (floor_ is sized first); bounded holds like the other slot scans.
void Streamer::read_floors(uint32_t lim) {
    floor_.assign(lim, Floor{});
    for (uint32_t i = 0; i < lim;) {
        BulkLock lk(g_.mu);
        for (int n = 0; n < kListBatch && i < lim; ++n) {
            const ThreadSlot& t = g_.slots[i];
            if (t.state.load(std::memory_order_relaxed) == SlotState::Active &&
                t.t_create.load(std::memory_order_relaxed) < hist_start_ticks_)
                floor_[i] = Floor{t.ctx.track.load(std::memory_order_relaxed),
                                  t.seq_floor.load(std::memory_order_acquire) & rec::kSeqMask};
            ++i;
            if (g_.mu.app_waiting()) break;
        }
    }
}

bool Streamer::has_floor(uint64_t src) const {
    if (is_fiber_track(src)) return false;
    const uint32_t slot = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
    return slot < floor_.size() && floor_[slot].track == src;
}

bool Streamer::apply_floor(uint64_t src, Src& s) {
    if (!has_floor(src)) return false;
    s.baseline = true;
    s.cursor = kSeqMod + floor_[src & (kMaxThreadsLimit - 1)].seq40;
    // Stands in for the end time of the record at the floor (history_step replaces it when that record is in the
    // snapshot); a Dropped range starting here is clamped to its end (recover).
    s.last_t = hist_start_ticks_;
    s.ck = hist_ck_;
    return true;
}

void Streamer::add_gap(Src& s, uint64_t lo, uint64_t hi, uint64_t t_from, uint64_t t_to) {
    if (!s.gaps.empty() && s.gaps.back().hi == ~0ull) {
        // an open gap (suspected loss) becomes bounded by the record that revealed the jump
        Gap& gp = s.gaps.back();
        if (hi != ~0ull) {
            gp.hi = hi;
            gp.t_to = t_to;
        }
        return;
    }
    Gap gp{};
    gp.lo = lo;
    gp.hi = hi;
    gp.t_from = t_from;
    gp.t_to = t_to;
    gp.ck = s.ck;
    gp.pass = pass_;
    s.gaps.push_back(gp);
    ++gap_count_;
    ++c_.gaps;
}

void Streamer::suspect(uint64_t owner) {
    if (owner == 0) return;
    auto it = srcs_.find(owner);
    if (it == srcs_.end() && has_floor(owner)) {
        // A thread with a seq floor none of whose records was seen yet: without the source, nothing would report
        // the loss if it neither records nor exits again.
        it = srcs_.try_emplace(owner).first;
        cache_src_ptr_ = nullptr;  // (rehash)
        apply_floor(owner, it->second);
    }
    if (it == srcs_.end() || !it->second.baseline) return;
    Src& s = it->second;
    if (!s.gaps.empty() && s.gaps.back().hi == ~0ull) return;  // already suspected
    add_gap(s, s.cursor + 1, ~0ull, s.last_t, 0);
}

// ---------------------------------------------------------------------------------------
// Exited threads (see header)
// ---------------------------------------------------------------------------------------
void Streamer::on_exit_observed(Src& s, bool final_known, uint64_t final_seq40, uint64_t t_exit) {
    if (s.exit != ExitState::None) return;
    s.exit = ExitState::Pending;
    s.final_known = final_known;
    s.final_seq40 = final_seq40;
    s.t_exit = t_exit;
    s.exit_pass = pass_;
    ++pending_exits_;
}

void Streamer::observe_exits() {
    if (!active_) return;
    scan_exits();
}

void Streamer::scan_exits() {
    uint32_t lim = 0;
    {
        BulkLock lk(g_.mu);
        lim = std::min(g_.next_unused, g_.max_threads);
    }
    if (exit_seen_.size() < lim) exit_seen_.resize(lim, 0);
    if (exit_done_.size() < lim) exit_done_.resize(lim, 0);
    exit_cand_.reserve(kListBatch);
    // Threads whose slot was reused since the last scan first (they exited before their slot's current thread).
    scan_graveyard();
    for (uint32_t i = 0; i < lim;) {
        exit_cand_.clear();
        {
            BulkLock lk(g_.mu);
            for (int n = 0; n < kListBatch && i < lim; ++n, ++i) {
                const ThreadSlot& t = g_.slots[i];
                if (t.state.load(std::memory_order_relaxed) != SlotState::Exited) continue;
                const uint64_t track = t.ctx.track.load(std::memory_order_relaxed);
                if (exit_seen_[i] == track) continue;
                exit_seen_[i] = track;
                // Exits before the connection: the thread's records were all in the history snapshot (or discarded
                // before it, which is tier coverage, not stream loss). t_exit is sampled in the hold that marks the
                // slot Exited, so t_exit <= hist_start_ticks_ means that hold preceded the one in start().
                if (t.t_exit <= hist_start_ticks_) continue;
                // t.seq is owner-only state; the owner's last write happened before the slot was marked Exited
                // under the pool lock (by the owner, or by a later holder after the release/acquire exit hand-off,
                // core.cpp drain_exits_locked), and a new owner only attaches under the pool lock (resetting state
                // first).
                exit_cand_.push_back(
                    ExitCand{i, track, t.seq & rec::kSeqMask, t.t_create.load(std::memory_order_relaxed), t.t_exit});
                if (g_.mu.app_waiting()) {
                    ++i;
                    break;
                }
            }
        }
        observe_exit_cands();
    }
}

void Streamer::scan_graveyard() {
    // Burials since the last scan (Global::grave_total counts them; entry n is grave[n % grave_cap] until it is
    // overwritten cap burials later). More than grave_cap burials between two scans lose the oldest ones.
    for (;;) {
        exit_cand_.clear();
        {
            BulkLock lk(g_.mu);
            const uint64_t total = g_.grave_total;
            if (total - grave_seen_ > g_.grave_cap) grave_seen_ = total - g_.grave_cap;
            for (int n = 0; n < kListBatch && grave_seen_ < total; ++n) {
                const GraveEntry& e = g_.grave[grave_seen_ % g_.grave_cap];
                ++grave_seen_;
                if (e.t_exit <= hist_start_ticks_) continue;  // exited before the connection (see below)
                exit_cand_.push_back(ExitCand{static_cast<uint32_t>(e.track & (kMaxThreadsLimit - 1)), e.track,
                                              e.final_seq, e.t_create, e.t_exit});
                if (g_.mu.app_waiting()) break;
            }
            if (exit_cand_.empty() && grave_seen_ >= total) break;
        }
        observe_exit_cands();
    }
}

void Streamer::observe_exit_cands() {
    for (const ExitCand& c : exit_cand_) {
        auto it = srcs_.find(c.track);
        if (it != srcs_.end()) {
            on_exit_observed(it->second, true, c.seq40, c.t_exit);
            continue;
        }
        // Its source was dropped after its exit was resolved (a graveyard entry of an exit the slot scan had
        // observed, or one observed through exit_pending): handled already.
        if (c.slot < exit_done_.size() && exit_done_[c.slot] >= c.track) continue;
        if (c.seq40 == 0) continue;  // recorded nothing
        // Never seen in this connection: its records still in tier 0 come with the next walks, and the exit waits
        // for them like any other.
        on_exit_observed(exit_source(c.track, true, c.t_create), true, c.seq40, c.t_exit);
    }
}

Streamer::Src& Streamer::exit_source(uint64_t track, bool known, uint64_t t_create) {
    Src& s = srcs_[track];
    cache_src_ptr_ = nullptr;  // (rehash)
    // Attached before the cut and Active at the floor scan: the seq floor is its baseline (as in source()).
    if (apply_floor(track, s)) return s;
    // Started after the history snapshot: every record of it belongs to the live stream (seq 0 baseline, as
    // source() does). Otherwise its first records cannot be told from records discarded before the connection:
    // the first record seen sets the cursor (resolve_exits skips the exit of a source without one).
    if (known && t_create >= hist_start_ticks_) {
        s.baseline = true;
        s.cursor = kSeqMod;
        s.last_t = t_create;
        s.ck = hist_ck_;
    }
    return s;
}

Streamer::SrcMap::iterator Streamer::erase_src(SrcMap::iterator it) {
    const uint64_t track = it->first;
    if (!is_fiber_track(track)) {
        const uint32_t slot = static_cast<uint32_t>(track & (kMaxThreadsLimit - 1));
        if (slot >= exit_done_.size()) exit_done_.resize(slot + 1, 0);
        exit_done_[slot] = std::max(exit_done_[slot], track);
        if (slot < floor_.size() && floor_[slot].track == track) floor_[slot] = Floor{};
    }
    cache_src_ptr_ = nullptr;
    return srcs_.erase(it);
}

void Streamer::resolve_exits() {
    for (auto& kv : srcs_) {
        Src& s = kv.second;
        if (s.exit != ExitState::Pending || s.exit_pass >= pass_) continue;
        s.exit = ExitState::Resolved;
        --pending_exits_;
        if (!s.baseline) continue;
        const bool open_gap = !s.gaps.empty() && s.gaps.back().hi == ~0ull;
        if (s.final_known) {
            const uint64_t fin = unwrap_seq(s.cursor, s.final_seq40);
            if (fin > s.cursor) {
                add_gap(s, s.cursor + 1, fin, s.last_t, s.t_exit);  // (bounds an open gap)
            } else if (open_gap) {
                s.gaps.pop_back();  // a recycled chunk had been streamed completely
                --gap_count_;
            }
        } else if (!open_gap) {
            // Slot reused before the exit was observed: recover what the lower tiers still hold.
            add_gap(s, s.cursor + 1, ~0ull, s.last_t, 0);
        }
    }
}

// True if the cursor of `src` (an ended source thread) must be kept: its exit is not resolved yet, or a gap of it
// (such as the one at its end) still waits for recovery - its TrackEnd follows the recovered records.
bool Streamer::exit_pending(uint64_t src, const TrackInfo& now) {
    auto it = srcs_.find(src);
    if (it == srcs_.end()) {
        // A thread track defined before any record of it was streamed (by its OpenZone set at the end of the
        // history) whose thread ended after the cut: its records may still be on their way through tier 0, so its
        // TrackEnd waits for the next complete walk like any other exit.
        if (is_fiber_track(src)) return false;
        const uint64_t t_end = now.known ? now.t_end : ~0ull;
        if (t_end <= hist_start_ticks_) return false;
        const uint32_t slot = static_cast<uint32_t>(src & (kMaxThreadsLimit - 1));
        if (slot < exit_done_.size() && exit_done_[slot] >= src) return false;  // its exit was handled
        on_exit_observed(exit_source(src, now.known, now.t_create), now.known && now.final_known, now.final_seq, t_end);
        return true;
    }
    Src& s = it->second;
    if (s.exit == ExitState::None) {
        // Not observed by the exit scan yet (the exit happened since, or the slot was reused and the graveyard
        // entry not scanned yet), or the exit preceded the connection. The final seq comes from the thread table
        // or the graveyard; only an unknown track (evicted from the graveyard) has none.
        const uint64_t t_end = now.known ? now.t_end : ~0ull;
        if (t_end <= hist_start_ticks_) {
            s.exit = ExitState::Resolved;
            return !s.gaps.empty();
        }
        on_exit_observed(s, now.known && now.final_known, now.final_seq, t_end);
    }
    return s.exit == ExitState::Pending || !s.gaps.empty();
}

uint64_t Streamer::ext_seq(const Src& s, uint64_t seq40) {
    return s.baseline ? unwrap_seq(s.cursor, seq40) : kSeqMod + seq40;
}

void Streamer::on_record(const rec::View& v, uint64_t ck) {
    Src& s = source(v.src);
    const uint64_t seq = ext_seq(s, v.seq);
    if (s.baseline && seq <= s.cursor) return;  // already streamed (or passed)
    if (s.baseline) {
        if (!s.gaps.empty() && s.gaps.back().hi == ~0ull && seq == s.cursor + 1) {
            // suspicion unfounded (the recycled chunk had been fully streamed)
            s.gaps.pop_back();
            --gap_count_;
        } else if (seq > s.cursor + 1) {
            add_gap(s, s.cursor + 1, seq - 1, s.last_t, rec::end_time(v));
        }
    }
    s.baseline = true;
    s.cursor = seq;
    s.last_t = rec::end_time(v);
    s.ck = ck;
    emit(v);
}

void Streamer::process_chunk(const LRef& r, uint64_t ck) {
    ChunkPos& p = pos_[r.idx];
    const uint32_t from = p.gen == r.gen ? p.off : 0;
    ChunkInfo info;
    const uint32_t n = copy_chunk(g_, ChunkRef{r.idx, r.gen}, from, buf_.data(), &info);
    if (n == kNone) {
        // Recycled before (all of) it was streamed: its records may have been demoted.
        suspect(r.owner);
        return;
    }
    p.gen = r.gen;
    p.off = from + n;
    rec::View v;
    for (uint32_t off = 0; off < n;) {
        if (!rec::decode(buf_.data() + off, n - off, info.owner_track, v)) break;
        off += v.size;
        on_record(v, ck);
    }
}

bool Streamer::process_tier0(size_t high_water, uint64_t ck) {
    // Bounded per pass (a FIFO that keeps churning under the walk restarts it at the head): when
    // the budget runs out the pass stops as if the high-water mark was reached, so the writing
    // chunks (newer records of the same sources) are not streamed ahead of unlisted tier-0 chunks.
    const uint64_t budget = 4ull * g_.nchunks + 1024;  // FIFO entries visited
    t0_visits_ = 0;
    for (;;) {
        const bool more = list_tier0_new(fl_, 64);
        if (fl_.empty() && !more) {
            t0_anchor_ = t0_visit_;
            return true;
        }
        for (const LRef& r : fl_) {
            if (enc_.out().size() + enc_.pending_bytes() >= high_water) {
                t0_visit_ = t0_anchor_;  // resume after the last chunk actually processed
                return false;
            }
            process_chunk(r, ck);
            t0_cursor_ = std::max(t0_cursor_, r.close_seq);
            t0_anchor_ = r;
        }
        t0_anchor_ = t0_visit_;  // the rest of the batch was skipped (handled already)
        if (t0_visits_ >= budget) return false;
    }
}

void Streamer::live_pass(size_t high_water) {
    ++pass_;
    ++c_.live_passes;
    const uint64_t ck = t0_cursor_;
    list_writing(wl_);  // before tier 0 (see header)
    if (test_after_listing) test_after_listing(test_after_listing_arg);
    if (process_tier0(high_water, ck)) {
        // Every record of a thread whose exit was observed before this pass has been streamed now, or was
        // recycled out of tier 0 (its exiting thread closed its last chunk before it was marked Exited).
        if (pending_exits_) resolve_exits();
        for (const LRef& r : wl_) {
            if (enc_.out().size() + enc_.pending_bytes() >= high_water) break;
            process_chunk(r, ck);
        }
    }
    enc_.flush();
    if (gap_count_ || rec_.active) {
        // Its own allowance on top of the live output, so neither starves the other. One pass's output stays near
        // 1.5 x high_water: each part checks its limit before every chunk, so each may exceed it by the encoded
        // records of one chunk (plus the definitions they need), and a round that ends adds its Dropped messages
        // (one per gap).
        recover(enc_.out().size() + enc_.pending_bytes() + high_water / 2);
        enc_.flush();
    }
}

// ---------------------------------------------------------------------------------------
// Recovery of records demoted before they were streamed
// ---------------------------------------------------------------------------------------

void Streamer::scan_for_gaps(const LRef& r) {
    const uint64_t key = (static_cast<uint64_t>(r.gen) << 32) | r.idx;
    if (!rec_.seen_chunks.insert(key).second) return;
    ChunkInfo info;
    const uint32_t n = copy_chunk(g_, ChunkRef{r.idx, r.gen}, 0, buf_.data(), &info);
    if (n == kNone) return;  // recycled meanwhile: its records moved on to the next tier (scanned later)
    rec::View v;
    for (uint32_t off = 0; off < n;) {
        if (!rec::decode(buf_.data() + off, n - off, info.owner_track, v)) break;
        off += v.size;
        auto it = srcs_.find(v.src);
        if (it == srcs_.end() || it->second.gaps.empty()) continue;
        const uint64_t seq = unwrap_seq(it->second.cursor, v.seq);
        for (Gap& gp : it->second.gaps) {
            if (gp.pass >= rec_.pass || seq < gp.lo || seq > gp.hi) continue;
            if (!rec_.seen.insert({v.src, seq}).second) break;  // seen in another chunk of this round
            ++gp.found;
            if (seq > gp.max_found) {
                gp.max_found = seq;
                gp.t_max_found = rec::end_time(v);
            }
            ++c_.records_recovered;
            emit(v);
            break;
        }
    }
}

void Streamer::recover(size_t budget) {
    if (!rec_.active) {
        bool any = false;
        uint64_t ck_min = ~0ull;
        for (const auto& kv : srcs_)
            for (const Gap& gp : kv.second.gaps)
                if (gp.pass < pass_) {
                    any = true;
                    ck_min = std::min(ck_min, gp.ck);
                }
        if (!any) return;
        // A recycler copies a chunk's qualifying records outside the pool lock; wait (a few passes at
        // most) until no chunk is mid-demotion so those records are visible to the scan.
        if (demotion_in_flight() && recovery_postponed_ < 50) {
            ++recovery_postponed_;
            return;
        }
        recovery_postponed_ = 0;
        ++c_.recovery_scans;
        for (auto& kv : srcs_)
            for (Gap& gp : kv.second.gaps)
                if (gp.pass < pass_) gp.open_in_round = gp.hi == ~0ull;
        rec_.active = true;
        rec_.pass = pass_;
        rec_.ck = ck_min;
        rec_.tier = 1;
        rec_.demo_done = false;
        rec_.after = ck_min;
        rec_.seen.clear();
        rec_.seen_chunks.clear();
    }

    // Data-flow order (D1, F1, D2, F2, ...): a record moving forward while we scan is seen at least once
    // (duplicates are removed with rec_.seen). This holds across passes too: the gaps' records left tier 0 before
    // the round began (no demotion in flight), records only move to higher tiers, a tier's FIFO is resumed after
    // the last chunk scanned (completion order; a chunk not scanned yet was either listed again or recycled into
    // the next tier), and a lower tier is never scanned again.
    const uint32_t max_chunks = test_recover_max_chunks
                                    ? test_recover_max_chunks
                                    : std::max<uint32_t>(16, (4u << 20) / g_.chunk_size);  // per call
    uint32_t chunks = 0;
    auto exhausted = [&] {
        return chunks > 0 && (chunks >= max_chunks || enc_.out().size() + enc_.pending_bytes() >= budget);
    };
    while (rec_.tier < g_.ntiers) {
        if (!rec_.demo_done) {
            if (exhausted()) return;
            LRef d;
            if (tier_start(rec_.tier, d, rec_.until)) scan_for_gaps(d);
            ++chunks;
            rec_.demo_done = true;
            rec_.after = rec_.ck;
            rec_.from = fifo_start(rec_.tier, rec_.ck);  // (not from the head: skips the chunks older than ck)
        }
        // The tier's FIFO from the oldest chunk closed after ck up to `until`: a bounded range however fast the
        // tier fills meanwhile, so the round always gets through it.
        for (;;) {
            if (exhausted()) return;
            LRef skip;
            const bool end =
                list_fifo_range(rec_.tier, rec_.from, rec_.after, rec_.until, max_chunks - chunks, rl_, skip);
            rec_.from = skip;
            for (const LRef& r : rl_) {
                if (exhausted()) return;
                scan_for_gaps(r);
                ++chunks;
                rec_.from = r;
                rec_.after = r.close_seq;
            }
            if (end) break;
        }
        ++rec_.tier;
        rec_.demo_done = false;
    }
    finish_recovery();
}

void Streamer::finish_recovery() {
    rec_.active = false;
    release(rec_.seen);
    release(rec_.seen_chunks);
    for (auto& kv : srcs_) {
        Src& s = kv.second;
        auto& gaps = s.gaps;
        Gap rest{};
        bool requeue = false;
        for (size_t i = 0; i < gaps.size();) {
            Gap& gp = gaps[i];
            if (gp.pass >= rec_.pass) {
                ++i;
                continue;
            }
            uint64_t lost = 0, t_to = gp.t_to;
            if (gp.open_in_round && gp.hi != ~0ull) {
                // Open when the round began, bounded by a later record meanwhile: the range above what was found
                // may hold records that left tier 0 after the round had scanned the tier they went to. Accounted
                // like an open gap up to max_found; the rest becomes a gap of the next round.
                if (gp.found) {
                    lost = (gp.max_found - gp.lo + 1) - gp.found;
                    t_to = gp.t_max_found;
                }
                const uint64_t lo = gp.found ? gp.max_found + 1 : gp.lo;
                if (lo <= gp.hi) {
                    rest = Gap{};
                    rest.lo = lo;
                    rest.hi = gp.hi;
                    rest.t_from = gp.found ? gp.t_max_found : gp.t_from;
                    rest.t_to = gp.t_to;
                    rest.ck = gp.ck;
                    rest.pass = pass_;
                    requeue = true;  // (at most one per source: only the newest gap can be open)
                }
            } else if (gp.hi == ~0ull) {
                // Open gap (a chunk was recycled, no later record yet): what was recovered bounds it.
                if (gp.found) {
                    lost = (gp.max_found - gp.lo + 1) - gp.found;
                    t_to = gp.t_max_found;
                    if (gp.max_found > s.cursor) {
                        s.cursor = gp.max_found;
                        s.last_t = gp.t_max_found;
                    }
                }
            } else {
                lost = (gp.hi - gp.lo + 1) - std::min(gp.found, gp.hi - gp.lo + 1);
            }
            if (lost) {
                // (t_from may be the stand-in of a seq floor, apply_floor: never after the record that bounds the gap)
                enc_.dropped(kv.first, lost, std::min(gp.t_from, t_to), t_to);
                c_.records_lost += lost;
                ++c_.dropped_messages;
            }
            gaps.erase(gaps.begin() + static_cast<ptrdiff_t>(i));
            --gap_count_;
        }
        if (requeue) {
            // Before an open gap found since (add_gap and suspect expect the open gap last).
            const bool open_last = !gaps.empty() && gaps.back().hi == ~0ull;
            gaps.insert(gaps.end() - (open_last ? 1 : 0), rest);
            ++gap_count_;
        }
    }
}

// ---------------------------------------------------------------------------------------
// Periodic messages
// ---------------------------------------------------------------------------------------
void Streamer::clock_sync() {
    if (!active_) return;
    enc_.clock_sync(clk::take_sample(3));
}

void Streamer::system_info_if_changed() {
    // One atomic load per call; the complete SystemInfo replaces the consumer's earlier one (PROTOCOL 4).
    if (!active_ || app_info().version.load(std::memory_order_acquire) == enc_.system_info_version()) return;
    enc_.system_info(true);
}

void Streamer::open_zones() {
    if (!active_ || history_) return;
    oz_.clear();
    // Tracks whose open-zone stack could not be read consistently (seqlock retries exhausted): their previous set
    // stays in force. Only a successful read that finds no open zone replaces it by an empty set.
    std::unordered_set<uint64_t> present;
    auto read_ctx = [&](const Context& c) {
        const uint64_t track = c.track.load(std::memory_order_relaxed);
        if (c.depth.load(std::memory_order_relaxed) == 0 && !open_sent_.count(track)) return;
        if (!read_open_zones(&c, oz_)) present.insert(track);
    };
    for (uint32_t i = 0; i < g_.max_threads; ++i) {
        const ThreadSlot& s = g_.slots[i];
        if (s.state.load(std::memory_order_relaxed) != SlotState::Active) continue;
        read_ctx(s.ctx);
    }
    for (uint32_t i = 0; i < g_.max_fibers; ++i) {
        if (g_.fiber_state[i].load(std::memory_order_acquire) != FiberAlive) continue;
        read_ctx(g_.fibers[i].ctx);
    }
    auto same = [](const std::vector<OpenZoneInfo>& a, const OpenZoneInfo* b, size_t n) {
        if (a.size() != n) return false;
        for (size_t i = 0; i < n; ++i)
            if (a[i].track != b[i].track || a[i].t_begin != b[i].t_begin || a[i].loc != b[i].loc ||
                a[i].depth != b[i].depth || a[i].level != b[i].level)
                return false;
        return true;
    };
    for (size_t i = 0; i < oz_.size();) {
        size_t j = i + 1;
        while (j < oz_.size() && oz_[j].track == oz_[i].track) ++j;
        const uint64_t track = oz_[i].track;
        present.insert(track);
        auto it = open_sent_.find(track);
        if (it == open_sent_.end() || !same(it->second, &oz_[i], j - i)) {
            // allow_empty: if every entry is below the connection's stream level, the consumer's previous set must
            // still be replaced (by an empty one).
            enc_.open_zones(track, &oz_[i], j - i, it != open_sent_.end());
            open_sent_[track].assign(oz_.begin() + static_cast<ptrdiff_t>(i), oz_.begin() + static_cast<ptrdiff_t>(j));
        }
        i = j;
    }
    // Tracks without open zones now: send an empty set (an Events message without records, PROTOCOL 5.1). The
    // zones' Zone records supersede the OpenZone entries anyway, but a Zone record can be lost (Dropped) or
    // filtered (SetStreamLevel), and the consumer would then show a stale running zone.
    for (auto it = open_sent_.begin(); it != open_sent_.end();) {
        if (!present.count(it->first)) {
            // (Not for a track the encoder already ended and forgot: that would define it again.)
            if (enc_.tracks().count(it->first)) enc_.open_zones(it->first, nullptr, 0, true);
            it = open_sent_.erase(it);
        } else {
            ++it;
        }
    }
}

void Streamer::track_maintenance() {
    if (!active_ || history_) return;
    scan_exits();
    std::vector<uint64_t> tracks;
    tracks.reserve(enc_.tracks().size());
    for (const auto& kv : enc_.tracks()) tracks.push_back(kv.first);
    for (uint64_t t : tracks) {
        TrackInfo now_info = enc_.resolve_track(t);  // (a Busy fiber entry is alive)
        const bool ended = !now_info.known || now_info.ended;
        if (!ended) {
            enc_.refresh_track(t, now_info);  // renamed thread (set_thread_name) or fiber (set_name)
            continue;
        }
        if (!now_info.known && is_fiber_track(t) && fiber_track_slot(t) == kFiberNoSlot &&
            g_.untracked_fibers.load(std::memory_order_relaxed) != 0) {
            // A fiber without a table entry may be alive while unknown: forgotten without TrackEnd (its
            // FiberEnd record sends TrackDef + TrackEnd later), so it never flaps between ended and alive.
            enc_.forget_track(t);
            continue;
        }
        // Defined without its name (unknown or Busy then) but known now: the name first, then the end.
        if (now_info.known && !now_info.busy) enc_.refresh_track(t, now_info);
        // An exited thread's last records may still be on their way (tier 0 not walked yet, or a gap to recover):
        // its TrackEnd follows them.
        if (exit_pending(t, now_info)) continue;
        // Ended, or gone from the thread table / graveyard / fiber table - including tracks that were already
        // unknown when they were defined (a dead fiber whose table slot was reused, a thread evicted from the
        // graveyard). Forgetting them keeps the per-connection maps bounded under thread/fiber churn; a later
        // record of the track defines it again.
        enc_.track_end(t, now_info.known ? now_info.t_end : 0);
        enc_.forget_track(t);
        open_sent_.erase(t);
        auto it = srcs_.find(t);
        if (it != srcs_.end() && it->second.gaps.empty()) erase_src(it);
    }
    // Cursors of source threads that never became a defined track (every record filtered by SetStreamLevel, or
    // recorded on fiber tracks only): dropped once the thread has ended.
    for (auto it = srcs_.begin(); it != srcs_.end();) {
        if (!it->second.gaps.empty() || enc_.tracks().count(it->first)) {
            ++it;
            continue;
        }
        const TrackInfo ti = lookup_track(g_, it->first);
        if ((!ti.known || ti.ended) && !exit_pending(it->first, ti)) {
            it = erase_src(it);
        } else {
            ++it;
        }
    }
}

void Streamer::pong(uint64_t token, uint64_t consumer_ns) {
    const clk::Sample s = clk::take_sample(3);
    Writer w(enc_.out());
    size_t tok = w.begin_message(Msg::Pong);
    w.u64(token);
    w.u64(consumer_ns);
    w.u64(s.ticks);
    w.u64(s.mono_ns);
    w.u64(s.real_ns);
    w.end_message(tok);
}

void Streamer::response(uint32_t request_id, uint8_t status, std::string_view message) {
    Writer w(enc_.out());
    size_t tok = w.begin_message(Msg::Response);
    w.u32(request_id);
    w.u8(status);
    w.str(message, proto::kMaxTextBytes);
    w.end_message(tok);
}

void Streamer::goodbye() {
    if (!history_) system_info_if_changed();  // a set_system_info just before shutdown still arrives
    enc_.flush();
    Writer w(enc_.out());
    size_t tok = w.begin_message(Msg::Goodbye);
    w.end_message(tok);
}

void Streamer::set_min_level(uint8_t level) { enc_.options().min_level = level > 3 ? 3 : level; }

}  // namespace svkt::detail
