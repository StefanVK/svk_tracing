// SVKT reader: incremental, allocation-light decoding of the wire protocol (docs/PROTOCOL.md).
//
// Two layers:
//   * MessageFramer  - splits an arbitrary byte stream into framed messages (u32 size, u8 type, payload).
//                      Optionally consumes/validates the 8-byte stream header first.
//   * decode_message - typed decoding of one message, dispatching to a DecodeHandler.  Events messages are
//                      decoded record by record; arg/flow blocks are exposed as lazily-iterated views that
//                      point into the payload (no allocation).
//   * StreamDecoder  - framer + decode_message in one object (feed bytes, get callbacks).
//
// Robustness contract: nothing in here trusts the input.  Unknown message types, record kinds and arg types are
// skipped; truncated or malformed messages/records are reported through DecodeHandler::on_malformed and skipped;
// a framing error (size 0 or > 16 MiB) puts the framer into a sticky error state (the stream cannot be
// re-synchronised).  No input can make these functions crash, loop forever or allocate unboundedly.
#pragma once

#include <svkt/protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace svkt::reader {

// ---------------------------------------------------------------------------------------------------------------
// Typed messages (views into the payload; string_views are only valid during the callback).
// ---------------------------------------------------------------------------------------------------------------
struct HelloMsg {
    uint16_t protocol_version = 0;
    uint32_t minor_revision = 0;
    uint64_t capabilities = 0;
    uint32_t pid = 0;
    uint64_t instance_id = 0;
    double ns_per_tick = 1.0;
    std::string_view process_name, host_name, clock_domain_id, client_library;
};
// SystemInfo (minor revision 3): key / value pairs in message order, repeats included (PROTOCOL 4).
struct SystemInfoMsg {
    std::vector<std::pair<std::string_view, std::string_view>> entries;
};
struct ClockSyncMsg {
    uint64_t ticks = 0, monotonic_ns = 0, realtime_ns = 0;
};
struct SourceLocDefMsg {
    uint32_t id = 0, name_str = 0, function_str = 0, file_str = 0, line = 0, color = 0;
    uint8_t level = 0;
};
struct TrackDefMsg {
    uint64_t track_id = 0;
    uint8_t track_kind = 0;
    uint64_t os_thread_id = 0, parent_track = 0, t_create = 0;
    std::string_view name;
};
struct DroppedMsg {
    uint64_t source_track = 0, count = 0, t_from = 0, t_to = 0;
};
struct TrackEndMsg {
    uint64_t track_id = 0, t = 0;
};
struct PongMsg {
    uint64_t token = 0, consumer_ns = 0, ticks = 0, monotonic_ns = 0, realtime_ns = 0;
};
struct ResponseMsg {
    uint32_t request_id = 0;
    uint8_t status = 0;
    std::string_view message;
};
struct ErrorMsg {
    uint32_t code = 0;
    std::string_view message;
};
struct TierCoverageMsg {
    uint64_t source_track = 0;
    uint8_t tier = 0, min_level = 0;
    uint64_t t_first = 0, t_last = 0, discarded = 0;
};
struct StreamAlignmentMsg {
    uint8_t method = 0;
    int64_t offset_ns = 0;
    uint64_t rtt_ns = 0;
};
struct PingMsg {
    uint64_t token = 0, consumer_ns = 0;
};
struct SaveRequestMsg {
    uint32_t request_id = 0;
    uint8_t format = 0;
    std::string_view tag;
};
// AuthRequest (minor revision 4, PROTOCOL 3.3): the producer's nonce and the method ids it accepts.
struct AuthRequestMsg {
    const uint8_t* nonce = nullptr;    // proto::kAuthNonceSize bytes
    std::span<const uint8_t> methods;  // as sent (unknown ids included)
    uint32_t offered = 0;              // bit m set = method id m was listed, 1 <= m <= 31 (other ids are ignored)
};
// AuthResponse (consumer -> producer). Only the fields of `method` are set; an unknown method has none.
struct AuthResponseMsg {
    uint8_t method = 0;                                                                    // proto::AuthMethod id
    std::string_view username, password;                                                   // Password
    std::string_view token;                                                                // Token
    const uint8_t *public_key = nullptr, *consumer_nonce = nullptr, *signature = nullptr;  // Ed25519 (32, 32, 64)
    std::span<const uint8_t> rest;  // the bytes after the method's fields (after the method byte if it is unknown)
};

// ---------------------------------------------------------------------------------------------------------------
// Flow and arg blocks: lazily iterated views.  Iteration stops at the first malformed entry (valid() == false).
// ---------------------------------------------------------------------------------------------------------------
struct FlowPoint {
    uint8_t phase = 0;  // proto::FlowPhase
    uint64_t flow_id = 0;
};

class FlowsView {
public:
    FlowsView() = default;
    FlowsView(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    size_t count() const { return n_ / 9; }  // validated: exactly count*9 bytes
    FlowPoint operator[](size_t i) const {
        FlowPoint f;
        f.phase = p_[i * 9];
        std::memcpy(&f.flow_id, p_ + i * 9 + 1, 8);
        return f;
    }
    bool empty() const { return n_ == 0; }

private:
    const uint8_t* p_ = nullptr;
    size_t n_ = 0;
};

struct ArgValue {
    uint32_t key_str = 0;  // StringDef id (connection/stream scoped)
    uint8_t type = 0;      // proto::ArgType; unknown types are skipped by the iterator
    int64_t i = 0;         // I64
    uint64_t u = 0;        // U64, Bool (0/1), StrId (string id)
    double f = 0;          // F64
    std::string_view s;    // StrInline
};

class ArgsView {
public:
    ArgsView() = default;
    ArgsView(const uint8_t* p, size_t n, uint8_t count) : p_(p), n_(n), count_(count) {}
    uint8_t declared_count() const { return count_; }
    bool empty() const { return count_ == 0; }
    // Calls f(const ArgValue&) for every well-formed arg of a known type. Returns false if the block was malformed.
    template <class F>
    bool for_each(F&& f) const {
        proto::Reader r(p_, n_);
        for (unsigned i = 0; i < count_; ++i) {
            ArgValue a;
            a.key_str = r.u32();
            a.type = r.u8();
            uint16_t vs = r.u16();
            if (!r.ok() || r.remaining() < vs) return false;
            proto::Reader v = r.sub(vs);
            bool known = true;
            switch (static_cast<proto::ArgType>(a.type)) {
                case proto::ArgType::I64: a.i = v.i64(); break;
                case proto::ArgType::U64: a.u = v.u64(); break;
                case proto::ArgType::F64: a.f = v.f64(); break;
                case proto::ArgType::Bool: a.u = v.u8() ? 1 : 0; break;
                case proto::ArgType::StrInline:
                    a.s = std::string_view(reinterpret_cast<const char*>(v.data()), vs);
                    break;
                case proto::ArgType::StrId: a.u = v.u32(); break;
                default: known = false; break;
            }
            if (known && v.ok()) f(static_cast<const ArgValue&>(a));
        }
        return r.ok();
    }

private:
    const uint8_t* p_ = nullptr;
    size_t n_ = 0;
    uint8_t count_ = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// Event records (inside Events).  Times are raw producer ticks.
// ---------------------------------------------------------------------------------------------------------------
// Severity of a record's wire flags (bits 4-5, PROTOCOL 5.1). The reserved value 3 reads as Error.
constexpr proto::Severity record_severity(uint16_t flags) { return proto::severity_from_flags(flags); }

// `flags` are the raw wire flags; `severity` is decoded from them (record_severity) for every kind that has flags.
struct ZoneRec {
    uint8_t level = 0;
    uint16_t depth = 0, flags = 0;
    proto::Severity severity = proto::Severity::Info;
    uint32_t loc_id = 0, name_id = 0;
    uint64_t t_begin = 0, t_end = 0;
    FlowsView flows;
    ArgsView args;
};
struct InstantRec {
    uint8_t level = 0;
    uint16_t flags = 0;
    proto::Severity severity = proto::Severity::Info;
    uint32_t loc_id = 0, name_id = 0;
    uint64_t t = 0;
    FlowsView flows;
    ArgsView args;
};
struct CounterRec {
    uint8_t level = 0;
    uint16_t flags = 0;
    proto::Severity severity = proto::Severity::Info;
    uint32_t loc_id = 0, name_id = 0;
    uint64_t t = 0;
    double value = 0;
};
struct MessageRec {
    uint8_t level = 0;
    uint16_t flags = 0;
    proto::Severity severity = proto::Severity::Info;
    uint32_t loc_id = 0, color = 0;
    uint64_t t = 0;
    std::string_view text;
};
struct FrameRec {
    uint8_t level = 0;
    uint16_t flags = 0;
    proto::Severity severity = proto::Severity::Info;
    uint32_t loc_id = 0, name_id = 0;
    uint64_t t = 0;
};
struct FlowRec {
    uint8_t phase = 0, level = 0;
    uint16_t flags = 0, depth = 0;
    proto::Severity severity = proto::Severity::Info;
    uint64_t flow_id = 0;
    uint32_t name_id = 0;
    uint64_t t = 0;
};
struct FiberSliceRec {
    uint64_t fiber_track = 0;
    uint16_t depth = 0;
    uint64_t t_begin = 0, t_end = 0;
};
struct OpenZoneRec {
    uint8_t level = 0;
    uint16_t depth = 0;
    uint32_t loc_id = 0, name_id = 0;
    uint64_t t_begin = 0;
};

// ---------------------------------------------------------------------------------------------------------------
// Handler: override what you need.  All callbacks receive views valid only for the duration of the call.
// ---------------------------------------------------------------------------------------------------------------
class DecodeHandler {
public:
    virtual ~DecodeHandler() = default;
    // producer -> consumer
    virtual void on_hello(const HelloMsg&) {}
    virtual void on_system_info(const SystemInfoMsg&) {}
    virtual void on_clock_sync(const ClockSyncMsg&) {}
    virtual void on_string_def(uint32_t /*id*/, std::string_view /*text*/) {}
    virtual void on_source_loc_def(const SourceLocDefMsg&) {}
    virtual void on_track_def(const TrackDefMsg&) {}
    virtual void on_events_begin(uint64_t /*track_id*/) {}
    virtual void on_zone(uint64_t /*track_id*/, const ZoneRec&) {}
    virtual void on_instant(uint64_t /*track_id*/, const InstantRec&) {}
    virtual void on_counter(uint64_t /*track_id*/, const CounterRec&) {}
    virtual void on_message(uint64_t /*track_id*/, const MessageRec&) {}
    virtual void on_frame(uint64_t /*track_id*/, const FrameRec&) {}
    virtual void on_flow(uint64_t /*track_id*/, const FlowRec&) {}
    virtual void on_fiber_slice(uint64_t /*track_id*/, const FiberSliceRec&) {}
    virtual void on_open_zone(uint64_t /*track_id*/, const OpenZoneRec&) {}
    virtual void on_unknown_record(uint64_t /*track_id*/, uint8_t /*kind*/) {}
    virtual void on_events_end(uint64_t /*track_id*/) {}
    // An Events message without any record: PROTOCOL 5.1 defines it as an empty OpenZone set ("no zone of this
    // track is open any more"). Called between on_events_begin and on_events_end.
    virtual void on_events_empty(uint64_t /*track_id*/) {}
    virtual void on_dropped(const DroppedMsg&) {}
    virtual void on_history_begin(uint8_t /*reason*/) {}
    virtual void on_history_end() {}
    virtual void on_track_end(const TrackEndMsg&) {}
    virtual void on_pong(const PongMsg&) {}
    virtual void on_response(const ResponseMsg&) {}
    virtual void on_goodbye() {}
    virtual void on_error(const ErrorMsg&) {}
    virtual void on_tier_coverage(const TierCoverageMsg&) {}
    virtual void on_auth_request(const AuthRequestMsg&) {}
    // file only
    virtual void on_time_offset(int64_t /*offset_ns*/) {}
    virtual void on_stream_alignment(const StreamAlignmentMsg&) {}
    // consumer -> producer (decoded for completeness / producer-side tests)
    virtual void on_ping(const PingMsg&) {}
    virtual void on_save_request(const SaveRequestMsg&) {}
    virtual void on_set_stream_level(uint8_t /*level*/) {}
    virtual void on_bye() {}
    virtual void on_auth_response(const AuthResponseMsg&) {}  // (mock producers and tests)
    // diagnostics
    virtual void on_unknown_message(uint8_t /*type*/, std::span<const uint8_t> /*payload*/) {}
    // A message or record was too short / internally inconsistent and was (partially) skipped.
    virtual void on_malformed(uint8_t /*msg_type*/, const char* /*what*/) {}
};

// Decodes one message payload (bytes after the type byte) and dispatches it.
// Returns false if the message was malformed (the handler has been told via on_malformed).
bool decode_message(uint8_t type, const uint8_t* payload, size_t size, DecodeHandler& h);

// Decodes only the records of an Events payload body (after the u64 track id). Exposed for tests/tools.
bool decode_event_records(uint64_t track_id, const uint8_t* p, size_t n, DecodeHandler& h);

// ---------------------------------------------------------------------------------------------------------------
// MessageFramer: incremental framing over arbitrary chunks.
// ---------------------------------------------------------------------------------------------------------------
struct FramedMessage {
    uint8_t type = 0;
    std::span<const uint8_t> payload;  // valid until the next feed()/next() call
    std::span<const uint8_t> raw;      // the complete framed message (u32 size, type, payload)
};

class MessageFramer {
public:
    enum class State { Ok, BadHeader, VersionMismatch, BadFrame };

    // expect_header: consume and validate the 8-byte stream header ("SVKT", version, role) before messages.
    explicit MessageFramer(bool expect_header = false) : expect_header_(expect_header) {}

    // Appends bytes to the internal buffer.
    void feed(const uint8_t* data, size_t n);
    // Extracts the next complete message.  Returns false when more bytes are needed or on error (see state()).
    bool next(FramedMessage& out);

    State state() const { return state_; }
    bool header_done() const { return !expect_header_ || header_seen_; }
    uint16_t peer_version() const { return peer_version_; }
    uint16_t peer_role() const { return peer_role_; }
    // Bytes buffered but not yet returned as a complete message (non-zero at EOF = truncated tail).
    size_t pending_bytes() const { return buf_.size() - pos_; }
    uint64_t bytes_consumed() const { return consumed_; }
    void reset(bool expect_header);

private:
    void compact();
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    uint64_t consumed_ = 0;
    bool expect_header_ = false;
    bool header_seen_ = false;
    uint16_t peer_version_ = 0, peer_role_ = 0;
    State state_ = State::Ok;
};

// Framer + decode_message.
class StreamDecoder {
public:
    explicit StreamDecoder(bool expect_header = false) : framer_(expect_header) {}
    // Feeds bytes and decodes all complete messages. Returns false once the stream is unrecoverable.
    bool feed(const uint8_t* data, size_t n, DecodeHandler& h);
    // Call at end of input: returns true if no truncated message is pending.
    bool finish() const { return framer_.pending_bytes() == 0 && ok(); }
    bool ok() const { return framer_.state() == MessageFramer::State::Ok; }
    const MessageFramer& framer() const { return framer_; }
    uint64_t messages_decoded() const { return messages_; }

private:
    MessageFramer framer_;
    uint64_t messages_ = 0;
};

const char* msg_type_name(uint8_t type);
const char* record_kind_name(uint8_t kind);

}  // namespace svkt::reader
