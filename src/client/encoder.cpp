#include "encoder.hpp"

#include "platform.hpp"

#include <svkt/version.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace svkt::detail {

using proto::Msg;
using proto::Rec;
using proto::Writer;

namespace {
// Record flags copied from the stored record to the wire (HAS_ARGS / HAS_FLOWS are derived from the
// payload): TRUNCATED, CROSS_CONTEXT and the severity (PROTOCOL 5.1).
constexpr uint16_t kKeptRecordFlags = proto::flags::Truncated | proto::flags::CrossContext | proto::flags::SeverityMask;
}  // namespace

WireEncoder::WireEncoder(Global& g, const EncoderOptions& opts) : g_(g), opts_(opts) { out_.reserve(1u << 20); }

void WireEncoder::reset() {
    strings_.clear();
    string_bytes_ = 0;
    // ids are never reused within a connection; a new connection may restart them
    next_string_ = 1;
    loc_sent_.clear();
    loc_flow_name_.clear();
    tracks_.clear();
    std::vector<SnapFiber>().swap(snap_meta_);
    std::string().swap(snap_names_);
    snapshot_mode_ = false;
    untracked_at_capture_ = 0;
    fiber_meta_.clear();
    fiber_meta_fifo_.clear();
    anon_forgotten_.clear();
    anon_fifo_.clear();
    pending_.clear();
    pending_total_ = 0;
    cache_pending_ = nullptr;
    cache_track_ = 0;
}

size_t WireEncoder::begin_msg(Msg type) {
    Writer w(out_);
    if (opts_.file_stream_prefix) w.u32(opts_.stream_id);
    return w.begin_message(type);
}

void WireEncoder::end_msg(size_t token) {
    Writer w(out_);
    if (!w.end_message(token) && opts_.file_stream_prefix) out_.resize(token - 4);  // drop the prefix too
}

// Every text gets a real StringDef, the empty one too: id 0 means "none" (PROTOCOL 1), so an empty runtime name
// would fall back to the loc's name and an empty arg key would reference an undefined string.
uint32_t WireEncoder::intern(std::string_view s) {
    std::string key(s);
    auto it = strings_.find(key);
    if (it != strings_.end()) return it->second;
    if (strings_.size() >= opts_.intern_max_entries || string_bytes_ + s.size() > opts_.intern_max_bytes) {
        strings_.clear();  // bounded table: forget, re-send later with new ids
        string_bytes_ = 0;
    }
    const uint32_t id = next_string_++;
    if (next_string_ == 0) next_string_ = 1;
    size_t tok = begin_msg(Msg::StringDef);
    Writer w(out_);
    w.u32(id);
    w.str(s, proto::kMaxTextBytes);
    end_msg(tok);
    string_bytes_ += s.size();
    strings_.emplace(std::move(key), id);
    return id;
}

uint32_t WireEncoder::ensure_loc(uint32_t loc) {
    if (loc == 0) return 0;
    if (loc < loc_sent_.size() && loc_sent_[loc]) return loc_sent_[loc] == 1 ? loc : 0;
    if (loc >= loc_sent_.size()) loc_sent_.resize(static_cast<size_t>(loc) + 256, 0);
    LocEntry e;
    if (!get_loc(g_, loc, e)) {
        loc_sent_[loc] = 2;
        return 0;
    }
    // Optional loc fields: 0 = none when empty (as the Python client does); the name is always defined.
    const uint32_t name = intern(e.name ? e.name : "");
    const uint32_t fn = e.function && *e.function ? intern(e.function) : 0;
    const uint32_t file = e.file && *e.file ? intern(e.file) : 0;
    size_t tok = begin_msg(Msg::SourceLocDef);
    Writer w(out_);
    w.u32(loc);
    w.u32(name);
    w.u32(fn);
    w.u32(file);
    w.u32(e.line);
    w.u32(e.color);
    w.u8(e.level);
    end_msg(tok);
    loc_sent_[loc] = 1;
    return loc;
}

// A Flow record has no loc on the wire, only a name (PROTOCOL 5.1): the name of the point's source location, which
// says what the point is ("create", "await", "wake", ... from svkt/coro.hpp; SVKT_FLOW_* locations have none). The
// string id is looked up once per loc and connection; ids are never reused within a connection, so it stays valid
// when the intern table forgets the string.
uint32_t WireEncoder::flow_name(uint32_t loc) {
    if (loc == 0) return 0;
    if (loc < loc_flow_name_.size() && loc_flow_name_[loc]) {
        return loc_flow_name_[loc] == kNoFlowName ? 0 : loc_flow_name_[loc];
    }
    if (loc >= loc_flow_name_.size()) loc_flow_name_.resize(static_cast<size_t>(loc) + 256, 0);
    LocEntry e;
    const uint32_t id = get_loc(g_, loc, e) && e.name && *e.name ? intern(e.name) : 0;
    loc_flow_name_[loc] = id ? id : kNoFlowName;
    return id;
}

void WireEncoder::send_track_def(uint64_t track, const TrackInfo& info) {
    size_t tok = begin_msg(Msg::TrackDef);
    Writer w(out_);
    w.u64(track);
    w.u8(static_cast<uint8_t>(info.kind));
    w.u64(info.os_tid);
    w.u64(info.parent);
    w.u64(info.t_create);
    w.str(info.name, proto::kMaxTextBytes);
    end_msg(tok);
}

// ---------------------------------------------------------------------------------------
// Fiber metadata (DESIGN 1.8)
// ---------------------------------------------------------------------------------------
namespace {
TrackInfo fiber_info(uint64_t track, uint64_t parent, uint64_t t_create, bool ended, uint64_t t_end,
                     std::string_view name) {
    TrackInfo i;
    i.known = true;
    i.kind = fiber_track_kind(track);
    i.parent = parent;
    i.t_create = t_create;
    i.ended = ended;
    i.t_end = ended ? t_end : 0;
    i.name.assign(name.data(), name.size());
    return i;
}
std::string_view fiber_end_name(const rec::View& v) {
    rec::PayloadReader pr(v.payload, v.payload_len);
    rec::Item it;
    std::string_view name;
    while (pr.next(it))
        if (it.tag == rec::TagName) name = it.str;
    return name;
}
// A FiberEnd without a name: a deliberately empty name of a tracked fiber stays empty; a fiber
// that never had a table entry gets the producer fallback name.
std::string fiber_fallback_name(uint64_t track) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "fiber %llu", static_cast<unsigned long long>(fiber_track_id(track)));
    return buf;
}
}  // namespace

void WireEncoder::preload_fibers(const Snapshot& s) {
    snapshot_mode_ = true;
    untracked_at_capture_ = s.untracked_fibers;
    std::vector<SnapFiber> all;
    snap_names_.clear();
    all.reserve(s.fibers_at_start.size() + s.fibers.size() + 1024);
    auto add = [&](uint64_t track, uint64_t parent, uint64_t t_create, uint64_t t_end, bool ended, bool busy,
                   std::string_view name, uint8_t prio) {
        if (!is_fiber_track(track)) return;
        const size_t n = busy ? 0 : std::min<size_t>(name.size(), 255);
        all.push_back(SnapFiber{track, parent, t_create, ended ? t_end : 0, static_cast<uint32_t>(snap_names_.size()),
                                static_cast<uint8_t>(n), static_cast<uint8_t>(ended ? 1 : 0), prio,
                                static_cast<uint8_t>(busy ? 1 : 0)});
        snap_names_.append(name.substr(0, n));
    };
    // Alive at the start of the snapshot but not found later: ended meanwhile, end time unknown.
    for (const FiberMetaRead& m : s.fibers_at_start) add(m.track, m.parent, m.t_create, 0, true, m.busy, m.name, 0);
    for (const FiberMetaRead& m : s.fibers) add(m.track, m.parent, m.t_create, m.t_end, !m.alive, m.busy, m.name, 1);
    for_each_record(s, [&](const rec::View& v) {
        if (v.kind != rec::kRecFiberEnd) return;
        std::string_view name = fiber_end_name(v);
        std::string fb;
        if (name.empty() && fiber_track_slot(v.fiber) == kFiberNoSlot) name = fb = fiber_fallback_name(v.fiber);
        add(v.fiber, v.parent, v.t_create, v.t0, true, false, name, 2);
    });
    // ((track, prio) is unique: one table slot per track, one FiberEnd per fiber; no stable sort buffer needed)
    std::sort(all.begin(), all.end(), [](const SnapFiber& a, const SnapFiber& b) {
        return a.track != b.track ? a.track < b.track : a.prio < b.prio;
    });
    // One entry per track (compacted in place): the highest priority; a Busy (alive, unread) entry takes
    // name / parent / t_create from a lower-priority read of the same track if there is one.
    size_t out = 0;
    for (size_t i = 0; i < all.size();) {
        size_t j = i + 1;
        while (j < all.size() && all[j].track == all[i].track) ++j;
        SnapFiber r = all[j - 1];
        if (r.busy) {
            for (size_t k = j - 1; k-- > i;) {
                if (all[k].busy) continue;
                r.parent = all[k].parent;
                r.t_create = all[k].t_create;
                r.name_off = all[k].name_off;
                r.name_len = all[k].name_len;
                r.busy = 0;
                break;
            }
        }
        all[out++] = r;
        i = j;
    }
    all.resize(out);
    all.shrink_to_fit();
    snap_meta_ = std::move(all);
}

void WireEncoder::end_snapshot_mode() {
    if (!snapshot_mode_) return;
    snapshot_mode_ = false;
    // The newest ended fibers of the history go into the live cache (a late record of one of them is
    // defined with its name), at most its capacity; inserted oldest first (FIFO eviction order).
    std::vector<const SnapFiber*> ended;
    for (const SnapFiber& f : snap_meta_)
        if (f.ended) ended.push_back(&f);
    auto newer = [](const SnapFiber* a, const SnapFiber* b) { return a->t_end > b->t_end; };
    if (ended.size() > kLiveFiberMetaCap) {
        std::nth_element(ended.begin(), ended.begin() + kLiveFiberMetaCap, ended.end(), newer);
        ended.resize(kLiveFiberMetaCap);
    }
    std::sort(ended.begin(), ended.end(), [&](const SnapFiber* a, const SnapFiber* b) { return newer(b, a); });
    for (const SnapFiber* f : ended)
        cache_ended_fiber(f->track, fiber_info(f->track, f->parent, f->t_create, true, f->t_end,
                                               std::string_view(snap_names_).substr(f->name_off, f->name_len)));
    std::vector<SnapFiber>().swap(snap_meta_);
    std::string().swap(snap_names_);
}

void WireEncoder::cache_ended_fiber(uint64_t track, TrackInfo info) {
    auto ins = fiber_meta_.insert_or_assign(track, std::move(info));
    if (!ins.second) return;  // updated in place (keeps its FIFO position)
    fiber_meta_fifo_.push_back(track);
    while (fiber_meta_fifo_.size() > kLiveFiberMetaCap) {
        fiber_meta_.erase(fiber_meta_fifo_.front());
        fiber_meta_fifo_.pop_front();
    }
}

void WireEncoder::remember_anon(uint64_t track) {
    if (!anon_forgotten_.insert(track).second) return;
    anon_fifo_.push_back(track);
    // (the deque may still hold tracks erased from the set by their FiberEnd: bounded by its own size)
    while (anon_fifo_.size() > kLiveFiberMetaCap) {
        anon_forgotten_.erase(anon_fifo_.front());
        anon_fifo_.pop_front();
    }
}

TrackInfo WireEncoder::resolve_track(uint64_t track) {
    if (!is_fiber_track(track)) return lookup_track(g_, track);
    if (snapshot_mode_) {
        auto it = std::lower_bound(snap_meta_.begin(), snap_meta_.end(), track,
                                   [](const SnapFiber& f, uint64_t t) { return f.track < t; });
        if (it != snap_meta_.end() && it->track == track) {
            if (it->busy) {
                TrackInfo now = lookup_track(g_, track);  // alive at the capture: the table may be readable now
                if (now.known && !now.busy && !now.ended) return now;
            }
            TrackInfo info = fiber_info(track, it->parent, it->t_create, it->ended != 0, it->t_end,
                                        std::string_view(snap_names_).substr(it->name_off, it->name_len));
            if (it->busy) {
                info.busy = true;
                info.name = fiber_fallback_name(track);
            }
            return info;
        }
        // Not in the captures and no FiberEnd copied: not alive at the end capture, unless it is an
        // untracked fiber (no slot) and untracked fibers were alive then (conservatively alive). A real
        // slot that no longer holds the track proves the fiber ended.
        TrackInfo info = lookup_track(g_, track);
        if (info.known) return info;
        if (fiber_track_slot(track) != kFiberNoSlot || untracked_at_capture_ == 0) {
            info.ended = true;
            info.t_end = 0;
        }
        return info;
    }
    TrackInfo info = lookup_track(g_, track);
    if (info.known) return info;
    auto it = fiber_meta_.find(track);
    if (it != fiber_meta_.end()) return it->second;
    return info;
}

void WireEncoder::fiber_end(const rec::View& v) {
    const uint64_t track = v.fiber;
    if (!is_fiber_track(track)) return;
    std::string_view name = fiber_end_name(v);
    std::string fb;
    if (name.empty() && fiber_track_slot(track) == kFiberNoSlot) name = fb = fiber_fallback_name(track);
    TrackInfo info = fiber_info(track, v.parent, v.t_create, true, v.t0, name);
    auto it = tracks_.find(track);
    if (it != tracks_.end()) {
        // Defined without metadata (or under another name): define it again (PROTOCOL 4 allows re-sending).
        if (!it->second.known || it->second.name != info.name) send_track_def(track, info);
        it->second = info;
    } else if (!snapshot_mode_ && anon_forgotten_.erase(track)) {
        // Defined anonymous and already ended + forgotten before this record arrived (backlog).
        send_track_def(track, info);
        track_end(track, v.t0);
    }
    if (!snapshot_mode_) cache_ended_fiber(track, std::move(info));
}

void WireEncoder::ensure_track(uint64_t track) {
    if (track == 0 || tracks_.count(track)) return;
    TrackInfo info = resolve_track(track);
    send_track_def(track, info);
    tracks_.emplace(track, std::move(info));
}

void WireEncoder::resend_track_if_renamed(uint64_t track) {
    auto it = tracks_.find(track);
    if (it == tracks_.end()) {
        ensure_track(track);
        return;
    }
    TrackInfo info = resolve_track(track);
    if (info.known && !info.busy && (info.name_version != it->second.name_version || info.name != it->second.name)) {
        send_track_def(track, info);
        it->second = std::move(info);
    }
}

void WireEncoder::refresh_track(uint64_t track, const TrackInfo& now) {
    auto it = tracks_.find(track);
    if (it == tracks_.end()) return;
    if (now.known && !now.busy && (now.name_version != it->second.name_version || now.name != it->second.name)) {
        send_track_def(track, now);
        it->second = now;
    }
}

void WireEncoder::forget_track(uint64_t track) {
    flush_track(track);
    pending_.erase(track);
    auto it = tracks_.find(track);
    if (it != tracks_.end()) {
        // (defined without metadata, or with a fallback name while its entry was Busy)
        if (is_fiber_track(track) && (!it->second.known || it->second.busy)) remember_anon(track);
        tracks_.erase(it);
    }
    cache_pending_ = nullptr;
}

void WireEncoder::hello(uint64_t capabilities) {
    size_t tok = begin_msg(Msg::Hello);
    Writer w(out_);
    w.u16(proto::kVersion);
    w.u32(proto::kMinorRevision);
    w.u64(capabilities | proto::caps::PingPong);
    w.u32(os::process_id());
    w.u64(g_.instance_id);
    w.f64(g_.ns_per_tick);
    w.str(g_.process_name, proto::kMaxTextBytes);
    w.str(g_.host_name, proto::kMaxTextBytes);
    w.str(g_.clock_domain, proto::kMaxTextBytes);
    w.str("svkt-cpp " SVKT_VERSION_STRING);
    end_msg(tok);
    // SystemInfo right after Hello (PROTOCOL 3.1, 4), on every connection and in saves.
    system_info(false);
}

void WireEncoder::system_info(bool even_if_empty) {
    const auto entries = system_info_entries(g_, &system_info_version_);
    if (entries.empty() && !even_if_empty) return;
    size_t tok = begin_msg(Msg::SystemInfo);
    Writer w(out_);
    const size_t n = std::min<size_t>(entries.size(), 0xFFFF);
    w.u16(static_cast<uint16_t>(n));
    for (size_t i = 0; i < n; ++i) {
        w.str(entries[i].first, proto::kMaxTextBytes);
        w.str(entries[i].second, proto::kMaxTextBytes);
    }
    end_msg(tok);
}

void WireEncoder::clock_sync(const clk::Sample& s) {
    size_t tok = begin_msg(Msg::ClockSync);
    Writer w(out_);
    w.u64(s.ticks);
    w.u64(s.mono_ns);
    w.u64(s.real_ns);
    end_msg(tok);
}

void WireEncoder::clock_log(const std::vector<clk::Sample>& samples) {
    for (const auto& s : samples) clock_sync(s);
}

void WireEncoder::history_begin(uint8_t reason) {
    size_t tok = begin_msg(Msg::HistoryBegin);
    Writer(out_).u8(reason);
    end_msg(tok);
}

void WireEncoder::history_end() {
    flush();
    size_t tok = begin_msg(Msg::HistoryEnd);
    end_msg(tok);
}

void WireEncoder::tier_coverage(const CoverageInfo& ci) {
    ensure_track(ci.src);
    size_t tok = begin_msg(Msg::TierCoverage);
    Writer w(out_);
    w.u64(ci.src);
    w.u8(ci.tier);
    w.u8(ci.min_level);
    w.u64(ci.t_first);
    w.u64(ci.t_last);
    w.u64(ci.discarded);
    end_msg(tok);
}

void WireEncoder::dropped(uint64_t source_track, uint64_t count, uint64_t t_from, uint64_t t_to) {
    ensure_track(source_track);
    size_t tok = begin_msg(Msg::Dropped);
    Writer w(out_);
    w.u64(source_track);
    w.u64(count);
    w.u64(t_from);
    w.u64(t_to);
    end_msg(tok);
}

void WireEncoder::track_end(uint64_t track, uint64_t t) {
    size_t tok = begin_msg(Msg::TrackEnd);
    Writer w(out_);
    w.u64(track);
    w.u64(t);
    end_msg(tok);
}

void WireEncoder::encode_record(std::vector<uint8_t>& buf, const rec::View& v) {
    Writer w(buf);
    // Decode payload: last NAME wins; FLOW items; ARG items (keys interned now so the
    // StringDefs precede the Events message that references them).
    uint32_t name_id = 0;
    std::string_view text;
    args_.clear();
    flows_.clear();
    bool malformed = false;
    // A text the wire cuts at kMaxTextBytes (PROTOCOL 1): the recording side bounds strings only by the call's
    // budget, which may exceed it (.args<N>() / .name<N>(), literals), so the cut is flagged here.
    bool cut = false;
    {
        rec::PayloadReader pr(v.payload, v.payload_len);
        rec::Item it;
        std::string_view name;
        bool has_name = false;
        while (pr.next(it)) {
            switch (it.tag) {
                case rec::TagName:
                    name = it.str;
                    has_name = true;
                    break;
                case rec::TagText: text = it.str; break;
                case rec::TagFlow:
                    if (it.phase >= 1 && it.phase <= 3 && flows_.size() < 255) flows_.push_back({it.phase, it.flow_id});
                    break;
                case rec::TagArg:
                    if (args_.size() < 255) {
                        args_.push_back({0, it});
                        if (it.arg_type == static_cast<uint8_t>(proto::ArgType::StrInline) &&
                            it.sval.size() > proto::kMaxTextBytes)
                            cut = true;
                    }
                    break;
                default: break;
            }
        }
        malformed = pr.malformed();
        if (has_name) {
            name_id = intern(name);
            if (name.size() > proto::kMaxTextBytes) cut = true;
        }
        if (text.size() > proto::kMaxTextBytes) cut = true;
        for (auto& a : args_) a.key = intern(a.item.str);
    }
    uint16_t flags = static_cast<uint16_t>(v.flags & kKeptRecordFlags);
    if (malformed || cut) flags |= proto::flags::Truncated;
    const uint32_t loc = ensure_loc(v.loc);

    auto write_flows_args = [&](uint16_t& fl, size_t flags_pos) {
        if (!flows_.empty()) fl |= proto::flags::HasFlows;
        if (!args_.empty()) fl |= proto::flags::HasArgs;
        std::memcpy(buf.data() + flags_pos, &fl, 2);
        if (!flows_.empty()) {
            w.u8(static_cast<uint8_t>(flows_.size()));
            for (auto& f : flows_) {
                w.u8(f.first);
                w.u64(f.second);
            }
        }
        if (!args_.empty()) {
            size_t size_pos = buf.size();
            w.u16(0);
            w.u8(static_cast<uint8_t>(args_.size()));
            for (auto& a : args_) {
                w.u32(a.key);
                w.u8(a.item.arg_type);
                switch (static_cast<proto::ArgType>(a.item.arg_type)) {
                    case proto::ArgType::I64:
                    case proto::ArgType::U64:
                        w.u16(8);
                        w.u64(a.item.u);
                        break;
                    case proto::ArgType::F64:
                        w.u16(8);
                        w.f64(a.item.f);
                        break;
                    case proto::ArgType::Bool:
                        w.u16(1);
                        w.u8(static_cast<uint8_t>(a.item.u ? 1 : 0));
                        break;
                    case proto::ArgType::StrInline: {
                        size_t n = Writer::utf8_truncate_len(a.item.sval, proto::kMaxTextBytes);
                        w.u16(static_cast<uint16_t>(n));
                        w.bytes(a.item.sval.data(), n);
                        break;
                    }
                    default: w.u16(0); break;
                }
            }
            const size_t block = buf.size() - size_pos - 2;
            const uint16_t b16 = static_cast<uint16_t>(block > 0xFFFF ? 0xFFFF : block);
            std::memcpy(buf.data() + size_pos, &b16, 2);
        }
    };

    switch (static_cast<Rec>(v.kind)) {
        case Rec::Zone: {
            size_t tok = w.begin_record(Rec::Zone);
            w.u8(v.level);
            w.u16(v.depth);
            size_t fpos = buf.size();
            w.u16(flags);
            w.u32(loc);
            w.u32(name_id);
            w.u64(v.t0);
            w.u64(v.t1);
            write_flows_args(flags, fpos);
            w.end_record(tok);
            break;
        }
        case Rec::Instant: {
            size_t tok = w.begin_record(Rec::Instant);
            w.u8(v.level);
            size_t fpos = buf.size();
            w.u16(flags);
            w.u32(loc);
            w.u32(name_id);
            w.u64(v.t0);
            write_flows_args(flags, fpos);
            w.end_record(tok);
            break;
        }
        case Rec::Counter: {
            size_t tok = w.begin_record(Rec::Counter);
            w.u8(v.level);
            w.u16(flags);
            w.u32(loc);
            w.u32(name_id);
            w.u64(v.t0);
            w.f64(v.value);
            w.end_record(tok);
            break;
        }
        case Rec::Message: {
            size_t tok = w.begin_record(Rec::Message);
            w.u8(v.level);
            w.u16(flags);
            w.u32(loc);
            w.u32(v.color);
            w.u64(v.t0);
            w.str(text, proto::kMaxTextBytes);
            w.end_record(tok);
            break;
        }
        case Rec::Frame: {
            size_t tok = w.begin_record(Rec::Frame);
            w.u8(v.level);
            w.u16(flags);
            w.u32(loc);
            w.u32(name_id);
            w.u64(v.t0);
            w.end_record(tok);
            break;
        }
        case Rec::Flow: {
            if (name_id == 0) name_id = flow_name(v.loc);
            size_t tok = w.begin_record(Rec::Flow);
            w.u8(v.phase);
            w.u8(v.level);
            w.u16(flags);
            w.u16(v.depth);
            w.u64(v.flow_id);
            w.u32(name_id);
            w.u64(v.t0);
            w.end_record(tok);
            break;
        }
        case Rec::FiberSlice: {
            size_t tok = w.begin_record(Rec::FiberSlice);
            w.u64(v.fiber);
            w.u16(v.depth);
            w.u64(v.t0);
            w.u64(v.t1);
            w.end_record(tok);
            break;
        }
        default: break;
    }
}

namespace {
template <class T>
inline uint8_t* put(uint8_t* d, T v) {
    std::memcpy(d, &v, sizeof v);
    return d + sizeof v;
}
inline bool has_payload(const rec::View& v) { return v.payload_len > 0 && v.payload[0] != rec::TagEnd; }
}  // namespace

// Fixed-layout records without payload (the common case: static zones, counters, frames, flows,
// fiber slices) are written with plain stores instead of the generic per-field path.
// Returns the record size, or 0 if the generic path is needed.
size_t WireEncoder::encode_fast(uint8_t* d0, const rec::View& v) {
    if (has_payload(v)) return 0;
    const uint16_t flags = static_cast<uint16_t>(v.flags & kKeptRecordFlags);
    uint8_t* d = d0 + 3;  // kind + u16 body size patched below
    switch (static_cast<Rec>(v.kind)) {
        case Rec::Zone:
            d = put<uint8_t>(d, v.level);
            d = put<uint16_t>(d, v.depth);
            d = put<uint16_t>(d, flags);
            d = put<uint32_t>(d, ensure_loc(v.loc));
            d = put<uint32_t>(d, 0);
            d = put<uint64_t>(d, v.t0);
            d = put<uint64_t>(d, v.t1);
            break;
        case Rec::Instant:
        case Rec::Frame:
            d = put<uint8_t>(d, v.level);
            d = put<uint16_t>(d, flags);
            d = put<uint32_t>(d, ensure_loc(v.loc));
            d = put<uint32_t>(d, 0);
            d = put<uint64_t>(d, v.t0);
            break;
        case Rec::Counter:
            d = put<uint8_t>(d, v.level);
            d = put<uint16_t>(d, flags);
            d = put<uint32_t>(d, ensure_loc(v.loc));
            d = put<uint32_t>(d, 0);
            d = put<uint64_t>(d, v.t0);
            d = put<double>(d, v.value);
            break;
        case Rec::Flow:
            d = put<uint8_t>(d, v.phase);
            d = put<uint8_t>(d, v.level);
            d = put<uint16_t>(d, flags);
            d = put<uint16_t>(d, v.depth);
            d = put<uint64_t>(d, v.flow_id);
            d = put<uint32_t>(d, flow_name(v.loc));
            d = put<uint64_t>(d, v.t0);
            break;
        case Rec::FiberSlice:
            d = put<uint64_t>(d, v.fiber);
            d = put<uint16_t>(d, v.depth);
            d = put<uint64_t>(d, v.t0);
            d = put<uint64_t>(d, v.t1);
            break;
        default: return 0;  // messages (text) and unknown kinds: generic path
    }
    const size_t n = static_cast<size_t>(d - d0);
    d0[0] = v.kind;
    const uint16_t body = static_cast<uint16_t>(n - 3);
    std::memcpy(d0 + 1, &body, 2);
    return n;
}

bool WireEncoder::add(const rec::View& v) {
    if (v.kind == rec::kRecFiberEnd) [[unlikely]] {  // metadata: never encoded, counted or level-filtered
        fiber_end(v);
        return false;
    }
    if (v.level < opts_.min_level) return false;
    if (rec::body_size(v.kind) == 0) return false;
    // Records arrive in runs of the same track: cache its pending batch (unordered_map nodes are
    // stable; the cache is dropped whenever entries are erased).
    if (v.track != cache_track_ || !cache_pending_) {
        ensure_track(v.track);
        cache_pending_ = &pending_[v.track];
        cache_track_ = v.track;
    }
    if (v.kind == static_cast<uint8_t>(Rec::FiberSlice)) ensure_track(v.fiber);
    uint8_t fast[64];
    const uint8_t* rec_bytes;
    size_t rec_len = encode_fast(fast, v);
    if (rec_len) {
        rec_bytes = fast;
    } else {
        tmp_.clear();
        encode_record(tmp_, v);
        if (tmp_.empty()) return false;
        rec_bytes = tmp_.data();
        rec_len = tmp_.size();
    }
    Pending* p = cache_pending_;
    if (!p->bytes.empty() && p->bytes.size() + rec_len > opts_.events_split) flush_track(v.track);
    p->bytes.insert(p->bytes.end(), rec_bytes, rec_bytes + rec_len);
    pending_total_ += rec_len;
    ++records_;
    if (pending_total_ > opts_.max_pending) flush();
    return true;
}

void WireEncoder::flush_track(uint64_t track) {
    auto it = pending_.find(track);
    if (it == pending_.end() || it->second.bytes.empty()) return;
    size_t tok = begin_msg(Msg::Events);
    Writer w(out_);
    w.u64(track);
    w.bytes(it->second.bytes.data(), it->second.bytes.size());
    end_msg(tok);
    pending_total_ -= it->second.bytes.size();
    it->second.bytes.clear();
}

void WireEncoder::flush() {
    for (auto& kv : pending_) {
        if (kv.second.bytes.empty()) continue;
        size_t tok = begin_msg(Msg::Events);
        Writer w(out_);
        w.u64(kv.first);
        w.bytes(kv.second.bytes.data(), kv.second.bytes.size());
        end_msg(tok);
        kv.second.bytes.clear();
    }
    pending_total_ = 0;
}

void WireEncoder::open_zones(uint64_t track, const OpenZoneInfo* e, size_t n, bool allow_empty) {
    if (n == 0 && !allow_empty) return;
    ensure_track(track);
    flush_track(track);
    tmp_.clear();
    Writer w(tmp_);
    for (size_t i = 0; i < n; ++i) {
        if (e[i].level < opts_.min_level) continue;
        const uint32_t loc = ensure_loc(e[i].loc);
        size_t tok = w.begin_record(Rec::OpenZone);
        w.u8(e[i].level);
        w.u16(e[i].depth);
        w.u32(loc);
        w.u32(0);
        w.u64(e[i].t_begin);
        w.end_record(tok);
    }
    // An Events message without records is an empty OpenZone set (PROTOCOL 5.1): sent only when the caller asks,
    // i.e. when a previously sent set must be replaced by "nothing open" (or everything is below the stream level).
    if (tmp_.empty() && !allow_empty) return;
    size_t tok = begin_msg(Msg::Events);
    Writer o(out_);
    o.u64(track);
    o.bytes(tmp_.data(), tmp_.size());
    end_msg(tok);
}

}  // namespace svkt::detail
