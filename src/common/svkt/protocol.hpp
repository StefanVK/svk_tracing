// SVKT wire protocol constants and (de)serialization helpers.
// Shared by the C++ instrumentation library, the reader library, the viewer and tools.
// Normative description: docs/PROTOCOL.md. Keep both in sync.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace svkt::proto {

inline constexpr char kStreamMagic[4] = {'S', 'V', 'K', 'T'};
inline constexpr char kFileMagic[8] = {'S', 'V', 'K', 'T', 'F', 'I', 'L', 'E'};
inline constexpr char kAnnounceMagic[8] = {'S', 'V', 'K', 'T', 'A', 'N', 'N', '1'};
inline constexpr uint16_t kVersion = 1;
inline constexpr uint16_t kDefaultPort = 47474;
inline constexpr uint16_t kPortRange = 16;
inline constexpr uint16_t kDiscoveryPort = 47473;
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
    // file only
    TimeOffset = 0x20,
    // consumer -> producer
    Ping = 0x81,
    SaveRequest = 0x82,
    SetMinLevel = 0x83,
    Bye = 0x84,
};

enum class Rec : uint8_t {
    Zone = 1,
    Instant = 2,
    Counter = 3,
    Message = 4,
    Frame = 5,
    Flow = 6,
    FiberSlice = 7,
};

enum class TrackKind : uint8_t { Thread = 0, Fiber = 1, Custom = 2 };
enum class FlowPhase : uint8_t { Begin = 1, Step = 2, End = 3 };
enum class ArgType : uint8_t { I64 = 1, U64 = 2, F64 = 3, Bool = 4, StrInline = 5, StrId = 6 };
enum class SaveFormat : uint8_t { Native = 0, ChromeJson = 1 };
enum class ErrorCode : uint32_t { Busy = 1, VersionMismatch = 2, Protocol = 3 };

namespace flags {
inline constexpr uint16_t HasArgs = 0x0001;
inline constexpr uint16_t Truncated = 0x0002;
}  // namespace flags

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
    // str: u16 length + bytes (truncated to 65535 bytes)
    void str(std::string_view s) {
        size_t n = s.size() > 0xFFFF ? 0xFFFF : s.size();
        u16(static_cast<uint16_t>(n));
        bytes(s.data(), n);
    }

    // Begin a framed message: reserves the u32 size, writes type. Returns a token for end_message.
    size_t begin_message(Msg type) {
        size_t pos = out_.size();
        u32(0);
        u8(static_cast<uint8_t>(type));
        return pos;
    }
    void end_message(size_t token) {
        uint32_t size = static_cast<uint32_t>(out_.size() - token - 4);
        patch_u32(token, size);
    }
    // Begin an event record inside an Events message.
    size_t begin_record(Rec kind) {
        u8(static_cast<uint8_t>(kind));
        size_t pos = out_.size();
        u16(0);
        return pos;
    }
    void end_record(size_t token) {
        size_t body = out_.size() - token - 2;
        uint16_t b = static_cast<uint16_t>(body > 0xFFFF ? 0xFFFF : body);
        patch_u16(token, b);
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

    uint8_t u8() { uint8_t v = 0; get(&v, 1); return v; }
    uint16_t u16() { uint16_t v = 0; get(&v, 2); return v; }
    uint32_t u32() { uint32_t v = 0; get(&v, 4); return v; }
    uint64_t u64() { uint64_t v = 0; get(&v, 8); return v; }
    int64_t i64() { int64_t v = 0; get(&v, 8); return v; }
    double f64() { double v = 0; get(&v, 8); return v; }
    std::string_view str() {
        uint16_t n = u16();
        if (!ok_ || remaining() < n) { ok_ = false; return {}; }
        std::string_view s(reinterpret_cast<const char*>(p_), n);
        p_ += n;
        return s;
    }
    Reader sub(size_t n) {
        if (!ok_ || remaining() < n) { ok_ = false; return Reader(); }
        Reader r(p_, n);
        p_ += n;
        return r;
    }
    void skip(size_t n) {
        if (remaining() < n) { ok_ = false; p_ = end_; return; }
        p_ += n;
    }
    size_t remaining() const { return static_cast<size_t>(end_ - p_); }
    bool empty() const { return p_ >= end_; }
    bool ok() const { return ok_; }
    const uint8_t* data() const { return p_; }

private:
    void get(void* v, size_t n) {
        if (!ok_ || remaining() < n) { ok_ = false; p_ = end_; return; }
        std::memcpy(v, p_, n);
        p_ += n;
    }
    const uint8_t* p_ = nullptr;
    const uint8_t* end_ = nullptr;
    bool ok_ = true;
};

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
