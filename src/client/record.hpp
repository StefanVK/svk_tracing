// Internal record format of the chunk pool (DESIGN 1.3) and helpers to decode it.
//
// Every record is 8-byte aligned, variable length, never spans chunks:
//
//   u16 size        total bytes incl. header, multiple of 8
//   u8  kind        proto::Rec value (Zone, Instant, Counter, Message, Frame, Flow, FiberSlice), or an
//                   internal kind (kRecFiberEnd) that is never sent as a wire record
//   u8  seq_hi      bits 32..39 of the per-thread record sequence number
//   u16 flags       bits 0..7: wire flags (proto::flags; bits 4..5 the severity, which demotion and the
//                   encoder keep like TRUNCATED; 0 = Info, so Info records carry nothing), bits 8..9: level,
//                   0x4000 HAS_SRC (u64 source thread track follows), 0x8000 HAS_TRACK (u64 track follows)
//   u16 depth       zone depth / flow binding depth (0xFFFF = innermost)
//   u32 seq_lo      bits 0..31 of the sequence number
//   u32 loc_id      source location id (0 = none)
//   [u64 src]       if HAS_SRC   (records in demotion chunks always carry it)
//   [u64 track]     if HAS_TRACK (absent: the record is on the source thread's own track)
//   body (kind specific, fixed part):
//     Zone        u64 t_begin, u64 t_end
//     Instant     u64 t
//     Counter     u64 t, f64 value
//     Message     u64 t, u32 color, u32 reserved
//     Frame       u64 t
//     Flow        u64 t, u64 flow_id, u8 phase, u8[7] reserved
//     FiberSlice  u64 t_begin, u64 t_end, u64 fiber_track
//     FiberEnd    u64 t_end, u64 fiber_track, u64 parent_track, u64 t_create        (kind kRecFiberEnd)
//                 Metadata of a destroyed fiber, written by the destroying thread at ~Fiber on its own
//                 track, at the highest level recorded on the fiber (so it ages and demotes together
//                 with the fiber's records and, on the same thread, outlives them in every tier).
//                 Payload: NAME = the fiber's final name (empty: no table entry). The encoder turns it
//                 into TrackDef / TrackEnd metadata (DESIGN 1.8); it is never encoded as a record.
//   payload (TLV items, up to the end of the record; a 0 tag or the end terminates):
//     1 NAME  u16 len, bytes
//     2 FLOW  u8 phase, u64 flow_id
//     3 ARG   u8 arg_type (proto::ArgType), u8 key_len, key bytes, value:
//               I64/U64/F64: 8 bytes, Bool: 1 byte, StrInline: u16 len + bytes
//     4 TEXT  u16 len, bytes (messages)
//
// In tier-0 chunks the source thread is the chunk's owner (ChunkHdr::owner_track), so
// HAS_SRC is omitted; demotion rewrites records with HAS_SRC|HAS_TRACK.
#pragma once

#include <svkt/protocol.hpp>

#include <cstdint>
#include <cstring>
#include <string_view>

namespace svkt::detail::rec {

struct Header {
    uint16_t size;
    uint8_t kind;
    uint8_t seq_hi;
    uint16_t flags;
    uint16_t depth;
    uint32_t seq_lo;
    uint32_t loc;
};
static_assert(sizeof(Header) == 16, "record header must be 16 bytes");

inline constexpr uint32_t kHeaderSize = 16;
inline constexpr uint16_t kWireFlagMask = 0x00FF;
inline constexpr uint16_t kLevelShift = 8;
inline constexpr uint16_t kLevelMask = 0x0300;
inline constexpr uint16_t kHasSrc = 0x4000;
inline constexpr uint16_t kHasTrack = 0x8000;
inline constexpr uint64_t kSeqMask = (1ull << 40) - 1;
inline constexpr uint32_t kMaxRecordSize = 0xFFF8;
// Internal record kinds (outside the wire range of proto::Rec; never encoded as wire records).
inline constexpr uint8_t kRecFiberEnd = 0x40;

enum Tag : uint8_t { TagEnd = 0, TagName = 1, TagFlow = 2, TagArg = 3, TagText = 4 };

constexpr uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }

// Fixed body size per kind (after header and optional src/track); 0 = unknown kind.
constexpr uint32_t body_size(uint8_t kind) {
    switch (static_cast<proto::Rec>(kind)) {
        case proto::Rec::Zone: return 16;
        case proto::Rec::Instant: return 8;
        case proto::Rec::Counter: return 16;
        case proto::Rec::Message: return 16;
        case proto::Rec::Frame: return 8;
        case proto::Rec::Flow: return 24;
        case proto::Rec::FiberSlice: return 24;
        default: return kind == kRecFiberEnd ? 32u : 0u;
    }
}

template <class T>
inline T load(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

// Decoded view of one record. Pointers refer into the chunk copy that was decoded.
struct View {
    const uint8_t* raw = nullptr;
    uint16_t size = 0;
    uint8_t kind = 0;
    uint8_t level = 0;
    uint16_t flags = 0;      // wire flags only
    uint16_t raw_flags = 0;  // flags as stored
    uint16_t depth = 0;
    uint64_t seq = 0;  // 40-bit sequence number
    uint32_t loc = 0;
    uint64_t src = 0;       // source OS-thread track (whose seq space this is)
    uint64_t track = 0;     // track the record belongs to
    uint64_t t0 = 0;        // t_begin (zones/slices) or t
    uint64_t t1 = 0;        // t_end (zones/slices) or t
    double value = 0;       // counter
    uint64_t flow_id = 0;   // flow
    uint8_t phase = 0;      // flow
    uint64_t fiber = 0;     // fiber slice / fiber end: the fiber's track
    uint64_t parent = 0;    // fiber end
    uint64_t t_create = 0;  // fiber end
    uint32_t color = 0;     // message
    const uint8_t* payload = nullptr;
    uint32_t payload_len = 0;
};

// Decodes the record at p (avail bytes readable). owner_track is the chunk owner (used when
// the record carries no HAS_SRC). Returns false for malformed data (caller stops scanning).
inline bool decode(const uint8_t* p, size_t avail, uint64_t owner_track, View& v) {
    if (avail < kHeaderSize) return false;
    Header h;
    std::memcpy(&h, p, sizeof h);
    if (h.size < kHeaderSize || (h.size & 7u) != 0 || h.size > avail) return false;
    uint32_t bs = body_size(h.kind);
    if (bs == 0) return false;
    uint32_t off = kHeaderSize;
    v.raw = p;
    v.size = h.size;
    v.kind = h.kind;
    v.raw_flags = h.flags;
    v.flags = static_cast<uint16_t>(h.flags & kWireFlagMask);
    v.level = static_cast<uint8_t>((h.flags & kLevelMask) >> kLevelShift);
    v.depth = h.depth;
    v.seq = (static_cast<uint64_t>(h.seq_hi) << 32) | h.seq_lo;
    v.loc = h.loc;
    v.src = owner_track;
    if (h.flags & kHasSrc) {
        if (off + 8 > h.size) return false;
        v.src = load<uint64_t>(p + off);
        off += 8;
    }
    v.track = v.src;
    if (h.flags & kHasTrack) {
        if (off + 8 > h.size) return false;
        v.track = load<uint64_t>(p + off);
        off += 8;
    }
    if (off + bs > h.size) return false;
    const uint8_t* b = p + off;
    v.t0 = load<uint64_t>(b);
    v.t1 = v.t0;
    v.value = 0;
    v.flow_id = 0;
    v.phase = 0;
    v.fiber = 0;
    v.parent = 0;
    v.t_create = 0;
    v.color = 0;
    switch (static_cast<proto::Rec>(h.kind)) {
        case proto::Rec::Zone: v.t1 = load<uint64_t>(b + 8); break;
        case proto::Rec::Counter: v.value = load<double>(b + 8); break;
        case proto::Rec::Message: v.color = load<uint32_t>(b + 8); break;
        case proto::Rec::Flow:
            v.flow_id = load<uint64_t>(b + 8);
            v.phase = b[16];
            break;
        case proto::Rec::FiberSlice:
            v.t1 = load<uint64_t>(b + 8);
            v.fiber = load<uint64_t>(b + 16);
            break;
        default:
            if (h.kind == kRecFiberEnd) {  // t0 = t1 = t_end
                v.fiber = load<uint64_t>(b + 8);
                v.parent = load<uint64_t>(b + 16);
                v.t_create = load<uint64_t>(b + 24);
            }
            break;
    }
    off += bs;
    v.payload = p + off;
    v.payload_len = h.size - off;
    return true;
}

// Iterates TLV payload items. Robust against malformed/truncated data.
struct Item {
    uint8_t tag = 0;
    std::string_view str;   // NAME / TEXT / ARG key
    uint8_t phase = 0;      // FLOW
    uint64_t flow_id = 0;   // FLOW
    uint8_t arg_type = 0;   // ARG
    uint64_t u = 0;         // ARG I64/U64 (bit pattern), Bool
    double f = 0;           // ARG F64
    std::string_view sval;  // ARG StrInline
};

class PayloadReader {
public:
    PayloadReader(const uint8_t* p, size_t n) : p_(p), end_(p + n) {}
    // Returns false at the end (or on malformed data).
    bool next(Item& it) {
        if (p_ >= end_) return false;
        uint8_t tag = *p_;
        if (tag == TagEnd) return false;
        const uint8_t* q = p_ + 1;
        it = Item{};
        it.tag = tag;
        switch (tag) {
            case TagName:
            case TagText: {
                if (end_ - q < 2) return fail();
                uint16_t n = load<uint16_t>(q);
                q += 2;
                if (end_ - q < n) return fail();
                it.str = std::string_view(reinterpret_cast<const char*>(q), n);
                q += n;
                break;
            }
            case TagFlow: {
                if (end_ - q < 9) return fail();
                it.phase = q[0];
                it.flow_id = load<uint64_t>(q + 1);
                q += 9;
                break;
            }
            case TagArg: {
                if (end_ - q < 2) return fail();
                it.arg_type = q[0];
                uint8_t kl = q[1];
                q += 2;
                if (end_ - q < kl) return fail();
                it.str = std::string_view(reinterpret_cast<const char*>(q), kl);
                q += kl;
                switch (static_cast<proto::ArgType>(it.arg_type)) {
                    case proto::ArgType::I64:
                    case proto::ArgType::U64:
                        if (end_ - q < 8) return fail();
                        it.u = load<uint64_t>(q);
                        q += 8;
                        break;
                    case proto::ArgType::F64:
                        if (end_ - q < 8) return fail();
                        it.f = load<double>(q);
                        q += 8;
                        break;
                    case proto::ArgType::Bool:
                        if (end_ - q < 1) return fail();
                        it.u = q[0] ? 1 : 0;
                        q += 1;
                        break;
                    case proto::ArgType::StrInline: {
                        if (end_ - q < 2) return fail();
                        uint16_t n = load<uint16_t>(q);
                        q += 2;
                        if (end_ - q < n) return fail();
                        it.sval = std::string_view(reinterpret_cast<const char*>(q), n);
                        q += n;
                        break;
                    }
                    default: return fail();
                }
                break;
            }
            default: return fail();
        }
        p_ = q;
        return true;
    }
    bool malformed() const { return bad_; }

private:
    bool fail() {
        bad_ = true;
        p_ = end_;
        return false;
    }
    const uint8_t* p_;
    const uint8_t* end_;
    bool bad_ = false;
};

// End time used for ordering / coverage (zones and slices are recorded at their end).
inline uint64_t end_time(const View& v) { return v.t1; }

}  // namespace svkt::detail::rec
