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
    {
        BulkLock lk(g_.mu);
        hist_ck_ = g_.close_seq;
        // The newest tier-0 chunk at this point is where the live passes continue (list_tier0_new); without
        // this anchor the first passes would walk the whole tier-0 FIFO under the pool lock to skip the chunks
        // the snapshot covers - on every pass while no new chunk closes.
        const uint32_t tail = g_.tiers[0].tail;
        if (tail != kNone)
            t0_anchor_ = LRef{tail, g_.chunks[tail].generation.load(std::memory_order_relaxed),
                              g_.chunks[tail].owner_track, g_.chunks[tail].close_seq};
        t0_visit_ = t0_anchor_;
    }
    hist_start_ticks_ = now();
    t0_cursor_ = hist_ck_;
    take_snapshot(snap_);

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
            if (!s.baseline || seq > s.cursor) {
                s.cursor = seq;
                s.last_t = rec::end_time(v);
            }
            s.baseline = true;
            s.ck = hist_ck_;
            ++c_.history_records;
            emit(v);
        }
        std::vector<uint8_t>().swap(c.bytes);  // release history memory progressively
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
    std::vector<std::pair<uint64_t, uint64_t>> ended;
    for (const auto& kv : enc_.tracks())
        if (kv.second.ended) ended.push_back({kv.first, kv.second.t_end});
    for (const auto& e : ended) {
        enc_.track_end(e.first, e.second);
        enc_.forget_track(e.first);
    }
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
            const ThreadSlot& s = g_.slots[i];
            const uint32_t c = s.chunk;
            if (c == kNone) continue;
            out.push_back({c, g_.chunks[c].generation.load(std::memory_order_relaxed), g_.chunks[c].owner_track, 0});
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
        if (a.generation.load(std::memory_order_relaxed) == t0_visit_.gen && a.state == ChunkState::Closed &&
            a.tier == 0)
            cur = a.next;
    }
    for (int n = 0; n < kListBatch && cur != kNone && out.size() < max; ++n) {
        const ChunkHdr& c = g_.chunks[cur];
        const uint32_t gen = c.generation.load(std::memory_order_relaxed);
        if (c.close_seq > t0_cursor_) out.push_back({cur, gen, c.owner_track, c.close_seq});
        t0_visit_ = LRef{cur, gen, c.owner_track, c.close_seq};
        ++t0_visits_;
        cur = c.next;
        if (g_.mu.app_waiting()) break;
    }
    return cur != kNone;  // more entries may follow
}

void Streamer::list_fifo_after(uint32_t tier, uint64_t after, std::vector<LRef>& out) {
    out.clear();
    out.reserve(g_.nchunks);
    // FIFO order == completion order: walk back from the newest end, in batches so the pool lock is never held
    // for long. Between batches the walk continues before the last listed chunk if it is still in this FIFO;
    // otherwise it was recycled, which happens oldest first, so everything older is gone as well.
    bool first = true;
    for (;;) {
        bool done = false;
        BulkLock lk(g_.mu);
        uint32_t cur = kNone;
        if (first) {
            cur = g_.tiers[tier].tail;
            first = false;
        } else {
            const LRef& last = out.back();
            const ChunkHdr& lc = g_.chunks[last.idx];
            if (lc.generation.load(std::memory_order_relaxed) == last.gen && lc.state == ChunkState::Closed &&
                lc.tier == tier)
                cur = lc.prev;
        }
        for (int n = 0; n < kListBatch && cur != kNone && out.size() < g_.nchunks; ++n) {
            const ChunkHdr& c = g_.chunks[cur];
            if (c.close_seq <= after) {
                done = true;
                break;
            }
            out.push_back({cur, c.generation.load(std::memory_order_relaxed), c.owner_track, c.close_seq});
            cur = c.prev;
            if (g_.mu.app_waiting()) break;
        }
        if (done || cur == kNone || out.empty() || out.size() >= g_.nchunks) break;
    }
    std::reverse(out.begin(), out.end());
}

bool Streamer::demo_ref(uint32_t tier, LRef& out) {
    BulkLock lk(g_.mu);
    const uint32_t c = g_.tiers[tier].demo;
    if (c == kNone) return false;
    out = {c, g_.chunks[c].generation.load(std::memory_order_relaxed), 0, 0};
    return true;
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
        // its first records are reported if they were lost. Otherwise (its retained records were
        // all discarded before we connected, or it is an ended thread seen again) the first
        // record seen sets the cursor.
        TrackInfo ti = lookup_track(g_, src);
        if (ti.known && !ti.ended && ti.t_create >= hist_start_ticks_) {
            s.baseline = true;
            s.cursor = kSeqMod;  // seq 0: nothing recorded yet
            s.last_t = ti.t_create;
            s.ck = hist_ck_;
        }
    }
    return s;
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
    if (it == srcs_.end() || !it->second.baseline) return;
    Src& s = it->second;
    if (!s.gaps.empty() && s.gaps.back().hi == ~0ull) return;  // already suspected
    add_gap(s, s.cursor + 1, ~0ull, s.last_t, 0);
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
    if (process_tier0(high_water, ck)) {
        for (const LRef& r : wl_) {
            if (enc_.out().size() + enc_.pending_bytes() >= high_water) break;
            process_chunk(r, ck);
        }
    }
    enc_.flush();
    if (gap_count_) {
        recover();
        enc_.flush();
    }
}

// ---------------------------------------------------------------------------------------
// Recovery of records demoted before they were streamed
// ---------------------------------------------------------------------------------------

void Streamer::scan_for_gaps(const LRef& r, std::unordered_set<uint64_t>& seen_chunks,
                             std::unordered_set<SeenKey, SeenKeyHash>& seen) {
    const uint64_t key = (static_cast<uint64_t>(r.gen) << 32) | r.idx;
    if (!seen_chunks.insert(key).second) return;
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
            if (gp.pass >= pass_ || seq < gp.lo || seq > gp.hi) continue;
            if (!seen.insert({v.src, seq}).second) break;  // seen in another chunk of this scan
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

void Streamer::recover() {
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

    std::unordered_set<SeenKey, SeenKeyHash> seen;
    std::unordered_set<uint64_t> seen_chunks;
    // Data-flow order (D1, F1, D2, F2, ...): a record moving forward while we scan is seen at
    // least once (duplicates are removed with `seen`).
    for (uint32_t k = 1; k < g_.ntiers; ++k) {
        LRef d;
        if (demo_ref(k, d)) scan_for_gaps(d, seen_chunks, seen);
        list_fifo_after(k, ck_min, rl_);
        for (const LRef& r : rl_) scan_for_gaps(r, seen_chunks, seen);
    }

    for (auto& kv : srcs_) {
        Src& s = kv.second;
        auto& gaps = s.gaps;
        for (size_t i = 0; i < gaps.size();) {
            Gap& gp = gaps[i];
            if (gp.pass >= pass_) {
                ++i;
                continue;
            }
            uint64_t lost = 0, t_to = gp.t_to;
            if (gp.hi == ~0ull) {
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
                enc_.dropped(kv.first, lost, gp.t_from, t_to);
                c_.records_lost += lost;
                ++c_.dropped_messages;
            }
            gaps.erase(gaps.begin() + static_cast<ptrdiff_t>(i));
            --gap_count_;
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

void Streamer::open_zones() {
    if (!active_ || history_) return;
    oz_.clear();
    for (uint32_t i = 0; i < g_.max_threads; ++i) {
        const ThreadSlot& s = g_.slots[i];
        if (s.state.load(std::memory_order_relaxed) != SlotState::Active) continue;
        if (s.ctx.depth.load(std::memory_order_relaxed) == 0 && !open_sent_.count(s.ctx.track.load(std::memory_order_relaxed)))
            continue;
        read_open_zones(&s.ctx, oz_);
    }
    for (uint32_t i = 0; i < g_.max_fibers; ++i) {
        const FiberEntry& e = g_.fibers[i];
        if (e.state.load(std::memory_order_acquire) != FiberAlive) continue;
        if (e.ctx.depth.load(std::memory_order_relaxed) == 0 && !open_sent_.count(e.ctx.track.load(std::memory_order_relaxed)))
            continue;
        read_open_zones(&e.ctx, oz_);
    }
    auto same = [](const std::vector<OpenZoneInfo>& a, const OpenZoneInfo* b, size_t n) {
        if (a.size() != n) return false;
        for (size_t i = 0; i < n; ++i)
            if (a[i].track != b[i].track || a[i].t_begin != b[i].t_begin || a[i].loc != b[i].loc ||
                a[i].depth != b[i].depth || a[i].level != b[i].level)
                return false;
        return true;
    };
    std::unordered_set<uint64_t> present;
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
    std::vector<uint64_t> tracks;
    tracks.reserve(enc_.tracks().size());
    for (const auto& kv : enc_.tracks()) tracks.push_back(kv.first);
    for (uint64_t t : tracks) {
        TrackInfo now_info = lookup_track(g_, t);
        const bool ended = !now_info.known || now_info.ended;
        if (!ended) {
            enc_.refresh_track(t, now_info);  // renamed thread (set_thread_name) or fiber (set_name)
            continue;
        }
        // Ended, or gone from the thread table / graveyard / fiber table - including tracks that were already
        // unknown when they were defined (a dead fiber whose table slot was reused, a thread evicted from the
        // graveyard). Forgetting them keeps the per-connection maps bounded under thread/fiber churn; a later
        // record of the track defines it again.
        enc_.track_end(t, now_info.known ? now_info.t_end : 0);
        enc_.forget_track(t);
        open_sent_.erase(t);
        auto it = srcs_.find(t);
        if (it != srcs_.end() && it->second.gaps.empty()) {
            srcs_.erase(it);
            cache_src_ptr_ = nullptr;
        }
    }
    // Cursors of source threads that never became a defined track (every record filtered by SetStreamLevel, or
    // recorded on fiber tracks only): dropped once the thread has ended.
    for (auto it = srcs_.begin(); it != srcs_.end();) {
        if (!it->second.gaps.empty() || enc_.tracks().count(it->first)) {
            ++it;
            continue;
        }
        const TrackInfo ti = lookup_track(g_, it->first);
        if (!ti.known || ti.ended) {
            it = srcs_.erase(it);
            cache_src_ptr_ = nullptr;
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
    enc_.flush();
    Writer w(enc_.out());
    size_t tok = w.begin_message(Msg::Goodbye);
    w.end_message(tok);
}

void Streamer::set_min_level(uint8_t level) { enc_.options().min_level = level > 3 ? 3 : level; }

}  // namespace svkt::detail
