#include <svkt/reader/decoder.hpp>

#include <algorithm>

namespace svkt::reader {

using proto::Reader;

namespace {

// Parses the optional flows and args blocks that trail Zone / Instant bodies.
// Returns false if a declared block is malformed.
bool parse_trailing_blocks(Reader& r, uint16_t flags, FlowsView& flows, ArgsView& args) {
    if (flags & proto::flags::HasFlows) {
        uint8_t count = r.u8();
        size_t bytes = size_t(count) * 9;
        if (!r.ok() || r.remaining() < bytes) return false;
        flows = FlowsView(r.data(), bytes);
        r.skip(bytes);
    }
    if (flags & proto::flags::HasArgs) {
        uint16_t block = r.u16();
        if (!r.ok() || r.remaining() < block || block < 1) return false;
        const uint8_t* p = r.data();
        uint8_t count = p[0];
        args = ArgsView(p + 1, block - 1u, count);
        r.skip(block);
    }
    return r.ok();
}

}  // namespace

bool decode_event_records(uint64_t track, const uint8_t* data, size_t size, DecodeHandler& h) {
    Reader r(data, size);
    constexpr uint8_t kEvents = static_cast<uint8_t>(proto::Msg::Events);
    bool all_ok = true;
    while (!r.empty()) {
        uint8_t kind = r.u8();
        uint16_t body_size = r.u16();
        if (!r.ok() || r.remaining() < body_size) {
            // Truncated record header/body: the rest of the message cannot be parsed.
            h.on_malformed(kEvents, "truncated record");
            return false;
        }
        Reader b = r.sub(body_size);
        switch (static_cast<proto::Rec>(kind)) {
            case proto::Rec::Zone: {
                ZoneRec z;
                z.level = b.u8();
                z.depth = b.u16();
                z.flags = b.u16();
                z.loc_id = b.u32();
                z.name_id = b.u32();
                z.t_begin = b.u64();
                z.t_end = b.u64();
                z.severity = record_severity(z.flags);
                if (!b.ok() || !parse_trailing_blocks(b, z.flags, z.flows, z.args)) {
                    h.on_malformed(kEvents, "malformed Zone record");
                    all_ok = false;
                    break;
                }
                h.on_zone(track, z);
                break;
            }
            case proto::Rec::Instant: {
                InstantRec e;
                e.level = b.u8();
                e.flags = b.u16();
                e.loc_id = b.u32();
                e.name_id = b.u32();
                e.t = b.u64();
                e.severity = record_severity(e.flags);
                if (!b.ok() || !parse_trailing_blocks(b, e.flags, e.flows, e.args)) {
                    h.on_malformed(kEvents, "malformed Instant record");
                    all_ok = false;
                    break;
                }
                h.on_instant(track, e);
                break;
            }
            case proto::Rec::Counter: {
                CounterRec c;
                c.level = b.u8();
                c.flags = b.u16();
                c.loc_id = b.u32();
                c.name_id = b.u32();
                c.t = b.u64();
                c.value = b.f64();
                c.severity = record_severity(c.flags);
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed Counter record");
                    all_ok = false;
                    break;
                }
                h.on_counter(track, c);
                break;
            }
            case proto::Rec::Message: {
                MessageRec m;
                m.level = b.u8();
                m.flags = b.u16();
                m.loc_id = b.u32();
                m.color = b.u32();
                m.t = b.u64();
                m.text = b.str();
                m.severity = record_severity(m.flags);
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed Message record");
                    all_ok = false;
                    break;
                }
                h.on_message(track, m);
                break;
            }
            case proto::Rec::Frame: {
                FrameRec f;
                f.level = b.u8();
                f.flags = b.u16();
                f.loc_id = b.u32();
                f.name_id = b.u32();
                f.t = b.u64();
                f.severity = record_severity(f.flags);
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed Frame record");
                    all_ok = false;
                    break;
                }
                h.on_frame(track, f);
                break;
            }
            case proto::Rec::Flow: {
                FlowRec f;
                f.phase = b.u8();
                f.level = b.u8();
                f.flags = b.u16();
                f.depth = b.u16();
                f.flow_id = b.u64();
                f.name_id = b.u32();
                f.t = b.u64();
                f.severity = record_severity(f.flags);
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed Flow record");
                    all_ok = false;
                    break;
                }
                h.on_flow(track, f);
                break;
            }
            case proto::Rec::FiberSlice: {
                FiberSliceRec f;
                f.fiber_track = b.u64();
                f.depth = b.u16();
                f.t_begin = b.u64();
                f.t_end = b.u64();
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed FiberSlice record");
                    all_ok = false;
                    break;
                }
                h.on_fiber_slice(track, f);
                break;
            }
            case proto::Rec::OpenZone: {
                OpenZoneRec o;
                o.level = b.u8();
                o.depth = b.u16();
                o.loc_id = b.u32();
                o.name_id = b.u32();
                o.t_begin = b.u64();
                if (!b.ok()) {
                    h.on_malformed(kEvents, "malformed OpenZone record");
                    all_ok = false;
                    break;
                }
                h.on_open_zone(track, o);
                break;
            }
            default:
                // Unknown kinds are skipped (body_size lets us do that).
                h.on_unknown_record(track, kind);
                break;
        }
    }
    return all_ok;
}

bool decode_message(uint8_t type, const uint8_t* payload, size_t size, DecodeHandler& h) {
    Reader r(payload, size);
    auto bad = [&](const char* what) {
        h.on_malformed(type, what);
        return false;
    };
    switch (static_cast<proto::Msg>(type)) {
        case proto::Msg::Hello: {
            HelloMsg m;
            m.protocol_version = r.u16();
            m.minor_revision = r.u32();
            m.capabilities = r.u64();
            m.pid = r.u32();
            m.instance_id = r.u64();
            m.ns_per_tick = r.f64();
            m.process_name = r.str();
            m.host_name = r.str();
            m.clock_domain_id = r.str();
            m.client_library = r.str();
            if (!r.ok()) return bad("truncated Hello");
            h.on_hello(m);
            return true;
        }
        case proto::Msg::SystemInfo: {
            SystemInfoMsg m;
            const uint16_t n = r.u16();
            m.entries.reserve(std::min<size_t>(n, r.remaining() / 4));  // each entry takes at least 4 bytes
            for (uint16_t i = 0; i < n && r.ok(); ++i) {
                const std::string_view k = r.str();
                const std::string_view v = r.str();
                if (r.ok()) m.entries.emplace_back(k, v);
            }
            if (!r.ok()) return bad("truncated SystemInfo");
            h.on_system_info(m);
            return true;
        }
        case proto::Msg::ClockSync: {
            ClockSyncMsg m;
            m.ticks = r.u64();
            m.monotonic_ns = r.u64();
            m.realtime_ns = r.u64();
            if (!r.ok()) return bad("truncated ClockSync");
            h.on_clock_sync(m);
            return true;
        }
        case proto::Msg::StringDef: {
            uint32_t id = r.u32();
            std::string_view s = r.str();
            if (!r.ok()) return bad("truncated StringDef");
            h.on_string_def(id, s);
            return true;
        }
        case proto::Msg::SourceLocDef: {
            SourceLocDefMsg m;
            m.id = r.u32();
            m.name_str = r.u32();
            m.function_str = r.u32();
            m.file_str = r.u32();
            m.line = r.u32();
            m.color = r.u32();
            m.level = r.u8();
            if (!r.ok()) return bad("truncated SourceLocDef");
            h.on_source_loc_def(m);
            return true;
        }
        case proto::Msg::TrackDef: {
            TrackDefMsg m;
            m.track_id = r.u64();
            m.track_kind = r.u8();
            m.os_thread_id = r.u64();
            m.parent_track = r.u64();
            m.t_create = r.u64();
            m.name = r.str();
            if (!r.ok()) return bad("truncated TrackDef");
            h.on_track_def(m);
            return true;
        }
        case proto::Msg::Events: {
            uint64_t track = r.u64();
            if (!r.ok()) return bad("truncated Events");
            h.on_events_begin(track);
            if (r.remaining() == 0) h.on_events_empty(track);
            bool ok = decode_event_records(track, r.data(), r.remaining(), h);
            h.on_events_end(track);
            return ok;
        }
        case proto::Msg::Dropped: {
            DroppedMsg m;
            m.source_track = r.u64();
            m.count = r.u64();
            m.t_from = r.u64();
            m.t_to = r.u64();
            if (!r.ok()) return bad("truncated Dropped");
            h.on_dropped(m);
            return true;
        }
        case proto::Msg::HistoryBegin: {
            uint8_t reason = r.u8();
            if (!r.ok()) return bad("truncated HistoryBegin");
            h.on_history_begin(reason);
            return true;
        }
        case proto::Msg::HistoryEnd: h.on_history_end(); return true;
        case proto::Msg::TrackEnd: {
            TrackEndMsg m;
            m.track_id = r.u64();
            m.t = r.u64();
            if (!r.ok()) return bad("truncated TrackEnd");
            h.on_track_end(m);
            return true;
        }
        case proto::Msg::Pong: {
            PongMsg m;
            m.token = r.u64();
            m.consumer_ns = r.u64();
            m.ticks = r.u64();
            m.monotonic_ns = r.u64();
            m.realtime_ns = r.u64();
            if (!r.ok()) return bad("truncated Pong");
            h.on_pong(m);
            return true;
        }
        case proto::Msg::Response: {
            ResponseMsg m;
            m.request_id = r.u32();
            m.status = r.u8();
            m.message = r.str();
            if (!r.ok()) return bad("truncated Response");
            h.on_response(m);
            return true;
        }
        case proto::Msg::Goodbye: h.on_goodbye(); return true;
        case proto::Msg::Error: {
            ErrorMsg m;
            m.code = r.u32();
            m.message = r.str();
            if (!r.ok()) return bad("truncated Error");
            h.on_error(m);
            return true;
        }
        case proto::Msg::TierCoverage: {
            TierCoverageMsg m;
            m.source_track = r.u64();
            m.tier = r.u8();
            m.min_level = r.u8();
            m.t_first = r.u64();
            m.t_last = r.u64();
            m.discarded = r.u64();
            if (!r.ok()) return bad("truncated TierCoverage");
            h.on_tier_coverage(m);
            return true;
        }
        case proto::Msg::TimeOffset: {
            int64_t off = r.i64();
            if (!r.ok()) return bad("truncated TimeOffset");
            h.on_time_offset(off);
            return true;
        }
        case proto::Msg::StreamAlignment: {
            StreamAlignmentMsg m;
            m.method = r.u8();
            m.offset_ns = r.i64();
            m.rtt_ns = r.u64();
            if (!r.ok()) return bad("truncated StreamAlignment");
            h.on_stream_alignment(m);
            return true;
        }
        case proto::Msg::Ping: {
            PingMsg m;
            m.token = r.u64();
            m.consumer_ns = r.u64();
            if (!r.ok()) return bad("truncated Ping");
            h.on_ping(m);
            return true;
        }
        case proto::Msg::SaveRequest: {
            SaveRequestMsg m;
            m.request_id = r.u32();
            m.format = r.u8();
            m.tag = r.str();
            if (!r.ok()) return bad("truncated SaveRequest");
            h.on_save_request(m);
            return true;
        }
        case proto::Msg::SetStreamLevel: {
            uint8_t level = r.u8();
            if (!r.ok()) return bad("truncated SetStreamLevel");
            h.on_set_stream_level(level);
            return true;
        }
        case proto::Msg::Bye: h.on_bye(); return true;
        case proto::Msg::AuthRequest: {
            AuthRequestMsg m;
            if (r.remaining() < proto::kAuthNonceSize) return bad("truncated AuthRequest");
            m.nonce = r.data();
            r.skip(proto::kAuthNonceSize);
            const uint8_t count = r.u8();
            if (!r.ok() || r.remaining() < count) return bad("truncated AuthRequest");
            m.methods = std::span<const uint8_t>(r.data(), count);
            for (const uint8_t id : m.methods)
                if (id >= 1 && id <= 31) m.offered |= 1u << id;
            h.on_auth_request(m);  // (trailing bytes ignored)
            return true;
        }
        case proto::Msg::AuthResponse: {
            AuthResponseMsg m;
            m.method = r.u8();
            if (!r.ok()) return bad("truncated AuthResponse");
            switch (static_cast<proto::AuthMethod>(m.method)) {
                case proto::AuthMethod::Password:
                    m.username = r.str();
                    m.password = r.str();
                    break;
                case proto::AuthMethod::Token: m.token = r.str(); break;
                case proto::AuthMethod::Ed25519: {
                    constexpr size_t kKeyFields =
                        proto::kAuthPublicKeySize + proto::kAuthNonceSize + proto::kAuthSignatureSize;
                    if (r.remaining() < kKeyFields) return bad("truncated AuthResponse");
                    m.public_key = r.data();
                    m.consumer_nonce = m.public_key + proto::kAuthPublicKeySize;
                    m.signature = m.consumer_nonce + proto::kAuthNonceSize;
                    r.skip(kKeyFields);
                    break;
                }
                default: break;
            }
            if (!r.ok()) return bad("truncated AuthResponse");
            m.rest = std::span<const uint8_t>(r.data(), r.remaining());
            h.on_auth_response(m);
            return true;
        }
        default: h.on_unknown_message(type, std::span<const uint8_t>(payload, size)); return true;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// MessageFramer
// ---------------------------------------------------------------------------------------------------------------
void MessageFramer::reset(bool expect_header) {
    buf_.clear();
    pos_ = 0;
    consumed_ = 0;
    expect_header_ = expect_header;
    header_seen_ = false;
    peer_version_ = peer_role_ = 0;
    state_ = State::Ok;
}

void MessageFramer::compact() {
    // Drop consumed bytes once they dominate the buffer (amortised O(1) per byte).
    if (pos_ > 0 && (pos_ >= buf_.size() || pos_ > (1u << 20) || pos_ * 2 > buf_.size())) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
        pos_ = 0;
    }
}

void MessageFramer::feed(const uint8_t* data, size_t n) {
    if (state_ != State::Ok || n == 0) return;
    compact();
    buf_.insert(buf_.end(), data, data + n);
}

bool MessageFramer::next(FramedMessage& out) {
    if (state_ != State::Ok) return false;
    if (expect_header_ && !header_seen_) {
        if (buf_.size() - pos_ < proto::kStreamHeaderSize) return false;
        const uint8_t* p = buf_.data() + pos_;
        if (std::memcmp(p, proto::kStreamMagic, 4) != 0) {
            state_ = State::BadHeader;
            return false;
        }
        std::memcpy(&peer_version_, p + 4, 2);
        std::memcpy(&peer_role_, p + 6, 2);
        pos_ += proto::kStreamHeaderSize;
        consumed_ += proto::kStreamHeaderSize;
        header_seen_ = true;
        if (peer_version_ != proto::kVersion) {
            state_ = State::VersionMismatch;
            return false;
        }
    }
    size_t avail = buf_.size() - pos_;
    if (avail < 4) return false;
    uint32_t size = 0;
    std::memcpy(&size, buf_.data() + pos_, 4);
    if (size == 0 || size > proto::kMaxMessageSize) {
        state_ = State::BadFrame;
        return false;
    }
    if (avail < size_t(size) + 4) {
        // Reserve once so a large message does not cause repeated reallocation while it trickles in.
        if (buf_.capacity() < pos_ + size_t(size) + 4) buf_.reserve(pos_ + size_t(size) + 4);
        return false;
    }
    const uint8_t* p = buf_.data() + pos_;
    out.type = p[4];
    out.payload = std::span<const uint8_t>(p + 5, size - 1);
    out.raw = std::span<const uint8_t>(p, size_t(size) + 4);
    pos_ += size_t(size) + 4;
    consumed_ += size_t(size) + 4;
    return true;
}

bool StreamDecoder::feed(const uint8_t* data, size_t n, DecodeHandler& h) {
    framer_.feed(data, n);
    FramedMessage m;
    while (framer_.next(m)) {
        ++messages_;
        decode_message(m.type, m.payload.data(), m.payload.size(), h);
    }
    return ok();
}

const char* msg_type_name(uint8_t type) {
    switch (static_cast<proto::Msg>(type)) {
        case proto::Msg::Hello: return "Hello";
        case proto::Msg::SystemInfo: return "SystemInfo";
        case proto::Msg::ClockSync: return "ClockSync";
        case proto::Msg::StringDef: return "StringDef";
        case proto::Msg::SourceLocDef: return "SourceLocDef";
        case proto::Msg::TrackDef: return "TrackDef";
        case proto::Msg::Events: return "Events";
        case proto::Msg::Dropped: return "Dropped";
        case proto::Msg::HistoryBegin: return "HistoryBegin";
        case proto::Msg::HistoryEnd: return "HistoryEnd";
        case proto::Msg::TrackEnd: return "TrackEnd";
        case proto::Msg::Pong: return "Pong";
        case proto::Msg::Response: return "Response";
        case proto::Msg::Goodbye: return "Goodbye";
        case proto::Msg::Error: return "Error";
        case proto::Msg::TierCoverage: return "TierCoverage";
        case proto::Msg::TimeOffset: return "TimeOffset";
        case proto::Msg::StreamAlignment: return "StreamAlignment";
        case proto::Msg::Ping: return "Ping";
        case proto::Msg::SaveRequest: return "SaveRequest";
        case proto::Msg::SetStreamLevel: return "SetStreamLevel";
        case proto::Msg::Bye: return "Bye";
        case proto::Msg::AuthRequest: return "AuthRequest";
        case proto::Msg::AuthResponse: return "AuthResponse";
    }
    return "Unknown";
}

const char* record_kind_name(uint8_t kind) {
    switch (static_cast<proto::Rec>(kind)) {
        case proto::Rec::Zone: return "Zone";
        case proto::Rec::Instant: return "Instant";
        case proto::Rec::Counter: return "Counter";
        case proto::Rec::Message: return "Message";
        case proto::Rec::Frame: return "Frame";
        case proto::Rec::Flow: return "Flow";
        case proto::Rec::FiberSlice: return "FiberSlice";
        case proto::Rec::OpenZone: return "OpenZone";
    }
    return "Unknown";
}

}  // namespace svkt::reader
