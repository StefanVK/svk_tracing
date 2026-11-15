#include "encoder.hpp"

#include "platform.hpp"

#include <cstring>

namespace svkt::detail {

using proto::Msg;
using proto::Rec;
using proto::Writer;

WireEncoder::WireEncoder(Global& g, const EncoderOptions& opts) : g_(g), opts_(opts) {
    out_.reserve(1u << 20);
}

void WireEncoder::reset() {
    strings_.clear();
    string_bytes_ = 0;
    // ids are never reused within a connection; a new connection may restart them
    next_string_ = 1;
    loc_sent_.clear();
    tracks_.clear();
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

void WireEncoder::ensure_track(uint64_t track) {
    if (track == 0 || tracks_.count(track)) return;
    TrackInfo info = lookup_track(g_, track);
    send_track_def(track, info);
    tracks_.emplace(track, std::move(info));
}

void WireEncoder::resend_track_if_renamed(uint64_t track) {
    auto it = tracks_.find(track);
    if (it == tracks_.end()) {
        ensure_track(track);
        return;
    }
    TrackInfo info = lookup_track(g_, track);
    if (info.known && (info.name_version != it->second.name_version || info.name != it->second.name)) {
        send_track_def(track, info);
        it->second = std::move(info);
    }
}

void WireEncoder::refresh_track(uint64_t track, const TrackInfo& now) {
    auto it = tracks_.find(track);
    if (it == tracks_.end()) return;
    if (now.known && (now.name_version != it->second.name_version || now.name != it->second.name)) {
        send_track_def(track, now);
        it->second = now;
    }
}

void WireEncoder::forget_track(uint64_t track) {
    flush_track(track);
    pending_.erase(track);
    tracks_.erase(track);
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
    w.str("svkt-cpp 0.1.0");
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
                    if (args_.size() < 255) args_.push_back({0, it});
                    break;
                default: break;
            }
        }
        malformed = pr.malformed();
        if (has_name) name_id = intern(name);
        for (auto& a : args_) a.key = intern(a.item.str);
    }
    uint16_t flags = static_cast<uint16_t>(v.flags & (proto::flags::Truncated | proto::flags::CrossContext));
    if (malformed) flags |= proto::flags::Truncated;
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
                    default:
                        w.u16(0);
                        break;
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
    const uint16_t flags = static_cast<uint16_t>(v.flags & (proto::flags::Truncated | proto::flags::CrossContext));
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
            d = put<uint32_t>(d, 0);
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
