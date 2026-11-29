// TraceModel ingestion: per-session decoding of wire messages into the model.
#include "model_internal.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <iterator>

namespace svkt::reader {

namespace {
uint8_t clamp_level(uint8_t l) { return l > proto::kLevelCritical ? proto::kLevelCritical : l; }
}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Session helpers
// ---------------------------------------------------------------------------------------------------------------
Stream& TraceModel::Session::S() { return m.stream_mut(ensure_stream()); }

uint32_t TraceModel::Session::ensure_stream() {
    if (stream == kNone) {
        // Data before any Hello: keep it in an anonymous stream rather than dropping it.
        stream = m.new_stream();
        Stream& s = m.stream_mut(stream);
        s.sources.push_back(m.sources_info_[src.id].name);
        m.sources_info_[src.id].streams.push_back(stream);
        if (in_history) ++s.in_history_;
    }
    return stream;
}

uint32_t TraceModel::Session::gstr(uint32_t pid) {
    if (pid == 0) return 0;
    uint32_t g = str_ids.lookup(pid);
    if (g != kNone) return g;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "<str %u>", pid);
    g = m.strings_.add_placeholder(buf);
    str_ids.store(pid, g);
    str_placeholders[pid] = g;
    return g;
}

uint32_t TraceModel::Session::gloc(uint32_t pid) {
    if (pid == 0) return 0;
    uint32_t g = loc_ids.lookup(pid);
    if (g != kNone) return g;
    LocInfo li;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "<loc %u>", pid);
    li.name = m.strings_.add_placeholder(buf);
    li.defined = false;
    g = static_cast<uint32_t>(m.locs_.size());
    m.locs_.push_back(li);  // placeholders are never interned
    loc_ids.store(pid, g);
    loc_placeholders[pid] = g;
    return g;
}

Track& TraceModel::Session::track(uint64_t track_id, int kind_hint) {
    if (last_track != kNone && last_track_id == track_id) {
        Track& t = m.track_mut(last_track);
        m.touch(t);
        return t;
    }
    last_track = m.get_track(ensure_stream(), track_id, kind_hint);
    last_track_id = track_id;
    return m.track_mut(last_track);
}

uint32_t TraceModel::Session::encode_payload(const FlowsView& flows, const ArgsView& args, bool& truncated,
                                             bool survives) {
    scratch.clear();
    proto::Writer w(scratch);
    size_t nf = std::min<size_t>(flows.count(), 255);
    w.u8(static_cast<uint8_t>(nf));
    for (size_t i = 0; i < nf; ++i) {
        FlowPoint f = flows[i];
        w.u8(f.phase);
        w.u64(f.flow_id);
    }
    size_t count_pos = scratch.size();
    w.u8(0);
    unsigned na = 0;
    bool ok = args.for_each([&](const ArgValue& a) {
        if (na >= 255) return;
        w.u32(gstr(a.key_str));
        w.u8(a.type);
        switch (static_cast<proto::ArgType>(a.type)) {
            case proto::ArgType::I64: w.i64(a.i); break;
            case proto::ArgType::U64: w.u64(a.u); break;
            case proto::ArgType::F64: w.f64(a.f); break;
            case proto::ArgType::Bool: w.u8(a.u ? 1 : 0); break;
            case proto::ArgType::StrInline: w.str(a.s, proto::kMaxTextBytes); break;
            case proto::ArgType::StrId: w.u32(gstr(static_cast<uint32_t>(a.u))); break;
        }
        ++na;
    });
    if (!ok) truncated = true;
    scratch[count_pos] = static_cast<uint8_t>(na);
    if (nf == 0 && na == 0) return 0;
    uint32_t ref = m.alloc_payload(S(), scratch.data(), scratch.size(), survives);
    if (!ref) truncated = true;
    return ref;
}

void TraceModel::Session::begin_history() {
    if (in_history) return;
    in_history = true;
    new_epoch();  // the retained data may repeat what an earlier session of this producer delivered
    if (stream != kNone) ++m.stream_mut(stream).in_history_;
}

namespace {
// Newest local time known to be covered by a stream's data / clock log (its latest ClockSync or data time).
int64_t stream_now_local(const Stream& s) {
    int64_t t = s.last_ns();
    if (!s.clock.empty()) {
        const uint64_t mono = s.clock.back().monotonic_ns;
        t = std::max<int64_t>(t, mono > uint64_t(kTimeMax) ? kTimeMax : int64_t(mono));
    }
    return t;
}
}  // namespace

void TraceModel::Session::end_history() {
    if (!in_history) return;
    in_history = false;
    if (stream != kNone) {
        Stream& s = m.stream_mut(stream);
        if (s.in_history_ > 0) --s.in_history_;
        s.history_complete = true;
        s.dirty_ = true;
        // From here on a live connection (or a manual feed of one) streams everything the producer records
        // (losses arrive as Dropped). Files are snapshots: nothing follows their history.
        if (src.kind != SourceKind::File && live_span < 0) {
            if (s.live_spans_.size() >= 1024) s.live_spans_.erase(s.live_spans_.begin());  // bounded
            s.live_spans_.emplace_back(stream_now_local(s), kTimeMax);
            live_span = static_cast<int64_t>(s.live_spans_.size()) - 1;
        }
    }
}

void TraceModel::Session::close_live_span() {
    if (live_span < 0 || stream == kNone) return;
    Stream& s = m.stream_mut(stream);
    if (size_t(live_span) < s.live_spans_.size() && s.live_spans_[size_t(live_span)].second == kTimeMax)
        s.live_spans_[size_t(live_span)].second = std::max(s.live_spans_[size_t(live_span)].first, stream_now_local(s));
    live_span = -1;
}

// ---------------------------------------------------------------------------------------------------------------
// Message handlers
// ---------------------------------------------------------------------------------------------------------------
void TraceModel::Session::on_hello(const HelloMsg& h) {
    discard_until_hello = false;
    new_epoch();
    uint32_t target = kNone;
    if (h.instance_id != 0) {
        auto it = m.stream_by_instance_.find(h.instance_id);
        if (it != m.stream_by_instance_.end()) target = it->second;
    }
    if (stream != kNone && target == stream) {
        // Re-sent Hello on the same session: refresh info only.
    } else if (stream != kNone && m.stream_mut(stream).info.instance_id == 0 && !m.stream_mut(stream).have_hello &&
               target == kNone) {
        // Anonymous stream created by data before the Hello: adopt it.
        target = stream;
    } else if (target == kNone) {
        if (m.sources_info_[src.id].streams.size() >= kMaxStreamsPerSource) {
            // Hostile or corrupt source: keep the current stream (its info, its instance mapping) and drop what
            // belongs to the refused instance (process_message) instead of relabelling the current stream's data.
            discard_until_hello = true;
            if (stream != kNone) ++m.stream_mut(stream).malformed_;
            if (!src.stream_cap_logged) {
                src.stream_cap_logged = true;
                m.log(m.sources_info_[src.id].name + ": more than " + std::to_string(kMaxStreamsPerSource) +
                      " streams; the data of further instances is ignored");
            }
            return;
        }
        target = m.new_stream();
    }
    if (stream != target) {
        if (stream != kNone && in_history) --m.stream_mut(stream).in_history_;
        stream = target;
        if (in_history) ++m.stream_mut(stream).in_history_;
        last_track = kNone;
        Stream& s = m.stream_mut(stream);
        std::string desc = m.sources_info_[src.id].name;
        if (std::find(s.sources.begin(), s.sources.end(), desc) == s.sources.end()) s.sources.push_back(desc);
        auto& ss = m.sources_info_[src.id].streams;
        if (std::find(ss.begin(), ss.end(), stream) == ss.end()) ss.push_back(stream);
    }
    Stream& s = m.stream_mut(stream);
    s.info.protocol_version = h.protocol_version;
    s.info.minor_revision = h.minor_revision;
    s.info.capabilities = h.capabilities;
    s.info.pid = h.pid;
    s.info.instance_id = h.instance_id;
    s.info.ns_per_tick = h.ns_per_tick;
    s.info.process_name = std::string(h.process_name);
    s.info.host_name = std::string(h.host_name);
    s.info.clock_domain_id = std::string(h.clock_domain_id);
    s.info.client_library = std::string(h.client_library);
    if (!s.have_hello) s.clock.set_ns_per_tick(h.ns_per_tick);
    s.have_hello = true;
    if (h.instance_id != 0) m.stream_by_instance_[h.instance_id] = stream;
    if (src.kind == SourceKind::Live) s.live = true;
}

void TraceModel::Session::on_system_info(const SystemInfoMsg& msg) {
    if (stream == kNone) return;  // belongs to a Hello (PROTOCOL 3.1): none seen on this session yet
    // Replaces an earlier SystemInfo; a repeated key keeps its first position and takes its last value.
    std::vector<std::pair<std::string, std::string>> sys;
    for (const auto& [k, v] : msg.entries) {
        auto it = std::find_if(sys.begin(), sys.end(), [&](const auto& e) { return e.first == k; });
        if (it != sys.end()) it->second = std::string(v);
        else if (sys.size() < StreamInfo::kMaxSystemInfo) sys.emplace_back(std::string(k), std::string(v));
    }
    m.stream_mut(stream).info.system = std::move(sys);
}

void TraceModel::Session::on_clock_sync(const ClockSyncMsg& c) {
    S().clock.add(ClockSample{c.ticks, c.monotonic_ns, c.realtime_ns});
}

void TraceModel::Session::on_string_def(uint32_t id, std::string_view text) {
    if (id == 0) return;
    auto ph = str_placeholders.find(id);
    if (ph != str_placeholders.end()) {
        // Resolve the placeholder in place so already stored records show the real text.
        m.strings_.redefine(ph->second, text);
        str_placeholders.erase(ph);
        return;
    }
    // Defined as empty text: a string of its own (global id 0 means "no name", e.g. a zone named by its location).
    str_ids.store(id, text.empty() ? m.strings_.defined_empty() : m.strings_.intern(text));
}

void TraceModel::Session::on_source_loc_def(const SourceLocDefMsg& d) {
    if (d.id == 0) return;
    LocInfo li;
    li.name = gstr(d.name_str);
    li.function = gstr(d.function_str);
    li.file = gstr(d.file_str);
    li.line = d.line;
    li.color = d.color & 0xFFFFFF;
    li.level = clamp_level(d.level);
    li.defined = true;
    auto ph = loc_placeholders.find(d.id);
    if (ph != loc_placeholders.end()) {
        m.locs_[ph->second] = li;  // fill the placeholder in place
        loc_placeholders.erase(ph);
        return;
    }
    loc_ids.store(d.id, m.intern_loc(li));
}

void TraceModel::Session::on_track_def(const TrackDefMsg& d) {
    Track& t = track(d.track_id, d.track_kind);
    t.kind = d.track_kind <= static_cast<uint8_t>(proto::TrackKind::Async) ? static_cast<proto::TrackKind>(d.track_kind)
                                                                           : proto::TrackKind::Custom;
    t.os_thread_id = d.os_thread_id;
    t.parent_track = d.parent_track;
    if (d.t_create) t.t_create = ns(d.t_create);
    if (!d.name.empty()) t.name = std::string(d.name);
    t.defined = true;
}

void TraceModel::Session::on_events_begin(uint64_t) {
    open_set_active = false;
    open_set_last_depth = -1;
}

void TraceModel::Session::on_zone(uint64_t track_id, const ZoneRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    Zone z;
    z.begin = ns(r.t_begin);
    z.end = ns(r.t_end);
    if (z.end < z.begin) z.end = z.begin;  // malformed: keep as zero-length
    z.name = gstr(r.name_id);
    z.loc = gloc(r.loc_id);
    z.level = clamp_level(r.level);
    z.flags = static_cast<uint8_t>((r.flags & (zflags::Truncated | zflags::CrossContext)) |
                                   zflags::severity_bits(r.severity));
    z.depth = r.depth;
    if (!r.flows.empty() || !r.args.empty()) {
        bool trunc = false;
        z.payload = encode_payload(r.flows, r.args, trunc, z.level >= m.opt_.evict_level_threshold);
        if (!r.flows.empty()) z.flags |= zflags::HasFlows;
        if (!r.args.empty()) z.flags |= zflags::HasArgs;
        if (trunc) z.flags |= zflags::Truncated;
    }
    // A completed zone supersedes the provisional open zone with the same (depth, t_begin). open_ holds one OpenZone
    // set, sorted by strictly increasing depth (on_open_zone): binary search, as a set can hold up to 65535 entries
    // and every Zone record of the track looks here.
    if (!t.open_.empty()) {
        auto it = std::lower_bound(t.open_.begin(), t.open_.end(), r.depth,
                                   [](const Zone& o, uint16_t d) { return o.depth < d; });
        const auto i = it - t.open_.begin();
        if (it != t.open_.end() && it->depth == r.depth && t.open_raw_[size_t(i)] == r.t_begin) {
            t.open_.erase(it);
            t.open_raw_.erase(t.open_raw_.begin() + i);
        }
    }
    for (size_t i = 0; i < r.flows.count(); ++i) {
        FlowPoint f = r.flows[i];
        FlowPointData fp;
        fp.flow_id = f.flow_id;
        fp.t = z.begin;
        fp.track = t.index;
        fp.phase = f.phase;
        fp.depth = r.depth;
        fp.bound = 1;
        fp.zone_begin = z.begin;
        fp.zone_end = z.end;
        fp.zone_name = z.name;
        fp.zone_loc = z.loc;
        fp.zone_level = z.level;
        m.add_flow_point(fp, epoch);
    }
    ++s.events_;
    if (st) ++st->events;
    m.add_zone(t, z, in_history);
}

void TraceModel::Session::on_fiber_slice(uint64_t track_id, const FiberSliceRec& r) {
    Track& t = track(track_id);
    uint32_t thread_index = t.index;
    uint32_t fiber = m.get_track(ensure_stream(), r.fiber_track, static_cast<int>(proto::TrackKind::Fiber));
    Track& ft = m.track_mut(fiber);
    if (!ft.defined) ft.kind = proto::TrackKind::Fiber;
    last_track = kNone;  // get_track may have reallocated nothing, but keep the cache simple and safe
    Track& tt = m.track_mut(thread_index);
    Zone z;
    z.begin = ns(r.t_begin);
    z.end = ns(r.t_end);
    if (z.end < z.begin) z.end = z.begin;
    z.loc = fiber;
    z.flags = zflags::FiberSlice;
    z.depth = r.depth;
    ++S().events_;
    if (st) ++st->events;
    m.add_zone(tt, z, in_history);
    // The fiber's slice index (merged by flush_track of the fiber track when it arrives out of order).
    Track& fib = m.track_mut(fiber);
    fib.slice_index_.push(FiberSliceEntry{z.begin, z.end, thread_index, z.depth, 0});
    if (!fib.slice_index_.pending.empty() && !fib.dirty_) {
        fib.dirty_ = true;
        m.dirty_tracks_.push_back(fib.index);
    }
}

void TraceModel::Session::on_open_zone(uint64_t track_id, const OpenZoneRec& r) {
    Track& t = track(track_id);
    // A set starts with the outermost depth: a depth that does not increase starts a new set (PROTOCOL 5.1).
    if (!open_set_active || static_cast<int>(r.depth) <= open_set_last_depth) {
        t.open_.clear();
        t.open_raw_.clear();
        open_set_active = true;
    }
    open_set_last_depth = r.depth;
    Zone z;
    z.begin = ns(r.t_begin);
    z.end = kTimeMax;
    z.name = gstr(r.name_id);
    z.loc = gloc(r.loc_id);
    z.level = clamp_level(r.level);
    z.flags = zflags::Open;
    z.depth = r.depth;
    // Already closed (its Zone arrived first)? Then it is not open any more. (Zones still pending a merge are
    // checked in flush_track.)
    if (r.depth < t.lanes_.size() && t.lanes_[r.depth].find_begin(z.begin)) return;
    t.open_.push_back(z);
    t.open_raw_.push_back(r.t_begin);
    t.first_ = std::min(t.first_, z.begin);
    Stream& s = S();
    s.first_ = std::min(s.first_, z.begin);
    s.last_ = std::max(s.last_, z.begin);
}

// Empty OpenZone set (PROTOCOL 5.1): nothing is open on this track any more. Clears provisional zones whose Zone
// record was lost (Dropped) or filtered by the stream level.
void TraceModel::Session::on_events_empty(uint64_t track_id) {
    if (track_id == 0) return;
    Track& t = track(track_id);
    t.open_.clear();
    t.open_raw_.clear();
}

void TraceModel::Session::on_instant(uint64_t track_id, const InstantRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    Instant e;
    e.t = ns(r.t);
    e.name = gstr(r.name_id);
    e.loc = gloc(r.loc_id);
    e.level = clamp_level(r.level);
    e.flags = static_cast<uint8_t>((r.flags & zflags::Truncated) | zflags::severity_bits(r.severity));
    e.epoch = epoch;
    if (!r.flows.empty() || !r.args.empty()) {
        bool trunc = false;
        e.payload = encode_payload(r.flows, r.args, trunc, true);  // instants go only with everything
        e.hash = static_cast<uint32_t>(fnv1a(scratch.data(), scratch.size()));
        if (!r.flows.empty()) e.flags |= zflags::HasFlows;
        if (!r.args.empty()) e.flags |= zflags::HasArgs;
        if (trunc) e.flags |= zflags::Truncated;
    }
    if (!t.instants_.push(e)) {
        m.release_payload(s, e.payload);
        ++s.dups_;
        return;
    }
    m.count_severity(t.index, r.severity, true);
    for (size_t i = 0; i < r.flows.count(); ++i) {
        FlowPoint f = r.flows[i];
        FlowPointData fp;
        fp.flow_id = f.flow_id;
        fp.t = e.t;
        fp.track = t.index;
        fp.phase = f.phase;
        fp.bound = 2;
        fp.zone_begin = e.t;
        fp.zone_end = e.t;
        fp.zone_name = e.name;
        fp.zone_loc = e.loc;
        m.add_flow_point(fp, epoch);
    }
    if (!t.instants_.pending.empty() && !t.dirty_) {
        t.dirty_ = true;
        m.dirty_tracks_.push_back(t.index);
    }
    t.first_ = std::min(t.first_, e.t);
    t.last_ = std::max(t.last_, e.t);
    s.first_ = std::min(s.first_, e.t);
    s.last_ = std::max(s.last_, e.t);
    ++s.events_;
    if (st) ++st->events;
}

void TraceModel::Session::on_counter(uint64_t track_id, const CounterRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    uint32_t name = gstr(r.name_id);
    const bool from_loc = name == 0;
    const uint32_t loc = from_loc ? gloc(r.loc_id) : 0;
    if (from_loc) name = m.locs_[loc].name;
    uint32_t renamed = 0;
    const uint32_t ci = m.series_index(
        s.counter_by_name_, name, loc, from_loc, renamed,
        [&] {
            s.counters_.emplace_back();
            s.counters_.back().name = name;
            s.counters_.back().track = t.index;
            m.series_ref(t.index, true);  // the series names its track for good
        },
        static_cast<uint32_t>(s.counters_.size()));
    if (renamed) s.counters_[ci].name = renamed;  // resolved name of a series created under a placeholder
    int64_t tn = ns(r.t);
    if (!s.counters_[ci].samples_.push(CounterSample{tn, r.value, t.index, static_cast<uint16_t>(epoch),
                                                     zflags::severity_bits(r.severity), clamp_level(r.level)})) {
        ++s.dups_;
        return;
    }
    m.count_severity(t.index, r.severity, true);
    m.series_ref(t.index, true);
    s.dirty_ = true;
    s.first_ = std::min(s.first_, tn);
    s.last_ = std::max(s.last_, tn);
    ++s.events_;
    if (st) ++st->events;
}

void TraceModel::Session::on_message(uint64_t track_id, const MessageRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    LogMessage msg;
    msg.t = ns(r.t);
    msg.track = t.index;
    msg.color = r.color & 0xFFFFFF;
    msg.level = clamp_level(r.level);
    msg.flags = static_cast<uint8_t>((r.flags & zflags::Truncated) | zflags::severity_bits(r.severity));
    msg.epoch = static_cast<uint16_t>(epoch);
    msg.loc = gloc(r.loc_id);
    msg.hash = static_cast<uint32_t>(fnv1a(r.text.data(), r.text.size()));
    msg.payload = m.alloc_payload(s, reinterpret_cast<const uint8_t*>(r.text.data()), r.text.size(),
                                  msg.level >= m.opt_.evict_level_threshold);
    if (!s.messages_.push(msg)) {
        m.release_payload(s, msg.payload);
        ++s.dups_;
        return;
    }
    m.count_severity(t.index, r.severity, true);
    m.series_ref(t.index, true);
    s.dirty_ = true;
    t.first_ = std::min(t.first_, msg.t);
    t.last_ = std::max(t.last_, msg.t);
    s.first_ = std::min(s.first_, msg.t);
    s.last_ = std::max(s.last_, msg.t);
    ++s.events_;
    if (st) ++st->events;
}

void TraceModel::Session::on_frame(uint64_t track_id, const FrameRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    uint32_t name = gstr(r.name_id);
    const bool from_loc = name == 0;
    const uint32_t loc = from_loc ? gloc(r.loc_id) : 0;
    if (from_loc) name = m.locs_[loc].name;
    uint32_t renamed = 0;
    const uint32_t fi = m.series_index(
        s.frame_by_name_, name, loc, from_loc, renamed,
        [&] {
            s.frames_.emplace_back();
            s.frames_.back().name = name;
        },
        static_cast<uint32_t>(s.frames_.size()));
    if (renamed) s.frames_[fi].name = renamed;
    int64_t tn = ns(r.t);
    if (!s.frames_[fi].marks.push(FrameMark{tn, t.index, clamp_level(r.level), zflags::severity_bits(r.severity),
                                            static_cast<uint16_t>(epoch)})) {
        ++s.dups_;
        return;
    }
    m.count_severity(t.index, r.severity, true);
    m.series_ref(t.index, true);
    s.dirty_ = true;
    s.first_ = std::min(s.first_, tn);
    s.last_ = std::max(s.last_, tn);
    ++s.events_;
    if (st) ++st->events;
}

void TraceModel::Session::on_flow(uint64_t track_id, const FlowRec& r) {
    Track& t = track(track_id);
    Stream& s = S();
    FlowPointData fp;
    fp.flow_id = r.flow_id;
    fp.t = ns(r.t);
    fp.track = t.index;
    fp.phase = r.phase;
    fp.depth = r.depth;
    fp.name = gstr(r.name_id);
    fp.bound = 0;
    fp.flags = zflags::severity_bits(r.severity);
    fp.level = clamp_level(r.level);
    m.add_flow_point(fp, epoch);
    t.first_ = std::min(t.first_, fp.t);
    t.last_ = std::max(t.last_, fp.t);
    s.first_ = std::min(s.first_, fp.t);
    s.last_ = std::max(s.last_, fp.t);
    ++s.events_;
    if (st) ++st->events;
}

void TraceModel::Session::on_dropped(const DroppedMsg& d) {
    Track& t = track(d.source_track);
    DroppedRange r;
    r.t_from = d.t_from ? ns(d.t_from) : kTimeMin;
    r.t_to = d.t_to ? ns(d.t_to) : kTimeMax;
    r.count = d.count;
    if (r.t_from != kTimeMin && r.t_to != kTimeMax && r.t_to < r.t_from) std::swap(r.t_from, r.t_to);
    m.add_dropped(t, r);
    S().dropped_total_ += d.count;
}

void TraceModel::Session::on_history_begin(uint8_t) { begin_history(); }
void TraceModel::Session::on_history_end() { end_history(); }

void TraceModel::Session::on_track_end(const TrackEndMsg& e) {
    Track& t = track(e.track_id);
    t.ended = true;  // t = 0: ended at an unknown time (PROTOCOL 4); consumers must not treat it as alive
    if (e.t) t.t_end = ns(e.t);
}

void TraceModel::Session::on_tier_coverage(const TierCoverageMsg& c) {
    Track& t = track(c.source_track);
    TierRange r;
    r.t_first = ns(c.t_first);
    r.t_last = ns(c.t_last);
    if (r.t_last < r.t_first) std::swap(r.t_first, r.t_last);
    r.tier = c.tier;
    r.min_level = clamp_level(c.min_level);
    r.discarded = c.discarded;
    // Detail that an earlier connection of this instance streamed live is complete in the model even though this
    // connection's history only retained the higher levels: clip those spans out.
    std::vector<TierRange> pieces{r};
    for (const auto& [a, b] : S().live_spans_) {
        std::vector<TierRange> next;
        for (const TierRange& p : pieces) {
            if (b < p.t_first || a > p.t_last) {
                next.push_back(p);
                continue;
            }
            if (a > p.t_first) {
                TierRange l = p;
                l.t_last = a - 1;
                next.push_back(l);
            }
            if (b < p.t_last) {
                TierRange h = p;
                h.t_first = b + 1;
                next.push_back(h);
            }
        }
        pieces.swap(next);
        if (pieces.empty()) return;
    }
    // Ranges of one (tier, min_level) merge only where they overlap: a reconnect's range must not be joined with
    // an older one across the gap in between (that time may have been received in full).
    for (const TierRange& p : pieces) {
        bool merged = false;
        for (TierRange& e : t.tiers_) {
            if (e.tier != p.tier || e.min_level != p.min_level) continue;
            if (p.t_last < e.t_first || p.t_first > e.t_last) continue;
            e.t_first = std::min(e.t_first, p.t_first);
            e.t_last = std::max(e.t_last, p.t_last);
            e.discarded = std::max(e.discarded, p.discarded);
            merged = true;
            break;
        }
        if (!merged && t.tiers_.size() < 256) t.tiers_.push_back(p);
    }
}

void TraceModel::Session::on_time_offset(int64_t off) { S().user_offset_ns = off; }

void TraceModel::Session::on_stream_alignment(const StreamAlignmentMsg& a) {
    Stream& s = S();
    Alignment al;
    al.method = a.method <= 3 ? static_cast<proto::AlignMethod>(a.method) : proto::AlignMethod::Manual;
    al.offset_ns = a.offset_ns;
    al.rtt_ns = a.rtt_ns;
    al.approximate = al.method == proto::AlignMethod::Realtime;
    al.from_file = true;
    al.final = true;
    s.alignment = al;
}

void TraceModel::Session::on_malformed(uint8_t, const char*) { ++S().malformed_; }

// ---------------------------------------------------------------------------------------------------------------
// Model-side insertion
// ---------------------------------------------------------------------------------------------------------------
void TraceModel::process_message(Source& src, uint32_t stream_id, uint8_t type, const uint8_t* p, size_t n,
                                 IngestStats& st) {
    auto it = src.sessions.find(stream_id);
    if (it == src.sessions.end()) {
        if (src.sessions.size() >= kMaxSessionsPerSource) return;  // absurd number of streams: ignore the rest
        it = src.sessions.emplace(stream_id, std::make_unique<Session>(*this, src, stream_id)).first;
    }
    Session& s = *it->second;
    s.st = &st;
    ++st.messages;
    const auto t = static_cast<proto::Msg>(type);
    if (s.discard_until_hello && t != proto::Msg::Hello) return;  // belongs to a refused instance (on_hello)
    if (t == proto::Msg::Events) {
        // Keep arrival order: once one Events message waits, every later one of this stream waits behind it.
        uint64_t max_tick = 0;
        if (!s.deferred.empty() || s.should_defer(p, n, max_tick)) {
            s.defer(p, n, max_tick);
            return;
        }
    } else if (t == proto::Msg::HistoryEnd || t == proto::Msg::Goodbye) {
        s.drain_deferred(true);  // the history merge / end of stream must see everything that came before
    }
    decode_message(type, p, n, s);
    // Within the ingest budget; ingest_source() resumes a partial drain on its next call.
    if (t == proto::Msg::ClockSync && !s.deferred.empty()) s.drain_deferred(false, 0, ingest_deadline_ns_);
}

// ---------------------------------------------------------------------------------------------------------------
// Deferral of Events beyond the clock log (see model_internal.hpp)
// ---------------------------------------------------------------------------------------------------------------
namespace {
// Largest tick of the records in an Events payload (0 if none). Layouts per PROTOCOL 5; the latest timestamp of
// each kind is read at a fixed body offset. Short / unknown records are ignored here (the decoder reports them).
uint64_t events_max_tick(const uint8_t* p, size_t n) {
    uint64_t mx = 0;
    size_t off = 8;  // u64 track id
    while (off < n && n - off >= 3) {
        const uint8_t kind = p[off];
        uint16_t body = 0;
        std::memcpy(&body, p + off + 1, 2);
        off += 3;
        if (body > n - off) break;
        size_t at = SIZE_MAX;
        switch (static_cast<proto::Rec>(kind)) {
            case proto::Rec::Zone: at = 21; break;  // t_end
            case proto::Rec::Instant:
            case proto::Rec::Counter:
            case proto::Rec::Message:
            case proto::Rec::Frame:
            case proto::Rec::OpenZone: at = 11; break;    // t / t_begin
            case proto::Rec::Flow: at = 18; break;        // t
            case proto::Rec::FiberSlice: at = 18; break;  // t_end
            default: break;
        }
        if (at != SIZE_MAX && size_t(body) >= at + 8) {
            uint64_t v = 0;
            std::memcpy(&v, p + off + at, 8);
            mx = std::max(mx, v);
        }
        off += body;
    }
    return mx;
}
}  // namespace

bool TraceModel::Session::should_defer(const uint8_t* p, size_t n, uint64_t& max_tick) {
    if (stream == kNone || n < 8) return false;
    const ClockMap& c = m.stream(stream).clock;
    if (c.empty()) return false;
    const ClockSample& last = c.back();
    // Ticks that are monotonic ns (identity clock) extrapolate exactly: nothing to wait for.
    if (c.ns_per_tick() == 1.0 && last.ticks == last.monotonic_ns) return false;
    max_tick = events_max_tick(p, n);
    return max_tick > last.ticks;
}

void TraceModel::Session::defer(const uint8_t* p, size_t n, uint64_t max_tick) {
    DeferredEvents d;
    d.max_tick = max_tick ? max_tick : events_max_tick(p, n);
    d.since_ns = src.kind == SourceKind::File ? 0 : monotonic_ns();
    d.payload.assign(p, p + n);
    deferred_bytes += n;
    deferred.push_back(std::move(d));
    // Bounded: a producer that never sends another sample (single-sample files) must not make us buffer forever.
    while (deferred_bytes > kMaxDeferBytes && !deferred.empty()) {
        DeferredEvents& f = deferred.front();
        deferred_bytes -= f.payload.size();
        std::vector<uint8_t> pl = std::move(f.payload);
        deferred.pop_front();
        decode_message(static_cast<uint8_t>(proto::Msg::Events), pl.data(), pl.size(), *this);
    }
}

bool TraceModel::Session::drain_deferred(bool force_all, uint64_t force_before_ns, uint64_t deadline_ns) {
    while (!deferred.empty()) {
        if (deadline_ns != ~0ull && monotonic_ns() >= deadline_ns) return false;
        DeferredEvents& f = deferred.front();
        bool go = force_all || (force_before_ns && f.since_ns < force_before_ns);
        if (!go && stream != kNone) {
            const ClockMap& c = m.stream(stream).clock;
            go = !c.empty() && f.max_tick <= c.back().ticks;
        }
        if (!go) break;
        deferred_bytes -= f.payload.size();
        std::vector<uint8_t> pl = std::move(f.payload);
        deferred.pop_front();
        decode_message(static_cast<uint8_t>(proto::Msg::Events), pl.data(), pl.size(), *this);
    }
    return true;
}

template <class Create>
uint32_t TraceModel::series_index(std::unordered_map<uint32_t, uint32_t>& map, uint32_t name, uint32_t loc,
                                  bool from_loc, uint32_t& series_name, Create&& create, uint32_t count) {
    // Location-derived names alias by location index (the location may still be a placeholder whose definition
    // replaces the name id later); placeholder string ids alias by their own id (a late StringDef whose text is
    // already interned changes canonical() of the placeholder). Key spaces: string ids < 2^31, locations >= 2^31.
    constexpr uint32_t kLocKey = 0x80000000u;
    const uint32_t key = strings_.canonical(name);
    series_name = 0;
    auto it = map.find(key);
    if (it != map.end()) return it->second;
    const uint32_t alias_loc = from_loc && loc ? (kLocKey | loc) : 0;
    uint32_t idx = kNone;
    if (alias_loc) {
        auto a = map.find(alias_loc);
        if (a != map.end()) idx = a->second;
    }
    if (idx == kNone && key != name) {
        auto a = map.find(name);
        if (a != map.end()) idx = a->second;
    }
    if (idx != kNone) {
        // Known series under an alias: its name has been resolved since it was created.
        series_name = name;
        map.emplace(key, idx);
        return idx;
    }
    create();
    idx = count;
    map.emplace(key, idx);
    if (key != name) map.emplace(name, idx);
    if (alias_loc) map.emplace(alias_loc, idx);
    return idx;
}

void TraceModel::add_dropped(Track& t, DroppedRange r) {
    t.dropped_count_ += r.count;
    auto& v = t.dropped_;
    const bool unknown = r.t_from == kTimeMin && r.t_to == kTimeMax;
    if (unknown) {
        if (!v.empty() && v.front().t_from == kTimeMin && v.front().t_to == kTimeMax) v.front().count += r.count;
        else v.insert(v.begin(), r);
        return;
    }
    // A range with one unknown end is kept as a point at its known end (it cannot be placed any better).
    if (r.t_from == kTimeMin) r.t_from = r.t_to;
    if (r.t_to == kTimeMax) r.t_to = r.t_from;
    const size_t first = !v.empty() && v.front().t_from == kTimeMin && v.front().t_to == kTimeMax ? 1 : 0;
    // Producers report gaps in time order, so this is almost always an append / merge with the last entry. An earlier
    // range is staged and merged by flush_track in one sort + sweep: inserting each one into the sorted vector would
    // cost O(n) per report (quadratic for reverse-ordered input).
    if (v.size() > first && r.t_from < v.back().t_from) {
        t.dropped_pending_.push_back(r);
        if (!t.dirty_) dirty_tracks_.push_back(t.index);
        t.dirty_ = true;
        return;
    }
    auto it = std::upper_bound(v.begin() + std::ptrdiff_t(first), v.end(), r.t_from,
                               [](int64_t t, const DroppedRange& d) { return t < d.t_from; });
    // Merge with the predecessor if it overlaps or touches.
    if (it != v.begin() + std::ptrdiff_t(first)) {
        auto prev = it - 1;
        if (prev->t_to >= r.t_from) {
            prev->t_to = std::max(prev->t_to, r.t_to);
            prev->count += r.count;
            it = prev;
            // Absorb successors that now overlap.
            auto nx = it + 1;
            while (nx != v.end() && nx->t_from <= it->t_to) {
                it->t_to = std::max(it->t_to, nx->t_to);
                it->count += nx->count;
                ++nx;
            }
            v.erase(it + 1, nx);
            return;
        }
    }
    if (v.size() >= kMaxDroppedRanges) {
        // Bounded: fold into the nearest neighbour (the count stays exact, the extent grows).
        auto tgt = it == v.end() ? it - 1 : it;
        tgt->t_from = std::min(tgt->t_from, r.t_from);
        tgt->t_to = std::max(tgt->t_to, r.t_to);
        tgt->count += r.count;
        return;
    }
    it = v.insert(it, r);
    auto nx = it + 1;
    while (nx != v.end() && nx->t_from <= it->t_to) {
        it->t_to = std::max(it->t_to, nx->t_to);
        it->count += nx->count;
        ++nx;
    }
    v.erase(it + 1, nx);
}

void TraceModel::merge_dropped_pending(Track& t) {
    auto& p = t.dropped_pending_;
    if (p.empty()) return;
    auto& v = t.dropped_;
    const size_t first = !v.empty() && v.front().t_from == kTimeMin && v.front().t_to == kTimeMax ? 1 : 0;
    auto by_from = [](const DroppedRange& a, const DroppedRange& b) { return a.t_from < b.t_from; };
    std::sort(p.begin(), p.end(), by_from);
    std::vector<DroppedRange> all;
    all.reserve(v.size() - first + p.size());
    std::merge(v.begin() + std::ptrdiff_t(first), v.end(), p.begin(), p.end(), std::back_inserter(all), by_from);
    v.resize(first);
    // Same rules as add_dropped: overlapping / touching ranges merge; beyond the cap a range folds into its
    // predecessor (the count stays exact, the extent grows).
    for (const DroppedRange& r : all) {
        if (v.size() > first && (v.back().t_to >= r.t_from || v.size() >= kMaxDroppedRanges)) {
            v.back().t_to = std::max(v.back().t_to, r.t_to);
            v.back().count += r.count;
        } else {
            v.push_back(r);
        }
    }
    p.clear();
    p.shrink_to_fit();
}

void TraceModel::count_severity(uint32_t track, proto::Severity s, bool add) {
    if (s == proto::Severity::Info || track >= tracks_.size()) return;
    Track& t = *tracks_[track];
    const bool err = s == proto::Severity::Error;
    uint64_t& n = err ? t.errors_ : t.warnings_;
    // The stream's sums change with the track's, so they stay exact without a pass over the tracks.
    Stream* st = t.stream < streams_.size() ? streams_[t.stream].get() : nullptr;
    if (add) {
        ++n;
        if (st) ++(err ? st->errors_ : st->warnings_);
    } else if (n > 0) {
        --n;
        if (st) --(err ? st->errors_ : st->warnings_);
    }
}

// Zones count towards the track's severity counts from here on (staged ones too); duplicates found now or at the
// merge (flush_track, insert_overflow) are taken off again.
void TraceModel::add_zone(Track& t, Zone z, bool history) {
    Stream& s = *streams_[t.stream];
    count_severity(t.index, z.severity(), true);
    t.first_ = std::min(t.first_, z.begin);
    t.last_ = std::max(t.last_, z.end);
    s.first_ = std::min(s.first_, z.begin);
    s.last_ = std::max(s.last_, z.end);
    if ((z.flags & zflags::CrossContext) || z.depth >= opt_.max_depth) {
        t.overflow_pending_.push_back(z);
        if (!t.dirty_) dirty_tracks_.push_back(t.index);
        t.dirty_ = true;
        return;
    }
    if (z.depth >= t.lanes_.size()) {
        // Depth lanes are dense per track (about 100 bytes each, even when empty), so a zone far below a track's
        // existing rows allocates every row in between: one 45-byte record on a fresh track at depth 1023 costs
        // ~100 KB. Bound that amplification (hostile / corrupt input): lanes may grow while all tracks together hold
        // fewer than kLaneAllowance + 4 per zone stored in lanes (real nesting has far more zones than lanes). Beyond
        // that a zone goes to the overflow rows (still shown, with its recorded depth).
        const uint64_t grow = uint64_t(z.depth) + 1 - t.lanes_.size();
        if (lanes_total_ + grow > kLaneAllowance + 4 * lane_zones_) {
            t.overflow_pending_.push_back(z);
            if (!t.dirty_) dirty_tracks_.push_back(t.index);
            t.dirty_ = true;
            return;
        }
        t.lanes_.resize(size_t(z.depth) + 1);
        lanes_total_ += grow;
    }
    ++lane_zones_;
    ZoneLane& lane = t.lanes_[z.depth];
    if (history || !lane.pending.empty()) {
        lane.pending.push_back(z);
        if (!t.dirty_) dirty_tracks_.push_back(t.index);
        t.dirty_ = true;
        return;
    }
    switch (lane.append(z, opt_.dedupe_tolerance_ns)) {
        case ZoneLane::AddResult::Appended:
            ++t.zone_count_;
            ++s.zones_;
            break;
        case ZoneLane::AddResult::Duplicate:
            release_payload(s, z.payload);
            count_severity(t.index, z.severity(), false);
            ++s.dups_;
            break;
        case ZoneLane::AddResult::Conflict:
        case ZoneLane::AddResult::Late:
            // Conflicts are re-checked during the merge (a late zone may legitimately precede the conflicting one).
            lane.pending.push_back(z);
            if (!t.dirty_) dirty_tracks_.push_back(t.index);
            t.dirty_ = true;
            break;
    }
}

void TraceModel::insert_overflow(Track& t, const Zone& z) {
    Stream& s = *streams_[t.stream];
    const int64_t tol = opt_.dedupe_tolerance_ns;
    for (const ZoneLane& l : t.overflow_) {
        if (l.contains_dup(z, tol)) {
            release_payload(s, z.payload);
            count_severity(t.index, z.severity(), false);
            ++s.dups_;
            return;
        }
    }
    // Also a duplicate of the zone at its own depth? (e.g. the same zone sent once with and once without
    // CROSS_CONTEXT is not expected; but an overlapping zone re-sent after a reconnect is.)
    if (!(z.flags & zflags::CrossContext) && z.depth < t.lanes_.size() && t.lanes_[z.depth].contains_dup(z, tol)) {
        release_payload(s, z.payload);
        count_severity(t.index, z.severity(), false);
        ++s.dups_;
        return;
    }
    // (Duplicates were looked for above: try_insert needs no second scan.)
    for (ZoneLane& l : t.overflow_) {
        if (l.may_overlap()) break;
        if (l.try_insert(z, -1) == ZoneLane::AddResult::Appended) {
            ++t.zone_count_;
            ++s.zones_;
            ++s.overflow_zones_;
            return;
        }
    }
    if (t.overflow_.size() < opt_.max_overflow_lanes) {
        t.overflow_.emplace_back();
        t.overflow_.back().try_insert(z, -1);
    } else {
        t.overflow_.back().force_insert(z);
    }
    ++t.zone_count_;
    ++s.zones_;
    ++s.overflow_zones_;
}

bool TraceModel::flush_track(Track& t, uint64_t deadline_ns) {
    touch(t);  // merged data may end before the track's eviction key
    Stream& s = *streams_[t.stream];
    const int64_t tol = opt_.dedupe_tolerance_ns;
    std::vector<Zone> conflicts, dups;
    bool lanes_done = true, merged_one = false;
    for (ZoneLane& lane : t.lanes_) {
        if (lane.pending.empty()) continue;
        // Time-sliced per lane: a single huge track (one busy thread's history) must not stall one frame.
        if (merged_one && deadline_ns != ~0ull && monotonic_ns() >= deadline_ns) {
            lanes_done = false;
            break;
        }
        merged_one = true;
        size_t before = lane.size();
        std::vector<Zone> batch;
        batch.swap(lane.pending);
        lane.merge(batch, tol, conflicts, dups);
        size_t added = lane.size() - before;
        t.zone_count_ += added;
        s.zones_ += added;
    }
    for (const Zone& d : dups) {
        release_payload(s, d.payload);
        count_severity(t.index, d.severity(), false);
    }
    s.dups_ += dups.size();
    if (!lanes_done) {
        // Resume with the remaining lanes next call; this call's conflicts wait with the other overflow zones.
        t.overflow_pending_.insert(t.overflow_pending_.end(), conflicts.begin(), conflicts.end());
        return false;
    }
    if (!conflicts.empty() || !t.overflow_pending_.empty()) {
        conflicts.insert(conflicts.end(), t.overflow_pending_.begin(), t.overflow_pending_.end());
        t.overflow_pending_.clear();
        auto zone_less = [](const Zone& a, const Zone& b) {
            return a.begin != b.begin ? a.begin < b.begin : a.end < b.end;
        };
        if (!std::is_sorted(conflicts.begin(), conflicts.end(), zone_less))
            std::sort(conflicts.begin(), conflicts.end(), zone_less);
        // Time-sliced too: an insert into the middle of a row moves and re-summarizes a block. The rest (still
        // sorted) waits in overflow_pending_ for the next call.
        size_t k = 0;
        for (; k < conflicts.size(); ++k) {
            if (k % 256 == 255 && deadline_ns != ~0ull && monotonic_ns() >= deadline_ns) break;
            insert_overflow(t, conflicts[k]);
        }
        if (k < conflicts.size()) {
            t.overflow_pending_.assign(conflicts.begin() + std::ptrdiff_t(k), conflicts.end());
            return false;
        }
        t.overflow_pending_.shrink_to_fit();
    }
    std::vector<Instant> idups;
    t.instants_.flush(tol, &idups);
    for (const Instant& i : idups) {
        release_payload(s, i.payload);
        count_severity(t.index, i.severity(), false);
    }
    s.dups_ += idups.size();
    t.flow_index_.flush(0);
    t.slice_index_.flush(0);
    merge_dropped_pending(t);
    // Open zones whose completed Zone has been merged meanwhile are no longer open. open_ is sorted by depth, so only
    // its prefix with a depth lane can match; compact in one pass (an erase per match would be quadratic).
    {
        const size_t n = t.open_.size();
        size_t i = 0, w = 0;
        for (; i < n && t.open_[i].depth < t.lanes_.size(); ++i) {
            if (t.lanes_[t.open_[i].depth].find_begin(t.open_[i].begin)) continue;
            if (w != i) {
                t.open_[w] = t.open_[i];
                t.open_raw_[w] = t.open_raw_[i];
            }
            ++w;
        }
        if (w != i) {  // entries were removed: move the deeper rest down
            for (; i < n; ++i, ++w) {
                t.open_[w] = t.open_[i];
                t.open_raw_[w] = t.open_raw_[i];
            }
            t.open_.resize(w);
            t.open_raw_.resize(w);
        }
    }
    t.dirty_ = false;
    return true;
}

bool TraceModel::flush_all(uint64_t deadline_ns, bool include_history) {
    // Tracks/streams of a stream that is still receiving its history are merged once at HistoryEnd (merging
    // partial history every frame would be quadratic for large snapshots), or earlier by flush_pending()
    // (include_history: a save / export must contain what was received; the rest of the history merges into it at
    // HistoryEnd, as a reconnect's history merges into existing rows - overlapping zones may then take other rows
    // than one merge would have given them, nothing is lost). The merge is time-sliced per track:
    // when the deadline passes, the remaining dirty tracks stay queued for the next call (their staged zones are
    // simply not visible yet), so a multi-million-zone HistoryEnd does not stall the caller's frame.
    std::vector<uint32_t> keep;
    bool complete = true, flushed_one = false;
    for (size_t i = 0; i < dirty_tracks_.size(); ++i) {
        const uint32_t ti = dirty_tracks_[i];
        Track& t = *tracks_[ti];
        if (!t.dirty_) continue;
        if (!include_history && streams_[t.stream]->in_history_ > 0) {
            keep.push_back(ti);
            continue;
        }
        if (flushed_one && deadline_ns != ~0ull && monotonic_ns() >= deadline_ns) {
            keep.push_back(ti);
            complete = false;
            continue;
        }
        flushed_one = true;
        if (!flush_track(t, deadline_ns)) {  // at least one lane per call; the rest when time is left
            keep.push_back(ti);
            complete = false;
        }
    }
    dirty_tracks_.swap(keep);
    for (auto& sp : streams_) {
        Stream& s = *sp;
        if ((!include_history && s.in_history_ > 0) || !s.dirty_) continue;
        std::vector<LogMessage> mdups;
        s.messages_.flush(opt_.dedupe_tolerance_ns, &mdups);
        for (const LogMessage& m : mdups) {
            release_payload(s, m.payload);
            count_severity(m.track, m.severity(), false);
            series_ref(m.track, false);
        }
        s.dups_ += mdups.size();
        for (FrameSet& f : s.frames_) {
            std::vector<FrameMark> fd;
            f.marks.flush(opt_.dedupe_tolerance_ns, &fd);
            for (const FrameMark& d : fd) {
                count_severity(d.track, d.severity(), false);
                series_ref(d.track, false);
            }
            s.dups_ += fd.size();
        }
        for (CounterSeries& c : s.counters_) {
            std::vector<CounterSample> cd;
            c.samples_.flush(opt_.dedupe_tolerance_ns, &cd);
            for (const CounterSample& d : cd) {
                count_severity(d.track, d.severity(), false);
                series_ref(d.track, false);
            }
            s.dups_ += cd.size();
            c.update_summary();
        }
        s.dirty_ = false;
    }
    return complete;
}

void TraceModel::flush_pending() {
    // Deferred Events (waiting for a covering ClockSync) are ingested with extrapolated times first, so a save /
    // export right now contains everything received.
    IngestStats st;
    for (auto& sp : sources_)
        for (auto& [sid, sess] : sp->sessions) {
            if (sess->deferred.empty()) continue;
            sess->st = &st;
            sess->drain_deferred(true);
            sess->st = nullptr;
        }
    ++data_generation_;
    flush_all(~0ull, true);  // also streams still inside their history
}

void TraceModel::add_flow_point(FlowPointData fp, uint32_t epoch) {
    // Duplicates are re-sent copies of a point already stored (history re-sent after a reconnect, which may map to
    // slightly different ns), never distinct points that happen to be close: a tight loop emits many steps of one
    // flow within the tolerance. The rules follow the zone and series dedupe:
    //  - zone-bound points: the same zone (depth, name, loc) whose extents overlap with begin and end within the
    //    tolerance (ZoneLane::dup_of) - back-to-back zones of a loop never overlap;
    //  - other points: an exact copy, or - only for a point that is late on its track (earlier than the newest
    //    flow point stored there, as re-sent history is) - a copy within the tolerance of a stored point that an
    //    earlier ingest epoch delivered (another connection or file, or before this session's HistoryBegin).
    //    A producer sends each record once per connection, so points of one epoch are always distinct: steps of a
    //    fiber's flow reach the consumer through several OS threads' chunks, i.e. late and closer than the
    //    tolerance, and in any number of ingest() calls (every frame of a live capture is one).
    // Candidates are found through the track's time index (a copy lies within the tolerance of fp.t), so the work is
    // bounded and does not depend on how long the flow's chain is.
    {
        const int64_t tol = opt_.dedupe_tolerance_ns;
        auto near = [tol](int64_t a, int64_t b) {
            const int64_t d = sat_sub(a, b);
            return d <= tol && d >= -tol;
        };
        bool near_copy = false;
        // Returns true for an exact (or zone-overlap) duplicate; notes a tolerance copy of another epoch's point in
        // near_copy.
        auto check = [&](const FlowIndexEntry& e) {
            const FlowPointData* op = flows_.get(e.point);
            if (!op) return false;
            const FlowPointData& o = *op;
            if (o.flow_id != fp.flow_id || o.track != fp.track || o.phase != fp.phase || o.bound != fp.bound ||
                o.depth != fp.depth || o.name != fp.name || o.zone_name != fp.zone_name || o.zone_loc != fp.zone_loc ||
                o.flags != fp.flags)
                return false;
            if (o.t == fp.t && o.zone_begin == fp.zone_begin && o.zone_end == fp.zone_end) return true;  // exact copy
            if (fp.bound == 1) {
                const bool overlap = o.zone_begin < fp.zone_end && fp.zone_begin < o.zone_end;
                return overlap && near(o.zone_begin, fp.zone_begin) && near(o.zone_end, fp.zone_end);
            }
            if (e.epoch != epoch && near(o.t, fp.t) && near(o.zone_begin, fp.zone_begin) &&
                near(o.zone_end, fp.zone_end))
                near_copy = true;
            return false;
        };
        const auto& index = tracks_[fp.track]->flow_index_;
        constexpr int kMaxScan = 256;  // hostile input: thousands of points at one time
        int scanned = 0;
        const int64_t hi = sat_add(fp.t, tol);
        for (auto p = index.lower_bound(sat_sub(fp.t, tol)); index.valid(p) && scanned < kMaxScan;
             index.next(p), ++scanned) {
            const FlowIndexEntry& e = index.at(p);
            if (e.t > hi) break;
            if (check(e)) return;
        }
        // Only a point already in the index may absorb a tolerance copy (like BlockSeries::flush, which never
        // tolerance-matches pending items against each other).
        const bool near_stored = near_copy;
        // Points staged out of order (merged into the index at the end of this ingest): exact (or zone-overlap)
        // copies only.
        const auto& staged = index.pending;
        bool late = !index.blocks().empty() && !index.blocks().back().empty() && index.blocks().back().back().t > fp.t;
        for (size_t i = staged.size(), n = 0; i-- > 0 && n < size_t(kMaxScan); ++n) {
            if (staged[i].t > fp.t) late = true;
            if (near(staged[i].t, fp.t) && check(staged[i])) return;
        }
        if (near_stored && late) return;
    }
    FlowChain& c = flow_map_[fp.flow_id];
    fp.next = kNone;
    fp.prev = c.tail;
    const uint32_t idx = flows_.add(fp);
    if (idx == kNone) {  // the store is full (about 4G points)
        if (c.count == 0) flow_map_.erase(fp.flow_id);
        return;
    }
    if (c.head == kNone) c.head = idx;
    else flows_[c.tail].next = idx;
    c.tail = idx;
    ++c.count;
    if (recent_flows_.size() < kRecentFlowPoints) recent_flows_.push_back(idx);
    else recent_flows_[flow_points_added_ % kRecentFlowPoints] = idx;
    ++flow_points_added_;
    Track& t = *tracks_[fp.track];
    touch(t);
    if (fp.bound == 0) {  // bound points are Info
        count_severity(fp.track, fp.severity(), true);
        if (fp.severity() != proto::Severity::Info) ++t.flow_problems_;
    }
    t.flow_index_.push(FlowIndexEntry{fp.t, idx, epoch});
    if (!t.flow_index_.pending.empty() && !t.dirty_) {
        t.dirty_ = true;
        dirty_tracks_.push_back(t.index);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// CounterSeries summary pyramid
// ---------------------------------------------------------------------------------------------------------------
void CounterSeries::update_summary() {
    const auto& blocks = samples_.blocks();
    size_t from = samples_.dirty_from();
    if (from >= blocks.size() && block_mm_.size() == blocks.size()) return;
    from = std::min(from, block_mm_.size());
    block_mm_.resize(blocks.size());
    group_mm_.resize(blocks.size());
    for (size_t b = from; b < blocks.size(); ++b) {
        const auto& v = blocks[b];
        auto& groups = group_mm_[b];
        groups.assign((v.size() + kGroup - 1) / kGroup, MinMax{0, 0});
        // NaN samples are ignored by the summaries (fmin / fmax): one NaN must not hide the range of a series. A
        // summary of only NaNs stays NaN.
        MinMax bm{v.empty() ? 0 : v[0].v, v.empty() ? 0 : v[0].v};
        for (size_t g = 0; g < groups.size(); ++g) {
            size_t i0 = g * kGroup, i1 = std::min(v.size(), i0 + kGroup);
            MinMax mm{v[i0].v, v[i0].v};
            for (size_t i = i0 + 1; i < i1; ++i) {
                mm.mn = std::fmin(mm.mn, v[i].v);
                mm.mx = std::fmax(mm.mx, v[i].v);
            }
            groups[g] = mm;
            bm.mn = std::fmin(bm.mn, mm.mn);
            bm.mx = std::fmax(bm.mx, mm.mx);
        }
        block_mm_[b] = bm;
    }
    // Samples are only ever added (eviction folds a block in before dropping it): the blocks before `from` are in
    // min_ / max_ already.
    for (size_t b = from; b < blocks.size(); ++b) fold_minmax(block_mm_[b].mn, block_mm_[b].mx);
    samples_.clear_dirty();
}

void CounterSeries::fold_minmax(double mn, double mx) {
    if (!have_minmax_) {
        min_ = mn;
        max_ = mx;
        have_minmax_ = true;
        return;
    }
    min_ = std::fmin(min_, mn);
    max_ = std::fmax(max_, mx);
}

void CounterSeries::range_minmax(uint64_t i, uint64_t j, double& mn, double& mx) const {
    // Combines whole 4096-sample blocks, whole 64-sample groups and single samples at the edges.
    mn = std::numeric_limits<double>::infinity();
    mx = -std::numeric_limits<double>::infinity();
    const bool summaries = block_mm_.size() == samples_.blocks().size();
    while (i < j) {
        auto p = samples_.pos_of(i);
        const auto& blk = samples_.blocks()[p.block];
        uint64_t block_end = i - p.idx + blk.size();
        if (summaries && p.idx == 0 && block_end <= j) {
            mn = std::fmin(mn, block_mm_[p.block].mn);
            mx = std::fmax(mx, block_mm_[p.block].mx);
            i = block_end;
            continue;
        }
        uint64_t stop = std::min<uint64_t>(j, block_end);
        uint32_t idx = p.idx;
        while (i < stop) {
            if (summaries && idx % kGroup == 0 && i + kGroup <= stop && idx / kGroup < group_mm_[p.block].size()) {
                const MinMax& g = group_mm_[p.block][idx / kGroup];
                mn = std::fmin(mn, g.mn);
                mx = std::fmax(mx, g.mx);
                i += kGroup;
                idx += kGroup;
            } else {
                double v = blk[idx].v;
                mn = std::fmin(mn, v);
                mx = std::fmax(mx, v);
                ++i;
                ++idx;
            }
        }
    }
}

}  // namespace svkt::reader
