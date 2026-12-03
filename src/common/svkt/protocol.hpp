// SVKT wire protocol constants and (de)serialization helpers.
// Shared by the C++ instrumentation library, the reader library, the viewer and tools.
// Normative description: docs/PROTOCOL.md. Keep both in sync.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace svkt::proto {

static_assert(std::endian::native == std::endian::little, "SVKT assumes a little-endian host");

inline constexpr char kStreamMagic[4] = {'S', 'V', 'K', 'T'};
inline constexpr char kFileMagic[8] = {'S', 'V', 'K', 'T', 'F', 'I', 'L', 'E'};
inline constexpr char kAnnounceMagic[8] = {'S', 'V', 'K', 'T', 'A', 'N', 'N', '1'};
inline constexpr uint16_t kVersion = 1;
inline constexpr uint16_t kDefaultPort = 47474;
inline constexpr uint16_t kPortRange = 16;
inline constexpr uint16_t kDiscoveryPort = 47473;
inline constexpr char kDiscoveryGroup[] = "239.255.47.73";
// 1: TrackKind::Async, 2: severity flag bits, 3: SystemInfo message, 4: authentication (PROTOCOL 10)
inline constexpr uint32_t kMinorRevision = 4;
inline constexpr size_t kMaxRecordBody = 0xFFFF;
inline constexpr size_t kMaxTextBytes = 4096;
inline constexpr size_t kEventsSplitSize = 256 * 1024;
inline constexpr uint16_t kFlowDepthInnermost = 0xFFFF;
inline constexpr uint32_t kMaxMessageSize = 16u * 1024u * 1024u;
inline constexpr size_t kStreamHeaderSize = 8;
inline constexpr size_t kFileHeaderSize = 16;

enum class Role : uint16_t { Producer = 0, Consumer = 1 };

enum class Msg : uint8_t {
    // producer -> consumer
    Hello = 0x01,
    ClockSync = 0x02,
    StringDef = 0x03,
    SourceLocDef = 0x04,
    TrackDef = 0x05,
    Events = 0x06,
    Dropped = 0x07,
    HistoryBegin = 0x08,
    HistoryEnd = 0x09,
    TrackEnd = 0x0A,
    Pong = 0x0B,
    Response = 0x0C,
    Goodbye = 0x0D,
    Error = 0x0E,
    TierCoverage = 0x0F,
    SystemInfo = 0x10,   // minor revision 3
    AuthRequest = 0x11,  // minor revision 4 (PROTOCOL 3.3); never stored in files
    // file only
    TimeOffset = 0x20,
    StreamAlignment = 0x21,
    // consumer -> producer
    Ping = 0x81,
    SaveRequest = 0x82,
    SetStreamLevel = 0x83,
    Bye = 0x84,
    AuthResponse = 0x85,  // minor revision 4 (PROTOCOL 3.3)
};

enum class Rec : uint8_t {
    Zone = 1,
    Instant = 2,
    Counter = 3,
    Message = 4,
    Frame = 5,
    Flow = 6,
    FiberSlice = 7,
    OpenZone = 8,
};

// Async (minor revision 1): a fiber-like track holding one operation (a command, request, job) of a group
// named after the track; consumers show it like a fiber (PROTOCOL 4).
enum class TrackKind : uint8_t { Thread = 0, Fiber = 1, Custom = 2, Async = 3 };
enum class FlowPhase : uint8_t { Begin = 1, Step = 2, End = 3 };
enum class ArgType : uint8_t { I64 = 1, U64 = 2, F64 = 3, Bool = 4, StrInline = 5, StrId = 6 };
enum class SaveFormat : uint8_t { Native = 0, ChromeJson = 1 };
// AuthRequired: the consumer did not authenticate (or not in time); AuthFailed: an AuthResponse was refused;
// AuthUnavailable: the AuthResponse was not checked (throttled, or no verdict in time). Minor revision 4.
enum class ErrorCode : uint32_t {
    Busy = 1,
    VersionMismatch = 2,
    Protocol = 3,
    AuthRequired = 4,
    AuthFailed = 5,
    AuthUnavailable = 6,
};
enum class ResponseStatus : uint8_t { Ok = 0, Refused = 1, Failed = 2 };
enum class AlignMethod : uint8_t { SameDomain = 0, Ping = 1, Realtime = 2, Manual = 3 };

// Authentication (minor revision 4, PROTOCOL 3.3): method ids of AuthRequest / AuthResponse.
enum class AuthMethod : uint8_t { Password = 1, Token = 2, Ed25519 = 3 };
inline constexpr size_t kAuthNonceSize = 32;
inline constexpr size_t kAuthPublicKeySize = 32;
inline constexpr size_t kAuthSignatureSize = 64;
inline constexpr size_t kMaxAuthUserBytes = 256;
inline constexpr size_t kMaxAuthPasswordBytes = 1024;
inline constexpr size_t kMaxAuthTokenBytes = 4096;
inline constexpr uint32_t kMaxAuthResponseSize = 8192;  // largest value of the size field of an AuthResponse
// Domain separation of the signed message M = kAuthContext (all 20 bytes, including the terminating 0x00) +
// producer nonce (32) + consumer nonce (32).
inline constexpr char kAuthContext[] = "SVKT-AUTH-ED25519-1";
inline constexpr size_t kAuthContextSize = sizeof(kAuthContext);
static_assert(kAuthContextSize == 20, "the context string is 19 characters and one 0x00 byte");
inline constexpr size_t kAuthSignedMessageSize = kAuthContextSize + 2 * kAuthNonceSize;  // 84

namespace caps {
inline constexpr uint64_t SaveRequest = 1ull << 0;
inline constexpr uint64_t SetStreamLevel = 1ull << 1;
inline constexpr uint64_t OpenZones = 1ull << 2;
inline constexpr uint64_t PingPong = 1ull << 3;  // mandatory
}  // namespace caps

namespace flags {
inline constexpr uint16_t HasArgs = 0x0001;
inline constexpr uint16_t Truncated = 0x0002;
inline constexpr uint16_t HasFlows = 0x0004;
inline constexpr uint16_t CrossContext = 0x0008;
// Severity: 2 bits of the flags field of every record kind that has one (revision 2).
inline constexpr uint16_t SeverityShift = 4;
inline constexpr uint16_t SeverityMask = 0x0030;
}  // namespace flags

// Severities (flags bits 4-5): 0 Info, 1 Warning, 2 Error (3 is reserved; consumers show it as Error).
// Independent of the level: the level says how long a record is kept, the severity what it is.
enum class Severity : uint8_t { Info = 0, Warning = 1, Error = 2 };
// Both clamp: a value above Error (the reserved 3, or garbage) is written and read as Error.
constexpr uint16_t severity_to_flags(Severity s) {
    const unsigned v = static_cast<unsigned>(s) > 2u ? 2u : static_cast<unsigned>(s);
    return static_cast<uint16_t>(v << flags::SeverityShift);
}
constexpr Severity severity_from_flags(uint16_t f) {
    const unsigned v = static_cast<unsigned>(f & flags::SeverityMask) >> flags::SeverityShift;
    return static_cast<Severity>(v > 2u ? 2u : v);
}

// Levels: 0 Detail, 1 Normal, 2 Important, 3 Critical.
inline constexpr uint8_t kLevelDetail = 0;
inline constexpr uint8_t kLevelNormal = 1;
inline constexpr uint8_t kLevelImportant = 2;
inline constexpr uint8_t kLevelCritical = 3;

// ---------------------------------------------------------------------------
// Little-endian writer. Appends to a caller-owned std::vector<uint8_t>.
// (The instrumentation library only uses this on its background thread.)
// ---------------------------------------------------------------------------
class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out) : out_(out) {}

    void u8(uint8_t v) { out_.push_back(v); }
    void u16(uint16_t v) { put(&v, 2); }
    void u32(uint32_t v) { put(&v, 4); }
    void u64(uint64_t v) { put(&v, 8); }
    void i64(int64_t v) { put(&v, 8); }
    void f64(double v) { put(&v, 8); }
    void bytes(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        out_.insert(out_.end(), b, b + n);
    }
    // str: u16 length + bytes, truncated to max_bytes (<= 65535) on a UTF-8 code-point boundary.
    // Returns true if truncated.
    bool str(std::string_view s, size_t max_bytes = 0xFFFF) {
        size_t n = utf8_truncate_len(s, max_bytes > 0xFFFF ? 0xFFFF : max_bytes);
        u16(static_cast<uint16_t>(n));
        bytes(s.data(), n);
        return n != s.size();
    }

    // Largest prefix length <= max_bytes that does not split a UTF-8 sequence.
    static size_t utf8_truncate_len(std::string_view s, size_t max_bytes) {
        if (s.size() <= max_bytes) return s.size();
        size_t n = max_bytes;
        // step back over continuation bytes (10xxxxxx) so we cut before a lead byte
        while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) --n;
        return n;
    }

    // Begin a framed message: reserves the u32 size, writes type. Returns a token for end_message.
    size_t begin_message(Msg type) {
        size_t pos = out_.size();
        u32(0);
        u8(static_cast<uint8_t>(type));
        return pos;
    }
    // Returns false (and removes the message) if it exceeds kMaxMessageSize.
    bool end_message(size_t token) {
        size_t size = out_.size() - token - 4;
        if (size > kMaxMessageSize) {
            out_.resize(token);
            return false;
        }
        patch_u32(token, static_cast<uint32_t>(size));
        return true;
    }
    // Begin an event record inside an Events message.
    size_t begin_record(Rec kind) {
        u8(static_cast<uint8_t>(kind));
        size_t pos = out_.size();
        u16(0);
        return pos;
    }
    // Returns false (and removes the whole record incl. kind byte) if the body exceeds 65535 bytes.
    // Producers must truncate payloads beforehand; this is a safety net that keeps the stream parseable.
    bool end_record(size_t token) {
        size_t body = out_.size() - token - 2;
        if (body > kMaxRecordBody) {
            out_.resize(token - 1);
            return false;
        }
        patch_u16(token, static_cast<uint16_t>(body));
        return true;
    }

    size_t size() const { return out_.size(); }
    std::vector<uint8_t>& buffer() { return out_; }

private:
    void put(const void* p, size_t n) {
        // Assumes a little-endian host (x86-64 / AArch64 LE). Checked in protocol.cpp tests.
        const auto* b = static_cast<const uint8_t*>(p);
        out_.insert(out_.end(), b, b + n);
    }
    void patch_u32(size_t pos, uint32_t v) { std::memcpy(out_.data() + pos, &v, 4); }
    void patch_u16(size_t pos, uint16_t v) { std::memcpy(out_.data() + pos, &v, 2); }
    std::vector<uint8_t>& out_;
};

// ---------------------------------------------------------------------------
// Bounds-checked little-endian reader over a byte span. On underflow it sets
// ok() == false and returns zeros; callers check ok() once at the end.
// ---------------------------------------------------------------------------
class Reader {
public:
    Reader() = default;
    Reader(const uint8_t* data, size_t size) : p_(data), end_(data + size) {}

    uint8_t u8() {
        uint8_t v = 0;
        get(&v, 1);
        return v;
    }
    uint16_t u16() {
        uint16_t v = 0;
        get(&v, 2);
        return v;
    }
    uint32_t u32() {
        uint32_t v = 0;
        get(&v, 4);
        return v;
    }
    uint64_t u64() {
        uint64_t v = 0;
        get(&v, 8);
        return v;
    }
    int64_t i64() {
        int64_t v = 0;
        get(&v, 8);
        return v;
    }
    double f64() {
        double v = 0;
        get(&v, 8);
        return v;
    }
    std::string_view str() {
        uint16_t n = u16();
        if (!ok_ || remaining() < n) {
            ok_ = false;
            return {};
        }
        std::string_view s(reinterpret_cast<const char*>(p_), n);
        p_ += n;
        return s;
    }
    Reader sub(size_t n) {
        if (!ok_ || remaining() < n) {
            ok_ = false;
            p_ = end_;
            Reader bad;
            bad.ok_ = false;
            return bad;
        }
        Reader r(p_, n);
        p_ += n;
        return r;
    }
    void skip(size_t n) {
        if (remaining() < n) {
            ok_ = false;
            p_ = end_;
            return;
        }
        p_ += n;
    }
    size_t remaining() const { return static_cast<size_t>(end_ - p_); }
    bool empty() const { return p_ >= end_; }
    bool ok() const { return ok_; }
    const uint8_t* data() const { return p_; }

private:
    void get(void* v, size_t n) {
        if (!ok_ || remaining() < n) {
            ok_ = false;
            p_ = end_;
            return;
        }
        std::memcpy(v, p_, n);
        p_ += n;
    }
    const uint8_t* p_ = nullptr;
    const uint8_t* end_ = nullptr;
    bool ok_ = true;
};

// Normative flow id generation (PROTOCOL 5.4).
constexpr uint64_t splitmix64(uint64_t x) {
    uint64_t z = x + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
constexpr uint64_t make_flow_id(uint64_t instance_id, uint64_t counter) {
    return splitmix64(instance_id) + counter * 0x9E3779B97F4A7C15ull;
}

// Writes the 8-byte stream header.
inline void write_stream_header(std::vector<uint8_t>& out, Role role) {
    Writer w(out);
    w.bytes(kStreamMagic, 4);
    w.u16(kVersion);
    w.u16(static_cast<uint16_t>(role));
}

// Writes the 16-byte file header.
inline void write_file_header(std::vector<uint8_t>& out) {
    Writer w(out);
    w.bytes(kFileMagic, 8);
    w.u16(kVersion);
    w.u16(0);
    w.u32(0);
}

}  // namespace svkt::proto
