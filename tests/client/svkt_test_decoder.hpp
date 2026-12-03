// Test-only strict decoder for single/multi-stream .svkt files (PROTOCOL 4, 5, 8), built on
// svkt::proto::Reader. Any structural inconsistency is reported in File::errors.
#pragma once

#include <svkt/protocol.hpp>

#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace svkt_test {

using svkt::proto::Reader;

// Severity of a record (PROTOCOL 5.1: bits 4-5 of the record flags; 0 Info, 1 Warning, 2 Error, 3
// reserved). Decoded here from the raw bits, independently of protocol.hpp's helpers.
inline uint8_t severity_of(uint16_t flags) { return static_cast<uint8_t>((flags >> 4) & 3u); }

struct Arg {
    uint32_t key = 0;
    uint8_t type = 0;
    uint64_t u = 0;
    double f = 0;
    std::string s;
};
struct FlowPt {
    uint8_t phase;
    uint64_t id;
};
struct Zone {
    uint64_t track = 0;
    uint8_t level = 0, severity = 0;
    uint16_t depth = 0, flags = 0;
    uint32_t loc = 0, name_id = 0;
    uint64_t t0 = 0, t1 = 0;
    std::vector<FlowPt> flows;
    std::vector<Arg> args;
};
struct Instant {
    uint64_t track = 0;
    uint8_t level = 0, severity = 0;
    uint16_t flags = 0;
    uint32_t loc = 0, name_id = 0;
    uint64_t t = 0;
    std::vector<FlowPt> flows;
    std::vector<Arg> args;
};
struct Counter {
    uint64_t track = 0;
    uint8_t level = 0, severity = 0;
    uint16_t flags = 0;
    uint32_t loc = 0, name_id = 0;
    uint64_t t = 0;
    double value = 0;
};
struct Message {
    uint64_t track = 0;
    uint8_t level = 0, severity = 0;
    uint16_t flags = 0;
    uint32_t loc = 0, color = 0;
    uint64_t t = 0;
    std::string text;
};
struct Frame {
    uint64_t track = 0;
    uint8_t level = 0, severity = 0;
    uint16_t flags = 0;
    uint32_t loc = 0, name_id = 0;
    uint64_t t = 0;
};
struct FlowRec {
    uint64_t track = 0;
    uint8_t phase = 0, level = 0, severity = 0;
    uint16_t flags = 0, depth = 0;
    uint64_t id = 0;
    uint32_t name_id = 0;
    uint64_t t = 0;
};
struct Slice {
    uint64_t track = 0, fiber = 0;
    uint16_t depth = 0;
    uint64_t t0 = 0, t1 = 0;
};
struct OpenZone {
    uint64_t track = 0;
    uint8_t level = 0;
    uint16_t depth = 0;
    uint32_t loc = 0, name_id = 0;
    uint64_t t0 = 0;
};
struct LocDef {
    uint32_t name = 0, function = 0, file = 0, line = 0, color = 0;
    uint8_t level = 0;
};
struct TrackDef {
    uint8_t kind = 0;
    uint64_t os_tid = 0, parent = 0, t_create = 0;
    std::string name;
};
struct Coverage {
    uint64_t src;
    uint8_t tier, min_level;
    uint64_t t_first, t_last, discarded;
};
struct Hello {
    uint16_t version = 0;
    uint32_t minor = 0;
    uint64_t caps = 0;
    uint32_t pid = 0;
    uint64_t instance = 0;
    double ns_per_tick = 0;
    std::string process, host, domain, lib;
};
struct ClockSync {
    uint64_t ticks, mono, real;
};
struct DroppedMsg {
    uint64_t src, count, t_from, t_to;
};
struct PongMsg {
    uint64_t token, consumer_ns, ticks, mono, real;
};
struct ResponseMsg {
    uint32_t request_id;
    uint8_t status;
    std::string message;
};
struct ErrorMsg {
    uint32_t code;
    std::string message;
};
struct AuthRequestMsg {  // PROTOCOL 3.3 (producer -> consumer, live streams only)
    uint8_t nonce[32] = {};
    std::vector<uint8_t> methods;
};

struct File {
    std::vector<std::string> errors;
    bool has_hello = false, history_begin = false, history_end = false;
    uint8_t history_reason = 0xFF;
    Hello hello;
    bool has_system_info = false;
    size_t system_info_count = 0;  // SystemInfo messages received (each replaces the previous one)
    std::vector<std::pair<std::string, std::string>> system_info;  // SystemInfo entries in message order
    std::vector<ClockSync> clocks;
    std::map<uint32_t, std::string> strings;
    std::map<uint32_t, LocDef> locs;
    std::map<uint64_t, TrackDef> tracks;
    std::vector<Coverage> coverage;
    std::map<uint64_t, uint64_t> track_end;
    std::map<uint64_t, size_t> track_end_count;  // TrackEnd messages per track
    // Events messages on a thread track, or Dropped for a source thread, after that track's TrackEnd (PROTOCOL 4:
    // TrackEnd follows the track's records; only fibers may legitimately have late records).
    size_t thread_data_after_end = 0;
    std::vector<Zone> zones;
    std::vector<Instant> instants;
    std::vector<Counter> counters;
    std::vector<Message> messages;
    std::vector<Frame> frames;
    std::vector<FlowRec> flows;
    std::vector<Slice> slices;
    std::vector<OpenZone> open_zones;
    std::vector<uint64_t> empty_open_sets;  // tracks of Events messages without records (PROTOCOL 5.1 empty set)
    size_t events_messages = 0;
    size_t max_events_message = 0;
    size_t undefined_refs = 0;  // ids referenced before their definition
    // live-stream messages (PROTOCOL 4)
    std::vector<DroppedMsg> dropped;
    std::vector<PongMsg> pongs;
    std::vector<ResponseMsg> responses;
    std::vector<ErrorMsg> error_msgs;
    std::vector<AuthRequestMsg> auth_requests;
    std::vector<uint8_t> msg_types;  // first 100000 message types in arrival order
    size_t message_count = 0;
    size_t trackdefs_received = 0;  // TrackDef messages (incl. re-sends)
    bool goodbye = false;

    std::string str(uint32_t id) const {
        auto it = strings.find(id);
        return it == strings.end() ? std::string() : it->second;
    }
    std::string loc_name(uint32_t loc) const {
        auto it = locs.find(loc);
        return it == locs.end() ? std::string() : str(it->second.name);
    }
    template <class R>
    std::string name_of(const R& r) const {
        return r.name_id ? str(r.name_id) : loc_name(r.loc);
    }
    std::string track_name(uint64_t t) const {
        auto it = tracks.find(t);
        return it == tracks.end() ? std::string() : it->second.name;
    }
    const Arg* arg(const std::vector<Arg>& args, const std::string& key) const {
        for (const auto& a : args)
            if (str(a.key) == key) return &a;
        return nullptr;
    }
};

namespace detail {

inline bool read_flows(Reader& r, std::vector<FlowPt>& out) {
    uint8_t n = r.u8();
    for (uint8_t i = 0; i < n; ++i) {
        FlowPt f;
        f.phase = r.u8();
        f.id = r.u64();
        out.push_back(f);
    }
    return r.ok();
}

inline bool read_args(Reader& r, std::vector<Arg>& out, File& f) {
    uint16_t bs = r.u16();
    Reader b = r.sub(bs);
    uint8_t n = b.u8();
    for (uint8_t i = 0; i < n; ++i) {
        Arg a;
        a.key = b.u32();
        a.type = b.u8();
        uint16_t vs = b.u16();
        Reader v = b.sub(vs);
        if (!f.strings.count(a.key)) ++f.undefined_refs;
        switch (a.type) {
            case 1:
            case 2: a.u = v.u64(); break;
            case 3: a.f = v.f64(); break;
            case 4: a.u = v.u8(); break;
            case 5: a.s.assign(reinterpret_cast<const char*>(v.data()), vs); break;
            case 6: a.u = v.u32(); break;
            default: break;
        }
        out.push_back(std::move(a));
    }
    if (!b.ok() || !b.empty()) return false;
    return r.ok();
}

inline void check_loc(File& f, uint32_t loc) {
    if (loc && !f.locs.count(loc)) ++f.undefined_refs;
}
inline void check_str(File& f, uint32_t id) {
    if (id && !f.strings.count(id)) ++f.undefined_refs;
}
// The C++ client never sends the reserved severity 3.
inline uint8_t read_severity(File& f, uint16_t flags) {
    const uint8_t s = severity_of(flags);
    if (s == 3) f.errors.push_back("reserved severity 3 in record flags");
    return s;
}

// A thread track (TrackDef kind 0) that already got its TrackEnd.
inline bool thread_track_ended(const File& f, uint64_t track) {
    auto it = f.tracks.find(track);
    return it != f.tracks.end() && it->second.kind == 0 && f.track_end.count(track);
}

inline void decode_events(File& f, Reader& m) {
    uint64_t track = m.u64();
    if (!f.tracks.count(track)) ++f.undefined_refs;
    if (thread_track_ended(f, track)) ++f.thread_data_after_end;
    ++f.events_messages;
    if (m.ok() && m.empty()) f.empty_open_sets.push_back(track);
    while (m.ok() && !m.empty()) {
        uint8_t kind = m.u8();
        uint16_t bs = m.u16();
        Reader b = m.sub(bs);
        if (!m.ok()) {
            f.errors.push_back("record overruns Events message");
            return;
        }
        bool ok = true;
        switch (kind) {
            case 1: {
                Zone z;
                z.track = track;
                z.level = b.u8();
                z.depth = b.u16();
                z.flags = b.u16();
                z.severity = read_severity(f, z.flags);
                z.loc = b.u32();
                z.name_id = b.u32();
                z.t0 = b.u64();
                z.t1 = b.u64();
                if (z.flags & svkt::proto::flags::HasFlows) ok = read_flows(b, z.flows);
                if (ok && (z.flags & svkt::proto::flags::HasArgs)) ok = read_args(b, z.args, f);
                check_loc(f, z.loc);
                check_str(f, z.name_id);
                f.zones.push_back(std::move(z));
                break;
            }
            case 2: {
                Instant z;
                z.track = track;
                z.level = b.u8();
                z.flags = b.u16();
                z.severity = read_severity(f, z.flags);
                z.loc = b.u32();
                z.name_id = b.u32();
                z.t = b.u64();
                if (z.flags & svkt::proto::flags::HasFlows) ok = read_flows(b, z.flows);
                if (ok && (z.flags & svkt::proto::flags::HasArgs)) ok = read_args(b, z.args, f);
                check_loc(f, z.loc);
                check_str(f, z.name_id);
                f.instants.push_back(std::move(z));
                break;
            }
            case 3: {
                Counter c;
                c.track = track;
                c.level = b.u8();
                c.flags = b.u16();
                c.severity = read_severity(f, c.flags);
                c.loc = b.u32();
                c.name_id = b.u32();
                c.t = b.u64();
                c.value = b.f64();
                check_loc(f, c.loc);
                check_str(f, c.name_id);
                f.counters.push_back(c);
                break;
            }
            case 4: {
                Message msg;
                msg.track = track;
                msg.level = b.u8();
                msg.flags = b.u16();
                msg.severity = read_severity(f, msg.flags);
                msg.loc = b.u32();
                msg.color = b.u32();
                msg.t = b.u64();
                msg.text = std::string(b.str());
                check_loc(f, msg.loc);
                f.messages.push_back(std::move(msg));
                break;
            }
            case 5: {
                Frame fr;
                fr.track = track;
                fr.level = b.u8();
                fr.flags = b.u16();
                fr.severity = read_severity(f, fr.flags);
                fr.loc = b.u32();
                fr.name_id = b.u32();
                fr.t = b.u64();
                check_loc(f, fr.loc);
                f.frames.push_back(fr);
                break;
            }
            case 6: {
                FlowRec fl;
                fl.track = track;
                fl.phase = b.u8();
                fl.level = b.u8();
                fl.flags = b.u16();
                fl.severity = read_severity(f, fl.flags);
                fl.depth = b.u16();
                fl.id = b.u64();
                fl.name_id = b.u32();
                fl.t = b.u64();
                check_str(f, fl.name_id);
                f.flows.push_back(fl);
                break;
            }
            case 7: {
                Slice s;
                s.track = track;
                s.fiber = b.u64();
                s.depth = b.u16();
                s.t0 = b.u64();
                s.t1 = b.u64();
                if (!f.tracks.count(s.fiber)) ++f.undefined_refs;
                f.slices.push_back(s);
                break;
            }
            case 8: {
                OpenZone o;
                o.track = track;
                o.level = b.u8();
                o.depth = b.u16();
                o.loc = b.u32();
                o.name_id = b.u32();
                o.t0 = b.u64();
                check_loc(f, o.loc);
                f.open_zones.push_back(o);
                break;
            }
            default: f.errors.push_back("unknown record kind " + std::to_string(kind)); break;
        }
        if (!ok || !b.ok()) f.errors.push_back("malformed record kind " + std::to_string(kind));
        else if (!b.empty()) f.errors.push_back("trailing bytes in record kind " + std::to_string(kind));
    }
}

}  // namespace detail

// Decodes one framed message body (type byte + payload, `size` bytes) into f.
inline void decode_message(File& f, Reader& m, uint32_t size) {
    uint8_t type = m.u8();
    ++f.message_count;
    if (f.msg_types.size() < 100000) f.msg_types.push_back(type);
    switch (static_cast<svkt::proto::Msg>(type)) {
        case svkt::proto::Msg::Hello:
            f.has_hello = true;
            f.hello.version = m.u16();
            f.hello.minor = m.u32();
            f.hello.caps = m.u64();
            f.hello.pid = m.u32();
            f.hello.instance = m.u64();
            f.hello.ns_per_tick = m.f64();
            f.hello.process = std::string(m.str());
            f.hello.host = std::string(m.str());
            f.hello.domain = std::string(m.str());
            f.hello.lib = std::string(m.str());
            break;
        case svkt::proto::Msg::SystemInfo: {
            f.has_system_info = true;
            ++f.system_info_count;
            f.system_info.clear();  // replaces an earlier one (PROTOCOL 4)
            const uint16_t n = m.u16();
            for (uint16_t i = 0; i < n && m.ok(); ++i) {
                std::string k(m.str());
                std::string v(m.str());
                if (m.ok()) f.system_info.emplace_back(std::move(k), std::move(v));
            }
            if (!m.ok()) f.errors.push_back("truncated SystemInfo");
            break;
        }
        case svkt::proto::Msg::ClockSync: {
            ClockSync c;
            c.ticks = m.u64();
            c.mono = m.u64();
            c.real = m.u64();
            f.clocks.push_back(c);
            break;
        }
        case svkt::proto::Msg::StringDef: {
            uint32_t id = m.u32();
            f.strings[id] = std::string(m.str());
            break;
        }
        case svkt::proto::Msg::SourceLocDef: {
            uint32_t id = m.u32();
            LocDef d;
            d.name = m.u32();
            d.function = m.u32();
            d.file = m.u32();
            d.line = m.u32();
            d.color = m.u32();
            d.level = m.u8();
            detail::check_str(f, d.name);
            detail::check_str(f, d.function);
            detail::check_str(f, d.file);
            f.locs[id] = d;
            break;
        }
        case svkt::proto::Msg::TrackDef: {
            uint64_t id = m.u64();
            TrackDef d;
            d.kind = m.u8();
            d.os_tid = m.u64();
            d.parent = m.u64();
            d.t_create = m.u64();
            d.name = std::string(m.str());
            f.tracks[id] = d;
            ++f.trackdefs_received;
            break;
        }
        case svkt::proto::Msg::Events:
            f.max_events_message = std::max<size_t>(f.max_events_message, size);
            detail::decode_events(f, m);
            break;
        case svkt::proto::Msg::HistoryBegin:
            f.history_begin = true;
            f.history_reason = m.u8();
            break;
        case svkt::proto::Msg::HistoryEnd: f.history_end = true; break;
        case svkt::proto::Msg::TrackEnd: {
            uint64_t t = m.u64();
            f.track_end[t] = m.u64();
            ++f.track_end_count[t];
            break;
        }
        case svkt::proto::Msg::TierCoverage: {
            Coverage c;
            c.src = m.u64();
            c.tier = m.u8();
            c.min_level = m.u8();
            c.t_first = m.u64();
            c.t_last = m.u64();
            c.discarded = m.u64();
            f.coverage.push_back(c);
            break;
        }
        case svkt::proto::Msg::Dropped: {
            DroppedMsg d;
            d.src = m.u64();
            d.count = m.u64();
            d.t_from = m.u64();
            d.t_to = m.u64();
            if (!f.tracks.count(d.src)) ++f.undefined_refs;
            if (detail::thread_track_ended(f, d.src)) ++f.thread_data_after_end;
            f.dropped.push_back(d);
            break;
        }
        case svkt::proto::Msg::Pong: {
            PongMsg p;
            p.token = m.u64();
            p.consumer_ns = m.u64();
            p.ticks = m.u64();
            p.mono = m.u64();
            p.real = m.u64();
            f.pongs.push_back(p);
            break;
        }
        case svkt::proto::Msg::Response: {
            ResponseMsg rm;
            rm.request_id = m.u32();
            rm.status = m.u8();
            rm.message = std::string(m.str());
            f.responses.push_back(std::move(rm));
            break;
        }
        case svkt::proto::Msg::Error: {
            ErrorMsg e;
            e.code = m.u32();
            e.message = std::string(m.str());
            f.error_msgs.push_back(std::move(e));
            break;
        }
        case svkt::proto::Msg::Goodbye: f.goodbye = true; break;
        case svkt::proto::Msg::AuthRequest: {
            // nonce[32], u8 method_count, u8 methods[method_count]; trailing bytes ignored
            AuthRequestMsg a;
            for (uint8_t& b : a.nonce) b = m.u8();
            const uint8_t n = m.u8();
            if (m.ok() && m.remaining() < n) {
                f.errors.push_back("truncated AuthRequest (method_count beyond the payload)");
                break;
            }
            for (uint8_t i = 0; i < n && m.ok(); ++i) a.methods.push_back(m.u8());
            if (m.ok()) f.auth_requests.push_back(std::move(a));
            break;
        }
        default: break;  // unknown/other types are skipped
    }
    if (!m.ok()) f.errors.push_back("malformed message type " + std::to_string(type));
}

inline File decode_bytes(const std::vector<uint8_t>& bytes) {
    File f;
    if (bytes.size() < svkt::proto::kFileHeaderSize || std::memcmp(bytes.data(), svkt::proto::kFileMagic, 8) != 0) {
        f.errors.push_back("bad file header");
        return f;
    }
    Reader r(bytes.data() + svkt::proto::kFileHeaderSize, bytes.size() - svkt::proto::kFileHeaderSize);
    while (!r.empty()) {
        uint32_t stream = r.u32();
        uint32_t size = r.u32();
        if (!r.ok() || size == 0 || size > r.remaining()) {
            f.errors.push_back("truncated/invalid message frame");
            break;
        }
        if (stream != 0) f.errors.push_back("unexpected stream id");
        Reader m = r.sub(size);
        decode_message(f, m, size);
    }
    if (!r.ok()) f.errors.push_back("reader underflow");
    return f;
}

inline std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

inline File load(const std::string& path) { return decode_bytes(read_file(path)); }

}  // namespace svkt_test
