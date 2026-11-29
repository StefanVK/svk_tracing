// save_svkt: re-encode a TraceModel as a multi-stream .svkt file.
#include "model_internal.hpp"

#include <svkt/reader/export.hpp>

#include <algorithm>

namespace svkt::reader {

namespace {

uint64_t to_ticks(int64_t ns) { return ns <= 0 ? 0 : static_cast<uint64_t>(ns); }

// A clock sample is written when its realtime offset moved by more than this from the last one written.
constexpr int64_t kClockKeepNs = 100'000;  // 100 us

int64_t realtime_offset(const ClockSample& c) {
    return sat_sub(static_cast<int64_t>(c.realtime_ns), static_cast<int64_t>(c.monotonic_ns));
}

// The samples of a stream's clock log that save_svkt writes. Kept: the first and the last sample, every sample
// whose realtime offset differs from the last kept one by more than kClockKeepNs, and the sample before it (so a
// wall-clock step stays between the same two samples and the nearest-sample rule of ClockMap::realtime_offset_at
// switches at the same time). Between two kept samples every dropped one is within kClockKeepNs of the earlier,
// so a reloaded wall clock is off by at most 2 * kClockKeepNs (drift); steps are kept exactly.
std::vector<ClockSample> clock_samples_to_save(const ClockMap& clock) {
    std::vector<ClockSample> all;
    all.reserve(clock.size());
    clock.for_each([&](const ClockSample& c) { all.push_back(c); });
    if (all.size() <= 2) return all;
    std::vector<uint8_t> keep(all.size(), 0);
    keep.front() = keep.back() = 1;
    size_t last = 0;
    for (size_t i = 1; i < all.size(); ++i) {
        const int64_t d = sat_sub(realtime_offset(all[i]), realtime_offset(all[last]));
        if (d > kClockKeepNs || d < -kClockKeepNs) {
            keep[i - 1] = keep[i] = 1;
            last = i;
        }
    }
    std::vector<ClockSample> out;
    for (size_t i = 0; i < all.size(); ++i)
        if (keep[i]) out.push_back(all[i]);
    return out;
}

// Accumulates Events messages for one track at a time and writes them to the file.
class EventsOut {
public:
    EventsOut(FileWriter& fw, uint32_t sid) : fw_(fw), sid_(sid) {}
    ~EventsOut() { flush(); }
    proto::Writer& begin(uint64_t track) {
        if (open_ && (track != track_ || buf_.size() >= proto::kEventsSplitSize)) flush();
        if (!open_) {
            buf_.clear();
            proto::Writer w(buf_);
            w.u64(track);
            track_ = track;
            open_ = true;
        }
        return w_;
    }
    void flush() {
        if (!open_) return;
        if (buf_.size() > 8) fw_.write_message(sid_, proto::Msg::Events, buf_);
        open_ = false;
        buf_.clear();
    }
    std::vector<uint8_t>& buf() { return buf_; }

private:
    FileWriter& fw_;
    uint32_t sid_;
    std::vector<uint8_t> buf_;
    proto::Writer w_{buf_};
    uint64_t track_ = 0;
    bool open_ = false;
};

}  // namespace

bool save_svkt(const TraceModel& m, const std::string& path, std::string* error, const SaveOptions& opt) {
    FileWriter fw;
    if (!fw.open(path)) {
        if (error) *error = fw.error();
        return false;
    }
    std::vector<uint32_t> streams = opt.streams;
    if (streams.empty())
        for (uint32_t i = 0; i < m.streams().size(); ++i) streams.push_back(i);

    std::vector<uint8_t> msg;
    auto emit = [&](uint32_t sid, proto::Msg type) {
        fw.write_message(sid, type, msg);
        msg.clear();
    };
    uint32_t out_sid = 0;
    for (uint32_t si : streams) {
        if (si >= m.streams().size()) continue;
        const Stream& s = m.stream(si);
        const uint32_t sid = out_sid++;
        proto::Writer w(msg);

        // Hello (ticks are local ns now).
        w.u16(proto::kVersion);
        w.u32(s.info.minor_revision);
        w.u64(s.info.capabilities);
        w.u32(s.info.pid);
        w.u64(s.info.instance_id);
        w.f64(1.0);
        w.str(s.info.process_name);
        w.str(s.info.host_name);
        w.str(s.info.clock_domain_id);
        w.str(s.info.client_library);
        emit(sid, proto::Msg::Hello);
        if (!s.info.system.empty()) {                            // right after Hello (PROTOCOL 8)
            w.u16(static_cast<uint16_t>(s.info.system.size()));  // <= StreamInfo::kMaxSystemInfo
            for (const auto& [k, v] : s.info.system) {
                w.str(k);
                w.str(v);
            }
            emit(sid, proto::Msg::SystemInfo);
        }

        // The clock log as identity samples (ticks = monotonic ns = the stored time base): the realtime offsets
        // they carry give the wall clock (nearest sample) and the realtime / same-domain alignment, so they must
        // follow wall-clock steps and drift as the producer reported them. Add() kept monotonic_ns strictly
        // increasing with ticks, so the reload accepts every sample. A stream without samples gets none
        // (Hello.ns_per_tick 1 maps ticks 1:1 already, and it reports no wall clock, as before the save).
        for (const ClockSample& c : clock_samples_to_save(s.clock)) {
            w.u64(c.monotonic_ns);
            w.u64(c.monotonic_ns);
            w.u64(c.realtime_ns);
            emit(sid, proto::Msg::ClockSync);
        }
        w.u8(1);
        emit(sid, proto::Msg::HistoryBegin);

        // Mark used strings and locations.
        std::vector<uint8_t> used_str(m.strings().size(), 0), used_loc(m.locs().size(), 0);
        auto mark_str = [&](uint32_t id) {
            if (id < used_str.size()) used_str[id] = 1;
        };
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            auto mark_zone = [&](const Zone& z) {
                mark_str(z.name);
                if (!(z.flags & zflags::FiberSlice) && z.loc < used_loc.size()) used_loc[z.loc] = 1;
            };
            for (const ZoneLane& l : t.lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) mark_zone(z);
            for (const ZoneLane& l : t.overflow_lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) mark_zone(z);
            for (const Zone& z : t.open_zones()) mark_zone(z);
            for (const auto& blk : t.instants().blocks())
                for (const Instant& i : blk) {
                    mark_str(i.name);
                    if (i.loc < used_loc.size()) used_loc[i.loc] = 1;
                }
        }
        for (const auto& blk : s.messages().blocks())
            for (const LogMessage& lm : blk)
                if (lm.loc < used_loc.size()) used_loc[lm.loc] = 1;
        for (const FrameSet& f : s.frame_sets()) mark_str(f.name);
        for (const CounterSeries& c : s.counters()) mark_str(c.name);
        m.for_each_flow_point([&](uint32_t, const FlowPointData& f) {
            if (m.track(f.track).stream == si) mark_str(f.name);
        });
        for (size_t li = 1; li < used_loc.size(); ++li) {
            if (!used_loc[li]) continue;
            const LocInfo& L = m.locs()[li];
            mark_str(L.name);
            mark_str(L.function);
            mark_str(L.file);
        }
        // Arg keys and StrId values are re-defined by text on first use with ids above the model's string table
        // (the payload API resolves them to text). The views point into the model's stable string storage.
        std::unordered_map<std::string_view, uint32_t> extra_ids;
        uint32_t next_extra = static_cast<uint32_t>(m.strings().size());
        auto id_for_text = [&](std::string_view text) -> uint32_t {
            auto it = extra_ids.find(text);
            if (it != extra_ids.end()) return it->second;
            uint32_t id = next_extra++;
            extra_ids.emplace(text, id);
            w.u32(id);
            w.str(text);
            emit(sid, proto::Msg::StringDef);
            return id;
        };

        for (uint32_t id = 1; id < used_str.size(); ++id) {
            if (!used_str[id]) continue;
            w.u32(id);
            w.str(m.str(id));
            emit(sid, proto::Msg::StringDef);
        }
        for (uint32_t li = 1; li < used_loc.size(); ++li) {
            if (!used_loc[li]) continue;
            const LocInfo& L = m.locs()[li];
            w.u32(li);
            w.u32(L.name);
            w.u32(L.function);
            w.u32(L.file);
            w.u32(L.line);
            w.u32(L.color);
            w.u8(L.level);
            emit(sid, proto::Msg::SourceLocDef);
        }
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            if (t.retired()) continue;  // a dead fiber's slot: no data, nothing names it
            w.u64(t.id);
            w.u8(static_cast<uint8_t>(t.kind));
            w.u64(t.os_thread_id);
            w.u64(t.parent_track);
            w.u64(t.t_create == kTimeMin ? 0 : to_ticks(t.t_create));
            w.str(t.name);
            emit(sid, proto::Msg::TrackDef);
            for (const TierRange& tr : t.tier_coverage()) {
                w.u64(t.id);
                w.u8(tr.tier);
                w.u8(tr.min_level);
                w.u64(to_ticks(tr.t_first));
                w.u64(to_ticks(tr.t_last));
                w.u64(tr.discarded);
                emit(sid, proto::Msg::TierCoverage);
            }
        }

        // Encodes the flows / args blocks of a payload into `blocks` and adds the wire flags.
        EventsOut ev(fw, sid);
        std::vector<uint8_t> blocks;
        auto encode_payload = [&](uint32_t ref, uint16_t& flags) {
            blocks.clear();
            if (!ref) return;
            Payload p = m.payload(si, ref);
            proto::Writer bw(blocks);
            if (!p.flows.empty()) {
                flags |= proto::flags::HasFlows;
                bw.u8(static_cast<uint8_t>(std::min<size_t>(p.flows.size(), 255)));
                for (size_t i = 0; i < p.flows.size() && i < 255; ++i) {
                    bw.u8(p.flows[i].first);
                    bw.u64(p.flows[i].second);
                }
            }
            if (!p.args.empty()) {
                flags |= proto::flags::HasArgs;
                std::vector<uint8_t> ab;
                proto::Writer aw(ab);
                aw.u8(static_cast<uint8_t>(std::min<size_t>(p.args.size(), 255)));
                for (size_t i = 0; i < p.args.size() && i < 255; ++i) {
                    const Arg& a = p.args[i];
                    uint32_t key = id_for_text(a.key);
                    aw.u32(key);
                    aw.u8(static_cast<uint8_t>(a.type));
                    switch (a.type) {
                        case proto::ArgType::I64:
                            aw.u16(8);
                            aw.i64(a.i);
                            break;
                        case proto::ArgType::U64:
                            aw.u16(8);
                            aw.u64(a.u);
                            break;
                        case proto::ArgType::F64:
                            aw.u16(8);
                            aw.f64(a.f);
                            break;
                        case proto::ArgType::Bool:
                            aw.u16(1);
                            aw.u8(a.b ? 1 : 0);
                            break;
                        case proto::ArgType::StrInline: {
                            size_t n = proto::Writer::utf8_truncate_len(a.s, proto::kMaxTextBytes);
                            aw.u16(static_cast<uint16_t>(n));
                            aw.bytes(a.s.data(), n);
                            break;
                        }
                        case proto::ArgType::StrId:
                            aw.u16(4);
                            aw.u32(id_for_text(a.s));
                            break;
                    }
                }
                if (ab.size() > 0xFFFF) ab.resize(1), ab[0] = 0;  // cannot happen for wire-sized input
                bw.u16(static_cast<uint16_t>(ab.size()));
                bw.bytes(ab.data(), ab.size());
            }
        };
        auto write_zone = [&](const Track& t, const Zone& z) {
            if (z.flags & zflags::FiberSlice) {
                proto::Writer& rw = ev.begin(t.id);
                size_t tok = rw.begin_record(proto::Rec::FiberSlice);
                rw.u64(z.loc < m.tracks().size() ? m.track(z.loc).id : 0);
                rw.u16(z.depth);
                rw.u64(to_ticks(z.begin));
                rw.u64(to_ticks(z.end));
                rw.end_record(tok);
                return;
            }
            uint16_t flags = static_cast<uint16_t>((z.flags & (zflags::Truncated | zflags::CrossContext)) |
                                                   proto::severity_to_flags(z.severity()));
            encode_payload(z.payload, flags);  // may emit StringDefs: must happen before begin()
            proto::Writer& rw = ev.begin(t.id);
            size_t tok = rw.begin_record(proto::Rec::Zone);
            rw.u8(z.level);
            rw.u16(z.depth);
            rw.u16(flags);
            rw.u32(z.loc);
            rw.u32(z.name);
            rw.u64(to_ticks(z.begin));
            rw.u64(to_ticks(z.end));
            rw.bytes(blocks.data(), blocks.size());
            rw.end_record(tok);
        };
        // StringDefs emitted by id_for_text while an Events message is buffered are written before that Events
        // message, i.e. definitions precede their first use.
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            for (const ZoneLane& l : t.lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) write_zone(t, z);
            for (const ZoneLane& l : t.overflow_lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) write_zone(t, z);
            for (const auto& blk : t.instants().blocks()) {
                for (const Instant& i : blk) {
                    uint16_t flags =
                        static_cast<uint16_t>((i.flags & zflags::Truncated) | proto::severity_to_flags(i.severity()));
                    encode_payload(i.payload, flags);
                    proto::Writer& rw = ev.begin(t.id);
                    size_t tok = rw.begin_record(proto::Rec::Instant);
                    rw.u8(i.level);
                    rw.u16(flags);
                    rw.u32(i.loc);
                    rw.u32(i.name);
                    rw.u64(to_ticks(i.t));
                    rw.bytes(blocks.data(), blocks.size());
                    rw.end_record(tok);
                }
            }
            for (const auto& blk : t.flow_points().blocks()) {
                for (const FlowIndexEntry& e : blk) {
                    const FlowPointData* fp = m.flow_point(e.point);
                    if (!fp) continue;
                    const FlowPointData& f = *fp;
                    if (f.bound != 0) continue;  // zone/instant-bound points are inside their record's flows block
                    proto::Writer& rw = ev.begin(t.id);
                    size_t tok = rw.begin_record(proto::Rec::Flow);
                    rw.u8(f.phase);
                    rw.u8(f.level);
                    rw.u16(proto::severity_to_flags(f.severity()));
                    rw.u16(f.depth);
                    rw.u64(f.flow_id);
                    rw.u32(f.name);
                    rw.u64(to_ticks(f.t));
                    rw.end_record(tok);
                }
            }
            if (!t.open_zones().empty()) {
                ev.flush();  // an OpenZone set must start a fresh Events message
                proto::Writer& rw2 = ev.begin(t.id);
                for (const Zone& z : t.open_zones()) {
                    size_t tok = rw2.begin_record(proto::Rec::OpenZone);
                    rw2.u8(z.level);
                    rw2.u16(z.depth);
                    rw2.u32(z.loc);
                    rw2.u32(z.name);
                    rw2.u64(to_ticks(z.begin));
                    rw2.end_record(tok);
                }
                ev.flush();
            }
        }
        for (const auto& blk : s.messages().blocks()) {
            for (const LogMessage& lm : blk) {
                proto::Writer& rw = ev.begin(m.track(lm.track).id);
                size_t tok = rw.begin_record(proto::Rec::Message);
                rw.u8(lm.level);
                rw.u16(static_cast<uint16_t>((lm.flags & zflags::Truncated) | proto::severity_to_flags(lm.severity())));
                rw.u32(lm.loc);
                rw.u32(lm.color);
                rw.u64(to_ticks(lm.t));
                rw.str(m.message_text(si, lm), proto::kMaxTextBytes);
                rw.end_record(tok);
            }
        }
        for (const FrameSet& fset : s.frame_sets()) {
            for (const auto& blk : fset.marks.blocks()) {
                for (const FrameMark& fm : blk) {
                    proto::Writer& rw = ev.begin(m.track(fm.track).id);
                    size_t tok = rw.begin_record(proto::Rec::Frame);
                    rw.u8(fm.level);
                    rw.u16(proto::severity_to_flags(fm.severity()));
                    rw.u32(0);
                    rw.u32(fset.name);
                    rw.u64(to_ticks(fm.t));
                    rw.end_record(tok);
                }
            }
        }
        for (const CounterSeries& c : s.counters()) {
            for (const auto& blk : c.samples().blocks()) {
                for (const CounterSample& cs : blk) {
                    proto::Writer& rw = ev.begin(m.track(cs.track).id);  // the thread that recorded the sample
                    size_t tok = rw.begin_record(proto::Rec::Counter);
                    rw.u8(cs.level);
                    rw.u16(proto::severity_to_flags(cs.severity()));
                    rw.u32(0);
                    rw.u32(c.name);
                    rw.u64(to_ticks(cs.t));
                    rw.f64(cs.v);
                    rw.end_record(tok);
                }
            }
        }
        ev.flush();
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            for (const DroppedRange& d : t.dropped()) {
                w.u64(t.id);
                w.u64(d.count);
                w.u64(d.t_from == kTimeMin ? 0 : to_ticks(d.t_from));
                w.u64(d.t_to == kTimeMax ? 0 : to_ticks(d.t_to));
                emit(sid, proto::Msg::Dropped);
            }
            if ((t.ended || t.t_end != kTimeMax) && !t.retired()) {
                w.u64(t.id);
                w.u64(t.t_end != kTimeMax ? to_ticks(t.t_end) : 0);  // 0 = ended at an unknown time
                emit(sid, proto::Msg::TrackEnd);
            }
        }
        emit(sid, proto::Msg::HistoryEnd);
        w.u8(static_cast<uint8_t>(s.alignment.method));
        w.i64(s.alignment.offset_ns);
        w.u64(s.alignment.rtt_ns);
        emit(sid, proto::Msg::StreamAlignment);
        if (s.user_offset_ns != 0) {
            w.i64(s.user_offset_ns);
            emit(sid, proto::Msg::TimeOffset);
        }
    }
    if (!fw.close()) {
        if (error) *error = fw.error();
        return false;
    }
    return true;
}

}  // namespace svkt::reader
