// SVKT — low-overhead instrumentation-based tracing. Public C++ API.
//
// Design: docs/DESIGN.md section 1; wire/file format: docs/PROTOCOL.md.
//
// Quick start
//   svkt::init();                                   // once, early in main()
//   void f() { SVKT_FUNCTION(); ... }               // static zone named "f"
//   { SVKT_ZONE_NAMED(z, "decode"); z.arg("bytes", n); }
//   svkt::save("trace.svkt");                       // snapshot of everything retained
//
// Hot-path guarantees: recording a zone/instant/counter/message takes no lock, performs
// no heap allocation and no system call (except the rare chunk handoff, which takes a
// short global mutex, ~once per 1000 small events). Nothing stored in trace memory is a
// pointer: names, keys and strings are copied.
//
// Compile-time switches
//   SVKT_ENABLED=0            all SVKT_* macros compile to no code (functions remain available)
//   SVKT_MIN_COMPILE_LEVEL=n  macros whose (constant) level is < n compile to nothing
//                             (0 Detail, 1 Normal, 2 Important, 3 Critical)
// A compiled-out macro evaluates none of its arguments (a co_await in one is skipped), and variables
// used only in its arguments still count as used (no unused-variable warnings). See "Macros" below
// for the rules (one zone macro per line; which arguments are evaluated at run time).
//
// Level arguments of the macros must be constant expressions (e.g. svkt::Level::Detail).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef SVKT_ENABLED
#define SVKT_ENABLED 1
#endif
#ifndef SVKT_MIN_COMPILE_LEVEL
#define SVKT_MIN_COMPILE_LEVEL 0
#endif

namespace svkt {

enum class Level : uint8_t { Detail = 0, Normal = 1, Important = 2, Critical = 3 };

// What a record is (PROTOCOL 5.1, record flags bits 4-5), independent of its Level: the level says how
// long and at which stream level a record is kept, the severity whether it is a warning or an error.
// Set by SVKT_WARN* / SVKT_ERROR* / SVKT_MESSAGE_SEV / ZoneEx::severity(); every other record is Info.
enum class Severity : uint8_t { Info = 0, Warning = 1, Error = 2 };

// One retention tier. `bytes` is the tier's share of the shared chunk pool (rounded down to
// whole chunks, at least one chunk). Tier 0 receives every recorded event with level >=
// min_level; tier k+1 is fed by demotion out of tier k (only events with level >= its
// min_level survive). min_levels should be non-decreasing (they are clamped to be).
struct TierConfig {
    uint64_t bytes;
    Level min_level;
};

struct Config {
    std::string process_name;             // default: executable name
    uint32_t chunk_size = 32 * 1024;      // all trace memory is one pool of chunks of this size (4 KiB .. 1 MiB)
    std::vector<TierConfig> tiers = {     // SHARED by all threads (1..8 tiers)
        {64ull << 20, Level::Detail},     // short term, full detail
        {16ull << 20, Level::Normal},     // medium term
        {8ull << 20, Level::Important}};  // long term
    uint32_t reserve_chunks = 16;         // background service keeps this many free chunks
    uint32_t max_threads = 1024;          // fixed-size thread metadata table
    // Fixed-size table of ALIVE fibers' metadata (at most 2^22 - 2 entries; ~1.2 KiB each): bounds the
    // fibers that have a name and open-zone tracking while alive (more alive fibers get a fallback name
    // until they end). An ended fiber's metadata is kept in trace memory with its data (DESIGN 1.8).
    uint32_t max_fibers = 4096;
    // VirtualLock / mlock the chunk pool (stats().memory_locked tells whether it worked). Windows:
    // the process minimum working set is raised by the pool size, and a soft maximum too; a hard
    // maximum (QUOTA_LIMITS_HARDWS_MAX_ENABLE) is respected, so locking fails if the pool does
    // not fit under it. The previous limits are restored if locking fails.
    bool lock_memory = false;
    bool enable_server = true;
    // IPv4 address the server listens on. The default is loopback: only consumers on this machine can
    // connect. The stream is neither authenticated nor encrypted, so listening on the network is an
    // explicit choice: "0.0.0.0" (every interface) or one interface's address. For a remote viewer
    // prefer an SSH tunnel to the loopback port (README "Remote access").
    std::string bind_address = "127.0.0.1";
    uint16_t port = 47474;  // tries port..port+port_range-1; 0 = ephemeral
    uint16_t port_range = 16;
    // Local registry file (PROTOCOL 7.2): how consumers on this machine find the process.
    bool enable_discovery = true;
    // Also announce by multicast (PROTOCOL 7.1; needs enable_discovery), only where the server listens:
    // on every up interface for 0.0.0.0, on loopback only for a 127.x.x.x address (the producer is then
    // not visible on the network), else on that interface only.
    bool discovery_multicast = false;
    // Consumers (viewers, `svkt capture`) served at the same time (1 .. 64). Each one that connects costs a copy
    // of the retained data while its history is sent (up to the pool size) and its own streaming work on the
    // server thread; free slots cost nothing. One more connection gets Busy (PROTOCOL 3).
    uint32_t max_consumers = 4;
    uint32_t stream_interval_ms = 2;              // streamer poll period
    bool use_tsc = true;                          // rdtsc when an invariant TSC is available
    bool allow_remote_save = true;                // SaveRequest from loopback peers
    bool allow_remote_save_from_network = false;  // SaveRequest from non-loopback peers
    // default: Windows %TEMP%/svkt; POSIX <TMPDIR or /tmp>/svkt-<euid> (created 0700, refused unless it is
    // a real directory owned by the user). A configured directory is used as-is. UTF-8 (as save()).
    std::string save_directory;
    uint32_t save_max_files = 50;
    uint64_t save_max_bytes = 2ull << 30;
    Level min_level = Level::Detail;  // runtime recording filter
    // Process metrics: a library thread ("svkt-metrics") samples the process' memory, CPU time, page
    // faults, I/O and more (the set differs per OS) every metrics_interval_ms (10 ms .. 1 h; 0 = off)
    // and records them as counters named "sys.*". Samples are recorded at Level::Detail, except one
    // every metrics_important_ms (0 = none), which is recorded at Level::Important so the long-term
    // tier keeps it; its rates (CPU %, faults/s, ...) are averaged since the previous such sample.
    uint32_t metrics_interval_ms = 100;
    uint32_t metrics_important_ms = 1000;
};

// Initializes the library (allocates and pre-faults the chunk pool, calibrates clocks,
// starts the background service thread). Returns true on success. Calling init() while
// already active returns true and ignores the new config. After shutdown(), init()
// re-activates recording with the existing pool and takes ONLY min_level from the new
// config: every other field (memory and tiers, but also enable_server, bind_address, port,
// enable_discovery, discovery_multicast and the save settings) keeps the value of the first successful init(),
// so the server comes back with the first call's network settings (or stays off), and
// init() still returns true.
bool init(const Config& cfg = {});
// Stops recording and the background threads. Memory is never freed, so late events from
// other threads are safe (they are ignored). Retained data can still be saved. A later
// init() re-activates with the first configuration (see init()).
void shutdown();
bool is_active();
void set_min_level(Level level);
Level min_level();
// Names the calling thread (copied, <= 63 bytes). May be called before init(). Never waits for a
// busy internal lock: the new name may then become visible only at the thread's next chunk
// switch or at its exit.
void set_thread_name(std::string_view name);
// Optional: claims the thread-table slot and a chunk for the calling thread now (otherwise its
// first event does). Both wait for a busy internal lock (rarely, once per thread), so the thread
// is registered when this returns and its first event is not lost to lock contention.
void register_thread(std::string_view name = {});

// Snapshot of all retained data (all tiers, all threads, open zones, clock log). Runs on the
// calling thread and may be slow; application threads are never blocked beyond the short
// per-chunk pin critical sections. Never throw: false also when memory for the copy ran out (a
// file the call created is then removed again; an existing file it overwrote, a symlink or a
// device is never removed; after a write error the file stays, possibly incomplete).
// `path` is UTF-8 on every platform. On Windows, std::filesystem::path::string() is in the ANSI
// code page and fails or names another file for non-ASCII paths: pass
// reinterpret_cast<const char*>(p.u8string().c_str()) instead.
bool save(const char* path) noexcept;                // native .svkt (PROTOCOL 8)
bool export_chrome_json(const char* path) noexcept;  // Chrome Trace Event JSON (PROTOCOL 9)
uint64_t new_flow_id();                              // PROTOCOL 5.4
uint64_t now_ticks();                                // current timestamp in producer ticks
double ns_per_tick();                                // calibrated tick period
uint64_t instance_id();                              // random per process run, non-zero

// Adds a line to the system info the producer reports (PROTOCOL 4 SystemInfo, next to the machine's OS, CPU and
// RAM), e.g. set_system_info("version", "2.3.1") or the configuration in use. Shown in the viewer (process tooltip,
// Sources panel) and by `svkt info`, kept in saves and Chrome exports. May be called before init() and from any
// thread; a key set again keeps its place and takes the new value, an empty value removes it, and a connected
// viewer gets the change within about 100 ms. Returns false for an empty key, a key the library reports itself
// (os, arch, cpu, logical_cpus, ram_bytes, page_size), a new key beyond 128, or when out of memory. Key and value
// are copied (UTF-8; on the wire each is cut to 4096 bytes). Not for hot paths: it locks and allocates.
bool set_system_info(std::string_view key, std::string_view value);

struct Stats {
    uint64_t events_written, events_demoted, events_discarded, events_streamed, events_dropped_stream,
        events_dropped_no_chunk, events_dropped_reentrant;
    uint64_t chunks_total, chunks_free;
    uint32_t threads, fibers;
    bool client_connected;
    uint16_t port;
    bool memory_locked;
};
Stats stats();

// Static description of an instrumentation site. Defined by the macros as a function-local
// `static constinit` object; registered (copied into the library) on first use.
struct SourceLoc {
    const char* name;  // static name ("" or nullptr for runtime-named sites)
    const char* function;
    const char* file;
    uint32_t line;
    uint32_t color;  // 0xRRGGBB, 0 = automatic
    Level level;
    mutable std::atomic<uint32_t> id{0};  // 0 = not yet registered
};

class Fiber;

namespace detail {

struct Context;

// Inline payload buffer of ZoneEx / instants: TLV-encoded runtime name, flows and args.
inline constexpr uint32_t kZonePayloadBytes = 256;
struct Payload {
    uint16_t len = 0;
    uint16_t flags = 0;              // wire flags (TRUNCATED, severity)
    uint8_t buf[kZonePayloadBytes];  // intentionally not initialized
    Payload() noexcept {}
};

// Payload TLV encoding (see src/client/record.hpp; values mirror svkt::proto, checked there).
// Inline so that constant-length keys/values compile to plain stores.
inline constexpr uint8_t kPlTagName = 1, kPlTagFlow = 2, kPlTagArg = 3;
inline constexpr uint8_t kPlArgI64 = 1, kPlArgU64 = 2, kPlArgF64 = 3, kPlArgBool = 4, kPlArgStr = 5;
inline constexpr uint16_t kPlTruncated = 0x0002;
inline constexpr uint16_t kPlSeverityShift = 4, kPlSeverityMask = 0x0030;

// Wire flag bits of a severity (a value outside the enum counts as Error).
constexpr uint16_t severity_flags(Severity s) noexcept {
    const unsigned v = static_cast<unsigned>(s);
    return static_cast<uint16_t>((v > 2u ? 2u : v) << kPlSeverityShift);
}

// Largest prefix length <= max that does not split a UTF-8 sequence.
inline size_t utf8_fit(std::string_view s, size_t max) noexcept {
    if (s.size() <= max) return s.size();
    size_t n = max;
    while (n > 0 && (static_cast<uint8_t>(s[n]) & 0xC0) == 0x80) --n;
    return n;
}
inline uint32_t pl_room(const Payload& p) noexcept { return kZonePayloadBytes - p.len; }
inline void pl_put(Payload& p, const void* src, size_t n) noexcept {
    std::memcpy(p.buf + p.len, src, n);
    p.len = static_cast<uint16_t>(p.len + n);
}
inline void pl_put8(Payload& p, uint8_t v) noexcept { p.buf[p.len++] = v; }

inline void pl_name(Payload& p, std::string_view name) noexcept {
    const uint32_t r = pl_room(p);
    if (r < 3) {
        p.flags |= kPlTruncated;
        return;
    }
    const size_t n = utf8_fit(name, r - 3);
    if (n < name.size()) p.flags |= kPlTruncated;
    pl_put8(p, kPlTagName);
    const uint16_t n16 = static_cast<uint16_t>(n);
    pl_put(p, &n16, 2);
    if (n) pl_put(p, name.data(), n);  // data() may be null for an empty view
}

inline void pl_flow(Payload& p, uint8_t phase, uint64_t flow_id) noexcept {
    if (pl_room(p) < 10) {
        p.flags |= kPlTruncated;
        return;
    }
    pl_put8(p, kPlTagFlow);
    pl_put8(p, phase);
    pl_put(p, &flow_id, 8);
}

// Writes an ARG item header (tag, type, key). The key is truncated to <= 255 bytes and to what
// fits next to `value_min` value bytes; the arg is dropped (TRUNCATED) if nothing fits.
inline bool pl_arg_head(Payload& p, std::string_view key, uint8_t type, size_t value_min) noexcept {
    const uint32_t r = pl_room(p);
    if (r < 3 + value_min + (key.empty() ? 0 : 1)) {
        p.flags |= kPlTruncated;
        return false;
    }
    const size_t lim = r - 3 - value_min;
    const size_t kl = utf8_fit(key, lim < 255 ? lim : 255);
    if (kl < key.size()) {
        p.flags |= kPlTruncated;
        if (kl == 0) return false;
    }
    uint8_t h[3] = {kPlTagArg, type, static_cast<uint8_t>(kl)};
    pl_put(p, h, 3);
    if (kl) pl_put(p, key.data(), kl);
    return true;
}
inline void pl_arg_i64(Payload& p, std::string_view key, int64_t v) noexcept {
    if (pl_arg_head(p, key, kPlArgI64, 8)) pl_put(p, &v, 8);
}
inline void pl_arg_u64(Payload& p, std::string_view key, uint64_t v) noexcept {
    if (pl_arg_head(p, key, kPlArgU64, 8)) pl_put(p, &v, 8);
}
inline void pl_arg_f64(Payload& p, std::string_view key, double v) noexcept {
    if (pl_arg_head(p, key, kPlArgF64, 8)) pl_put(p, &v, 8);
}
inline void pl_arg_bool(Payload& p, std::string_view key, bool v) noexcept {
    if (pl_arg_head(p, key, kPlArgBool, 1)) pl_put8(p, v ? 1 : 0);
}
inline void pl_arg_str(Payload& p, std::string_view key, std::string_view v) noexcept {
    if (!pl_arg_head(p, key, kPlArgStr, 2)) return;
    const size_t n = utf8_fit(v, pl_room(p) - 2);
    if (n < v.size()) p.flags |= kPlTruncated;
    const uint16_t n16 = static_cast<uint16_t>(n);
    pl_put(p, &n16, 2);
    if (n) pl_put(p, v.data(), n);
}

template <class>
inline constexpr bool kAlwaysFalse = false;

template <class T>
inline void pl_arg(Payload& p, std::string_view key, const T& v) noexcept {
    using D = std::decay_t<T>;
    if constexpr (std::is_same_v<D, bool>) {
        pl_arg_bool(p, key, v);
    } else if constexpr (std::is_enum_v<D>) {
        pl_arg(p, key, static_cast<std::underlying_type_t<D>>(v));
    } else if constexpr (std::is_integral_v<D>) {
        if constexpr (std::is_signed_v<D>) pl_arg_i64(p, key, static_cast<int64_t>(v));
        else pl_arg_u64(p, key, static_cast<uint64_t>(v));
    } else if constexpr (std::is_floating_point_v<D>) {
        pl_arg_f64(p, key, static_cast<double>(v));
    } else if constexpr (std::is_same_v<D, const char*> || std::is_same_v<D, char*>) {
        const char* s = v;
        pl_arg_str(p, key, s ? std::string_view(s) : std::string_view());
    } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
        pl_arg_str(p, key, std::string_view(v));
    } else {
        static_assert(kAlwaysFalse<T>, "svkt: unsupported arg value type (use integer, float, bool or string-like)");
    }
}

inline void pl_args(Payload&) noexcept {}
template <class K, class V, class... Rest>
inline void pl_args(Payload& p, const K& key, const V& value, const Rest&... rest) noexcept {
    pl_arg(p, std::string_view(key), value);
    pl_args(p, rest...);
}

// Per-zone state captured at begin. `ctx == nullptr` means the zone is inactive.
struct ZoneState {
    Context* ctx;
    uint64_t track;
    uint64_t t_begin;
    uint32_t loc;
    uint16_t depth;
    uint8_t level;
    uint8_t mode;  // 0 = current context of the thread, 1 = explicit fiber
};

void zone_begin(ZoneState& z, const SourceLoc& loc) noexcept;
void zone_begin_fiber(ZoneState& z, const SourceLoc& loc, Fiber& fiber) noexcept;
void zone_end(ZoneState& z) noexcept;
void zone_end_payload(ZoneState& z, const Payload& p) noexcept;
void instant(const SourceLoc& loc, const Payload* p) noexcept;
// The same with a severity (separate entry points: the Info ones above do no extra work).
void instant_sev(const SourceLoc& loc, Severity sev, const Payload* p) noexcept;
void counter(const SourceLoc& loc, double value, std::string_view runtime_name) noexcept;
void message(const SourceLoc& loc, std::string_view text) noexcept;
void messagef(const SourceLoc& loc, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void message_sev(const SourceLoc& loc, Severity sev, std::string_view text) noexcept;
void messagef_sev(const SourceLoc& loc, Severity sev, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
void frame(const SourceLoc& loc) noexcept;
void flow(const SourceLoc& loc, uint8_t phase, uint64_t flow_id) noexcept;

// Low-level fiber context switching, used by include/svkt/coro.hpp (automatic mode) and
// FiberScope-like helpers. fiber_enter() makes `fiber` the calling thread's current context
// (ordinary zones then record on the fiber's track) and returns true; it returns false (and
// changes nothing) if another thread currently holds the fiber, the per-thread context stack
// (16 entries) is full, or the library is inactive. Every successful fiber_enter() must be
// paired with fiber_leave() on the same thread, which records a FiberSlice on the thread's
// track and restores the previous context.
bool fiber_enter(Fiber& fiber) noexcept;
void fiber_leave() noexcept;
// fiber_leave() only if the calling thread's innermost entered fiber has track fiber_track (used by
// FiberScope: a Fiber destroyed inside its scope has been left already by ~Fiber).
void fiber_leave_scope(uint64_t fiber_track) noexcept;
// Track id of the calling thread's current context (thread or entered fiber); 0 if unknown.
uint64_t current_track() noexcept;

}  // namespace detail

// Scoped zone with a static name (no payload). Recorded once, at scope end.
class Zone {
public:
    explicit Zone(const SourceLoc& loc) noexcept { detail::zone_begin(s_, loc); }
    Zone(const SourceLoc& loc, Fiber& fiber) noexcept { detail::zone_begin_fiber(s_, loc, fiber); }
    ~Zone() {
        if (s_.ctx) detail::zone_end(s_);
    }
    Zone(const Zone&) = delete;
    Zone& operator=(const Zone&) = delete;
    bool active() const noexcept { return s_.ctx != nullptr; }

private:
    detail::ZoneState s_;
};

// Scoped zone with a 256-byte inline payload: runtime name, args and zone-bound flows.
// Everything is copied; excess is truncated and flagged TRUNCATED.
class ZoneEx {
public:
    explicit ZoneEx(const SourceLoc& loc) noexcept { detail::zone_begin(s_, loc); }
    ZoneEx(const SourceLoc& loc, Fiber& fiber) noexcept { detail::zone_begin_fiber(s_, loc, fiber); }
    ~ZoneEx() {
        if (s_.ctx) detail::zone_end_payload(s_, p_);
    }
    ZoneEx(const ZoneEx&) = delete;
    ZoneEx& operator=(const ZoneEx&) = delete;

    bool active() const noexcept { return s_.ctx != nullptr; }
    ZoneEx& name(std::string_view n) noexcept {
        if (s_.ctx) detail::pl_name(p_, n);
        return *this;
    }
    template <class T>
    ZoneEx& arg(std::string_view key, const T& value) noexcept {
        if (s_.ctx) detail::pl_arg(p_, key, value);
        return *this;
    }
    template <class... KV>
    ZoneEx& args(const KV&... kv) noexcept {
        static_assert(sizeof...(KV) % 2 == 0, "svkt: args() takes key/value pairs");
        if (s_.ctx) detail::pl_args(p_, kv...);
        return *this;
    }
    ZoneEx& flow_begin(uint64_t id) noexcept { return flow(1, id); }
    ZoneEx& flow_step(uint64_t id) noexcept { return flow(2, id); }
    ZoneEx& flow_end(uint64_t id) noexcept { return flow(3, id); }
    // Marks the zone as a warning or an error (e.g. the step failed); the last call wins. Written with
    // the zone's end; the zone keeps its level.
    ZoneEx& severity(Severity s) noexcept {
        if (s_.ctx) p_.flags = static_cast<uint16_t>((p_.flags & ~detail::kPlSeverityMask) | detail::severity_flags(s));
        return *this;
    }
    // Used by SVKT_ZONE_DYN* / SVKT_ZONE_NAMED_DYN / SVKT_ZONE_ARGS, whose expansion ends in
    // `(z.active() ? z.name(n) : z.self_())`: the name is evaluated only for an active zone, and a
    // member call can still be chained onto the macro (SVKT_ZONE_ARGS(...).flow_begin(id)).
    ZoneEx& self_() noexcept { return *this; }

private:
    ZoneEx& flow(uint8_t phase, uint64_t id) noexcept {
        if (s_.ctx && id) detail::pl_flow(p_, phase, id);
        return *this;
    }
    detail::ZoneState s_;
    detail::Payload p_;
};

// A virtual track (coroutine, task, connection...). Zones recorded with SVKT_FIBER_ZONE
// carry the fiber's track id and depth regardless of the OS thread that runs them.
// Declare it as a local in the coroutine body (it lives in the coroutine frame).
// Fibers created before init() are inert.
// Destroying a Fiber that is still entered (fiber_enter without fiber_leave) on the calling
// thread leaves it there; destroying one that is entered on another thread is a usage error.
// Kind of a Fiber's track: Fiber (a coroutine, task, connection...), or Async for one operation of a
// group (a command, request, job; what svkt::AsyncZone creates), which viewers mark as async.
enum class FiberKind : uint8_t { Fiber, Async };

class Fiber {
public:
    explicit Fiber(std::string_view name) noexcept;
    // parent_track: 0 = the calling thread's current track.
    Fiber(std::string_view name, uint64_t parent_track) noexcept;
    Fiber(std::string_view name, uint64_t parent_track, FiberKind kind) noexcept;
    ~Fiber();
    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;

    uint64_t track_id() const noexcept { return track_; }
    void set_name(std::string_view name) noexcept;
    detail::Context* context() const noexcept { return ctx_; }

private:
    void create(std::string_view name, uint64_t parent_track, FiberKind kind) noexcept;
    detail::Context* ctx_ = nullptr;
    uint64_t track_ = 0;
    // Fallback context (no open-zone stack) used when the fiber table is full.
    alignas(8) unsigned char fallback_[64];
    uint32_t entry_ = 0xFFFFFFFFu;
};

// A zone that is not a scope: a command, request or job that begins in one place and ends in another,
// possibly on another thread, while others of its kind overlap it (DESIGN 1.8 "Async zones"). Each one
// is a Fiber of kind Async named after its group, holding one zone at depth 0; viewers show the group
// like a fiber group, marked async, whose rows never put two overlapping ones side by side.
//
//   struct Command { std::string name; svkt::AsyncZone trace; ... };
//   SVKT_ASYNC_BEGIN(cmd.trace, "Commands", cmd.name).arg("id", cmd.id);   // when it arrives
//   cmd.trace.end();                                                         // when done (any thread)
//
// Begun with SVKT_ASYNC_BEGIN (the location lives at the call site); ended by end() or by destruction.
// begin and end may run on different threads but not at the same time, and the object must stay
// where it is (not copyable or movable: keep it in the object it traces, a std::optional or a
// std::unique_ptr). Begin it again after it ended for the next one. A runtime name and args are
// written with the zone's end: until then (a live view of a running one) the zone is named after the
// group. fiber() is the fiber, for FiberScope / SVKT_FIBER_ZONE / coro::note_wake while it runs.
// Not active (no fiber, nothing recorded) when the library is inactive or the level is filtered out.
class AsyncZone {
public:
    AsyncZone() noexcept {}
    ~AsyncZone() { end(); }
    AsyncZone(const AsyncZone&) = delete;
    AsyncZone& operator=(const AsyncZone&) = delete;

    // Ends the previous one if it is still open, then begins: a fiber named loc.name (the group; at
    // most 47 bytes kept), parent = the calling thread's current track, and a zone at loc on it.
    AsyncZone& begin(const SourceLoc& loc) noexcept {
        end();
        Fiber* f = ::new (static_cast<void*>(fiber_buf_)) Fiber(loc.name ? loc.name : "", 0, FiberKind::Async);
        ZoneEx* z = ::new (static_cast<void*>(zone_buf_)) ZoneEx(loc, *f);
        if (!z->active()) {
            z->~ZoneEx();
            f->~Fiber();
            return *this;
        }
        open_ = true;
        return *this;
    }
    // Ends the zone and the fiber; does nothing if not open.
    void end() noexcept {
        if (!open_) return;
        open_ = false;
        zone()->~ZoneEx();
        std::launder(reinterpret_cast<Fiber*>(fiber_buf_))->~Fiber();
    }
    bool active() const noexcept { return open_; }
    Fiber* fiber() noexcept { return open_ ? std::launder(reinterpret_cast<Fiber*>(fiber_buf_)) : nullptr; }

    // As ZoneEx (copied now, written at the end); an empty name keeps the group's.
    AsyncZone& name(std::string_view n) noexcept {
        if (open_ && !n.empty()) zone()->name(n);
        return *this;
    }
    template <class T>
    AsyncZone& arg(std::string_view key, const T& value) noexcept {
        if (open_) zone()->arg(key, value);
        return *this;
    }
    template <class... KV>
    AsyncZone& args(const KV&... kv) noexcept {
        if (open_) zone()->args(kv...);
        return *this;
    }
    AsyncZone& flow_begin(uint64_t id) noexcept {
        if (open_) zone()->flow_begin(id);
        return *this;
    }
    AsyncZone& flow_step(uint64_t id) noexcept {
        if (open_) zone()->flow_step(id);
        return *this;
    }
    AsyncZone& flow_end(uint64_t id) noexcept {
        if (open_) zone()->flow_end(id);
        return *this;
    }
    AsyncZone& severity(Severity s) noexcept {
        if (open_) zone()->severity(s);
        return *this;
    }
    AsyncZone& self_() noexcept { return *this; }  // used by SVKT_ASYNC_BEGIN (see ZoneEx::self_)

private:
    ZoneEx* zone() noexcept { return std::launder(reinterpret_cast<ZoneEx*>(zone_buf_)); }
    alignas(Fiber) unsigned char fiber_buf_[sizeof(Fiber)];
    alignas(ZoneEx) unsigned char zone_buf_[sizeof(ZoneEx)];
    bool open_ = false;
};

namespace detail {

// Argument sinks of the SVKT_ENABLED=0 macros. They are only named inside `if constexpr (false)`, a
// discarded statement: nothing is evaluated, but variables used only for tracing count as used (no
// unused-variable warning). Not an unevaluated operand (sizeof), which would reject co_await and
// make clang warn about side effects (-Wunevaluated-expression). Runtime zone names go to a
// std::string_view parameter like ZoneEx::name, so a braced list such as SVKT_ZONE_DYN({}) compiles
// in every mode.
template <class... A>
constexpr void unused_(const A&...) noexcept {}
constexpr void unused_name_(std::string_view) noexcept {}

// No-op stand-in used when a macro is compiled out (SVKT_ENABLED=0 or level stripped). The macros
// declare zone variables [[maybe_unused]]: clang warns about an unused NullZone otherwise.
class NullZone {
public:
    template <class... A>
    explicit constexpr NullZone(A&&...) noexcept {}
    constexpr bool active() const noexcept { return false; }
    template <class T>
    constexpr NullZone& name(const T&) noexcept {
        return *this;
    }
    constexpr NullZone& name(std::string_view) noexcept { return *this; }   // braced lists: name({buf})
    constexpr NullZone& self_() noexcept { return *this; }                  // used by the macros (see ZoneEx::self_)
    constexpr NullZone& begin(const SourceLoc&) noexcept { return *this; }  // SVKT_ASYNC_BEGIN, level stripped
    template <class K, class T>
    constexpr NullZone& arg(const K&, const T&) noexcept {
        return *this;
    }
    template <class... KV>
    constexpr NullZone& args(const KV&...) noexcept {
        return *this;
    }
    constexpr NullZone& flow_begin(uint64_t) noexcept { return *this; }
    constexpr NullZone& flow_step(uint64_t) noexcept { return *this; }
    constexpr NullZone& flow_end(uint64_t) noexcept { return *this; }
    constexpr NullZone& severity(Severity) noexcept { return *this; }
};

// (a function, so comparing an 8-bit level against 0 does not trigger -Wtype-limits; the
// threshold is an argument so TUs with different SVKT_MIN_COMPILE_LEVEL don't violate the ODR)
constexpr bool level_ge(int level, int min_level) noexcept { return level >= min_level; }

template <bool On>
using ZoneSel = std::conditional_t<On, Zone, NullZone>;
template <bool On>
using ZoneExSel = std::conditional_t<On, ZoneEx, NullZone>;

// SVKT_FIBER_ZONE*: the fiber expression is evaluated only when the macro is compiled in (the
// macro passes `On ? fiber_ptr_(fiber) : nullptr`); a stripped zone gets a NullZone(loc, 0).
inline Fiber* fiber_ptr_(Fiber& f) noexcept { return &f; }
template <bool On>
constexpr decltype(auto) fiber_arg_(Fiber* f) noexcept {
    if constexpr (On) return (*f);
    else return 0;
}

// SVKT_ASYNC_BEGIN*: the same for the AsyncZone expression; a stripped one gets a NullZone.
inline AsyncZone* async_ptr_(AsyncZone& a) noexcept { return &a; }
template <bool On>
constexpr decltype(auto) async_arg_(AsyncZone* a) noexcept {
    if constexpr (On) return (*a);
    else return NullZone{};
}

inline void instant_args(const SourceLoc& loc) noexcept { instant(loc, nullptr); }
template <class... KV>
inline void instant_args(const SourceLoc& loc, const KV&... kv) noexcept {
    static_assert(sizeof...(KV) % 2 == 0, "svkt: instant args take key/value pairs");
    Payload p;
    pl_args(p, kv...);
    instant(loc, &p);
}
inline void instant_args_sev(const SourceLoc& loc, Severity sev) noexcept { instant_sev(loc, sev, nullptr); }
template <class... KV>
inline void instant_args_sev(const SourceLoc& loc, Severity sev, const KV&... kv) noexcept {
    static_assert(sizeof...(KV) % 2 == 0, "svkt: instant args take key/value pairs");
    Payload p;
    pl_args(p, kv...);
    instant_sev(loc, sev, &p);
}

}  // namespace detail
}  // namespace svkt

// ---------------------------------------------------------------------------------------
// Macros
//
// One zone macro per source line. SVKT_ZONE*, SVKT_FUNCTION*, SVKT_ZONE_DYN*, SVKT_ZONE_ARGS,
// SVKT_FIBER_ZONE and SVKT_ASYNC_BEGIN* declare locals named after __LINE__ (svkt_zone_<line>,
// svkt_fzone_<line>, svkt_async_<line>), so two of them on one line, also in nested blocks or a
// lambda on that line, or a user macro that expands to two of them, fail to compile
// ("redefinition") or warn about a hidden local (C4456 / -Wshadow).
// (__COUNTER__ is not used: in inline functions of headers it would give different names in
// different translation units.) The macros that are statements (instants, plots, messages, frames,
// flows) have no such limit.
//
// Argument evaluation:
// - SVKT_ENABLED=0: no argument is evaluated. The arguments are named only in a discarded
//   `if constexpr (false)` statement, so they are still compiled (a variable declared only under
//   `#if SVKT_ENABLED` cannot be used in a macro), locals used only in them count as used (no
//   unused-variable warning), and a co_await / co_yield in an argument compiles but is skipped.
// - Level stripped (constant level below SVKT_MIN_COMPILE_LEVEL): no argument is evaluated either.
//   Statement macros become `if constexpr (false)`, zone macros declare a NullZone, and the runtime
//   name / args / fiber of a zone sit behind a constant-false condition.
// - Compiled in: the runtime name of SVKT_ZONE_DYN* / SVKT_ZONE_NAMED_DYN / SVKT_ASYNC_BEGIN* and the
//   args of SVKT_ZONE_ARGS are evaluated only when the zone is active (not filtered by set_min_level(),
//   library initialized), so an expensive name such as std::format(...) costs nothing in a filtered
//   zone. Every other argument (the fiber of SVKT_FIBER_ZONE*, the AsyncZone of SVKT_ASYNC_BEGIN*,
//   instant args, plot values, message text and format args, flow ids, thread names) is evaluated
//   whenever the macro is compiled in,
//   like a function argument; the runtime filter is applied inside the call. Calls on a named zone
//   (z.arg(k, v), z.name(n)) always evaluate their arguments: guard expensive ones with
//   `if (z.active())`.
// SVKT_ZONE_DYN*, SVKT_ZONE_NAMED_DYN, SVKT_ZONE_ARGS and SVKT_ASYNC_BEGIN* end in an expression of
// the zone's type, so a member call can be chained onto them in every mode
// (SVKT_ZONE_ARGS("step", "id", i).flow_end(f););
// the other zone macros end in a declaration. A runtime name may be a braced list
// (SVKT_ZONE_NAMED_DYN(z, {})).
// ---------------------------------------------------------------------------------------
#define SVKT_CAT2_(a, b) a##b
#define SVKT_CAT_(a, b) SVKT_CAT2_(a, b)
#define SVKT_UNIQ_(prefix) SVKT_CAT_(prefix, __LINE__)
#define SVKT_LEVEL_ON_(lvl) (::svkt::detail::level_ge(static_cast<int>(lvl), SVKT_MIN_COMPILE_LEVEL))

#if defined(__clang__)
#define SVKT_NO_INIT_ [[clang::uninitialized]]
#elif defined(__GNUC__) && __GNUC__ >= 12
#define SVKT_NO_INIT_ [[gnu::uninitialized]]
#else
#define SVKT_NO_INIT_
#endif

#if SVKT_ENABLED

#define SVKT_LOC_(var, name, lvl, color)                                                                 \
    static constinit ::svkt::SourceLoc var {                                                             \
        name, __FUNCTION__, __FILE__, static_cast<uint32_t>(__LINE__), static_cast<uint32_t>(color), lvl \
    }

#define SVKT_ZONE_IMPL_(var, name, lvl, color)         \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, lvl, color); \
    [[maybe_unused]] ::svkt::detail::ZoneSel<SVKT_LEVEL_ON_(lvl)> var { SVKT_CAT_(var, _loc) }

#define SVKT_ZONEEX_IMPL_(var, name, lvl)          \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, lvl, 0); \
    SVKT_NO_INIT_ [[maybe_unused]] ::svkt::detail::ZoneExSel<SVKT_LEVEL_ON_(lvl)> var { SVKT_CAT_(var, _loc) }

#define SVKT_ZONE(name) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, ::svkt::Level::Normal, 0)
#define SVKT_ZONE_L(name, lvl) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, lvl, 0)
#define SVKT_ZONE_C(name, lvl, color) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, lvl, color)
#define SVKT_FUNCTION() SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), __FUNCTION__, ::svkt::Level::Normal, 0)
#define SVKT_FUNCTION_L(lvl) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), __FUNCTION__, lvl, 0)

// The name / args are evaluated only if the zone is active (NullZone::active() is constexpr false
// for a level-stripped zone). The expansion ends in an expression of the zone's type, so a member
// call can be chained onto the macro, as with the plain `z.name(n)` these macros used to end in.
#define SVKT_ZONE_DYN(name_sv) SVKT_ZONE_DYN_L(name_sv, ::svkt::Level::Normal)
#define SVKT_ZONE_DYN_L(name_sv, lvl)                   \
    SVKT_ZONEEX_IMPL_(SVKT_UNIQ_(svkt_zone_), "", lvl); \
    (SVKT_UNIQ_(svkt_zone_).active() ? SVKT_UNIQ_(svkt_zone_).name(name_sv) : SVKT_UNIQ_(svkt_zone_).self_())

#define SVKT_ZONE_NAMED(var, name) SVKT_ZONEEX_IMPL_(var, name, ::svkt::Level::Normal)
#define SVKT_ZONE_NAMED_L(var, name, lvl) SVKT_ZONEEX_IMPL_(var, name, lvl)
#define SVKT_ZONE_NAMED_DYN(var, name_sv)              \
    SVKT_ZONEEX_IMPL_(var, "", ::svkt::Level::Normal); \
    (var.active() ? var.name(name_sv) : var.self_())

#define SVKT_ZONE_ARGS(name, ...)                                           \
    SVKT_ZONEEX_IMPL_(SVKT_UNIQ_(svkt_zone_), name, ::svkt::Level::Normal); \
    (SVKT_UNIQ_(svkt_zone_).active() ? SVKT_UNIQ_(svkt_zone_).args(__VA_ARGS__) : SVKT_UNIQ_(svkt_zone_).self_())

#define SVKT_INSTANT(name) SVKT_INSTANT_L(name, ::svkt::Level::Normal)
#define SVKT_INSTANT_L(name, lvl)                             \
    do {                                                      \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                  \
            SVKT_LOC_(svkt_inst_loc_, name, lvl, 0);          \
            ::svkt::detail::instant(svkt_inst_loc_, nullptr); \
        }                                                     \
    } while (0)
#define SVKT_INSTANT_ARGS(name, ...)                                   \
    do {                                                               \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {         \
            SVKT_LOC_(svkt_inst_loc_, name, ::svkt::Level::Normal, 0); \
            ::svkt::detail::instant_args(svkt_inst_loc_, __VA_ARGS__); \
        }                                                              \
    } while (0)

// Warnings and errors: instants with severity Warning / Error (PROTOCOL 5.1), e.g.
//   SVKT_WARN("frame late");   SVKT_ERROR_ARGS("grab failed", "camera", id, "code", rc);
// Their level is Level::Critical unless given (the _L variants), so they survive tier demotion into the
// long-term tier and a stream level filter. An explicit level wins: SVKT_WARN_L("retry", Level::Detail)
// is a Detail record, demoted, filtered and stripped like any other (the caller's choice). The level
// filters apply unchanged: SVKT_MIN_COMPILE_LEVEL (a Critical macro is never stripped), set_min_level()
// and the stream level of a consumer. The args are evaluated as for SVKT_INSTANT_ARGS.
#define SVKT_WARN(name) SVKT_INSTANT_SEV_(name, ::svkt::Level::Critical, ::svkt::Severity::Warning)
#define SVKT_WARN_L(name, lvl) SVKT_INSTANT_SEV_(name, lvl, ::svkt::Severity::Warning)
#define SVKT_WARN_ARGS(name, ...) \
    SVKT_INSTANT_ARGS_SEV_(name, ::svkt::Level::Critical, ::svkt::Severity::Warning, __VA_ARGS__)
#define SVKT_WARN_ARGS_L(name, lvl, ...) SVKT_INSTANT_ARGS_SEV_(name, lvl, ::svkt::Severity::Warning, __VA_ARGS__)
#define SVKT_ERROR(name) SVKT_INSTANT_SEV_(name, ::svkt::Level::Critical, ::svkt::Severity::Error)
#define SVKT_ERROR_L(name, lvl) SVKT_INSTANT_SEV_(name, lvl, ::svkt::Severity::Error)
#define SVKT_ERROR_ARGS(name, ...) \
    SVKT_INSTANT_ARGS_SEV_(name, ::svkt::Level::Critical, ::svkt::Severity::Error, __VA_ARGS__)
#define SVKT_ERROR_ARGS_L(name, lvl, ...) SVKT_INSTANT_ARGS_SEV_(name, lvl, ::svkt::Severity::Error, __VA_ARGS__)

#define SVKT_INSTANT_SEV_(name, lvl, sev)                         \
    do {                                                          \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                      \
            SVKT_LOC_(svkt_inst_loc_, name, lvl, 0);              \
            ::svkt::detail::instant_sev(svkt_inst_loc_, sev, nullptr); \
        }                                                         \
    } while (0)
#define SVKT_INSTANT_ARGS_SEV_(name, lvl, sev, ...)                         \
    do {                                                                    \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                                \
            SVKT_LOC_(svkt_inst_loc_, name, lvl, 0);                        \
            ::svkt::detail::instant_args_sev(svkt_inst_loc_, sev, __VA_ARGS__); \
        }                                                                   \
    } while (0)

#define SVKT_PLOT(name, value)                                                       \
    do {                                                                             \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                       \
            SVKT_LOC_(svkt_plot_loc_, name, ::svkt::Level::Normal, 0);               \
            ::svkt::detail::counter(svkt_plot_loc_, static_cast<double>(value), {}); \
        }                                                                            \
    } while (0)
#define SVKT_PLOT_DYN(name_sv, value)                                                       \
    do {                                                                                    \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                              \
            SVKT_LOC_(svkt_plot_loc_, "", ::svkt::Level::Normal, 0);                        \
            ::svkt::detail::counter(svkt_plot_loc_, static_cast<double>(value), (name_sv)); \
        }                                                                                   \
    } while (0)

// Log message on the current thread's track. The text (SVKT_MESSAGEF: the formatted text) is
// limited to 1 KiB: longer text is cut on a UTF-8 code-point boundary and the record is flagged
// TRUNCATED.
#define SVKT_MESSAGE(lvl, text)                             \
    do {                                                    \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);           \
            ::svkt::detail::message(svkt_msg_loc_, (text)); \
        }                                                   \
    } while (0)
#define SVKT_MESSAGEF(lvl, ...)                                   \
    do {                                                          \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                      \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);                 \
            ::svkt::detail::messagef(svkt_msg_loc_, __VA_ARGS__); \
        }                                                         \
    } while (0)
// The same with a severity (svkt::Severity; may be a run-time value, evaluated like the text).
#define SVKT_MESSAGE_SEV(lvl, sev, text)                                   \
    do {                                                                   \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                               \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);                          \
            ::svkt::detail::message_sev(svkt_msg_loc_, (sev), (text));     \
        }                                                                  \
    } while (0)
#define SVKT_MESSAGEF_SEV(lvl, sev, ...)                                   \
    do {                                                                   \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                               \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);                          \
            ::svkt::detail::messagef_sev(svkt_msg_loc_, (sev), __VA_ARGS__); \
        }                                                                  \
    } while (0)
// Warning / error messages at Level::Critical (as SVKT_WARN / SVKT_ERROR; another level: SVKT_MESSAGE_SEV).
#define SVKT_WARN_MESSAGE(text) SVKT_MESSAGE_SEV(::svkt::Level::Critical, ::svkt::Severity::Warning, text)
#define SVKT_WARN_MESSAGEF(...) SVKT_MESSAGEF_SEV(::svkt::Level::Critical, ::svkt::Severity::Warning, __VA_ARGS__)
#define SVKT_ERROR_MESSAGE(text) SVKT_MESSAGE_SEV(::svkt::Level::Critical, ::svkt::Severity::Error, text)
#define SVKT_ERROR_MESSAGEF(...) SVKT_MESSAGEF_SEV(::svkt::Level::Critical, ::svkt::Severity::Error, __VA_ARGS__)

#define SVKT_FRAME(name)                                                   \
    do {                                                                   \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Important)) {          \
            SVKT_LOC_(svkt_frame_loc_, name, ::svkt::Level::Important, 0); \
            ::svkt::detail::frame(svkt_frame_loc_);                        \
        }                                                                  \
    } while (0)

#define SVKT_FLOW_IMPL_(name, phase, id)                               \
    do {                                                               \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {         \
            SVKT_LOC_(svkt_flow_loc_, name, ::svkt::Level::Normal, 0); \
            ::svkt::detail::flow(svkt_flow_loc_, phase, (id));         \
        }                                                              \
    } while (0)
#define SVKT_FLOW_BEGIN(id) SVKT_FLOW_IMPL_("", 1, id)
#define SVKT_FLOW_STEP(id) SVKT_FLOW_IMPL_("", 2, id)
#define SVKT_FLOW_END(id) SVKT_FLOW_IMPL_("", 3, id)
// The same with a name for the point (a string literal: what happens here, e.g. "post" where a task is handed to
// another scheduler). Viewers show it next to the point; it costs nothing per event (the name belongs to the
// static source location). The names of these three macros are provisional.
#define SVKT_FLOW_BEGIN_N(name, id) SVKT_FLOW_IMPL_(name, 1, id)
#define SVKT_FLOW_STEP_N(name, id) SVKT_FLOW_IMPL_(name, 2, id)
#define SVKT_FLOW_END_N(name, id) SVKT_FLOW_IMPL_(name, 3, id)

#define SVKT_THREAD_NAME(name) ::svkt::set_thread_name(name)

// The fiber expression is evaluated only when the zone is compiled in (see detail::fiber_arg_).
#define SVKT_FIBER_ARG_(fiber)                                         \
    ::svkt::detail::fiber_arg_<SVKT_LEVEL_ON_(::svkt::Level::Normal)>( \
        SVKT_LEVEL_ON_(::svkt::Level::Normal) ? ::svkt::detail::fiber_ptr_(fiber) : nullptr)
#define SVKT_FIBER_ZONE(fiber, name)                                                                          \
    SVKT_LOC_(SVKT_CAT_(SVKT_UNIQ_(svkt_fzone_), _loc), name, ::svkt::Level::Normal, 0);                      \
    [[maybe_unused]] ::svkt::detail::ZoneSel<SVKT_LEVEL_ON_(::svkt::Level::Normal)> SVKT_UNIQ_(svkt_fzone_) { \
        SVKT_CAT_(SVKT_UNIQ_(svkt_fzone_), _loc), SVKT_FIBER_ARG_(fiber)                                      \
    }
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name)                                                           \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, ::svkt::Level::Normal, 0);                                      \
    SVKT_NO_INIT_ [[maybe_unused]] ::svkt::detail::ZoneExSel<SVKT_LEVEL_ON_(::svkt::Level::Normal)> var { \
        SVKT_CAT_(var, _loc), SVKT_FIBER_ARG_(fiber)                                                      \
    }

// SVKT_ASYNC_BEGIN(async_zone, "group", name_sv): begins svkt::AsyncZone `async_zone` (an lvalue,
// evaluated once when the macro is compiled in) as a fiber named "group" (a string literal) with a
// zone named name_sv (evaluated only if the zone is active; empty keeps "group"). Ends in the
// AsyncZone, so .arg(...) / .flow_begin(id) can be chained.
#define SVKT_ASYNC_BEGIN(az, group, name_sv) SVKT_ASYNC_BEGIN_L(az, group, name_sv, ::svkt::Level::Normal)
#define SVKT_ASYNC_BEGIN_L(az, group, name_sv, lvl)                                   \
    SVKT_LOC_(SVKT_CAT_(SVKT_UNIQ_(svkt_async_), _loc), group, lvl, 0);               \
    auto&& SVKT_UNIQ_(svkt_async_) = ::svkt::detail::async_arg_<SVKT_LEVEL_ON_(lvl)>( \
        SVKT_LEVEL_ON_(lvl) ? ::svkt::detail::async_ptr_(az) : nullptr);              \
    (SVKT_UNIQ_(svkt_async_).begin(SVKT_CAT_(SVKT_UNIQ_(svkt_async_), _loc)).active() \
         ? SVKT_UNIQ_(svkt_async_).name(name_sv)                                      \
         : SVKT_UNIQ_(svkt_async_).self_())

#else  // !SVKT_ENABLED

// Every argument is named only inside `if constexpr (false)` (a discarded statement, see
// detail::unused_): nothing is evaluated, locals used only in tracing macros count as used, and
// co_await / co_yield in an argument still compile (the await is skipped, as at the macro's other
// arguments). SVKT_ZONE_DYN* / SVKT_ZONE_NAMED_DYN / SVKT_ZONE_ARGS end in a NullZone expression,
// so a chained member call compiles here too.
#define SVKT_DISCARD_(...)                        \
    do {                                          \
        if constexpr (false) {                    \
            ::svkt::detail::unused_(__VA_ARGS__); \
        }                                         \
    } while (0)
#define SVKT_DISCARD2_(first, ...)                \
    do {                                          \
        if constexpr (false) {                    \
            ::svkt::detail::unused_(first);       \
            ::svkt::detail::unused_(__VA_ARGS__); \
        }                                         \
    } while (0)

#define SVKT_ZONE(name) SVKT_DISCARD_(name)
#define SVKT_ZONE_L(name, lvl) SVKT_DISCARD_(name, lvl)
#define SVKT_ZONE_C(name, lvl, color) SVKT_DISCARD_(name, lvl, color)
#define SVKT_FUNCTION()
#define SVKT_FUNCTION_L(lvl) SVKT_DISCARD_(lvl)
#define SVKT_ZONE_DYN(name_sv) SVKT_ZONE_DYN_L(name_sv, ::svkt::Level::Normal)
#define SVKT_ZONE_DYN_L(name_sv, lvl)          \
    if constexpr (false) {                     \
        ::svkt::detail::unused_name_(name_sv); \
        ::svkt::detail::unused_(lvl);          \
    } else ::svkt::detail::NullZone{}.self_()
#define SVKT_ZONE_NAMED(var, name) \
    SVKT_DISCARD_(name);           \
    [[maybe_unused]] ::svkt::detail::NullZone var
#define SVKT_ZONE_NAMED_L(var, name, lvl) \
    SVKT_DISCARD_(name, lvl);             \
    [[maybe_unused]] ::svkt::detail::NullZone var
#define SVKT_ZONE_NAMED_DYN(var, name_sv)          \
    [[maybe_unused]] ::svkt::detail::NullZone var; \
    if constexpr (false) {                         \
        ::svkt::detail::unused_name_(name_sv);     \
    } else var.self_()
#define SVKT_ZONE_ARGS(name, ...)             \
    if constexpr (false) {                    \
        ::svkt::detail::unused_(name);        \
        ::svkt::detail::unused_(__VA_ARGS__); \
    } else ::svkt::detail::NullZone{}.self_()
#define SVKT_INSTANT(name) SVKT_DISCARD_(name)
#define SVKT_INSTANT_L(name, lvl) SVKT_DISCARD_(name, lvl)
#define SVKT_INSTANT_ARGS(name, ...) SVKT_DISCARD2_(name, __VA_ARGS__)
#define SVKT_WARN(name) SVKT_DISCARD_(name)
#define SVKT_WARN_L(name, lvl) SVKT_DISCARD_(name, lvl)
#define SVKT_WARN_ARGS(name, ...) SVKT_DISCARD2_(name, __VA_ARGS__)
#define SVKT_WARN_ARGS_L(name, lvl, ...) SVKT_DISCARD2_(name, lvl, __VA_ARGS__)
#define SVKT_ERROR(name) SVKT_DISCARD_(name)
#define SVKT_ERROR_L(name, lvl) SVKT_DISCARD_(name, lvl)
#define SVKT_ERROR_ARGS(name, ...) SVKT_DISCARD2_(name, __VA_ARGS__)
#define SVKT_ERROR_ARGS_L(name, lvl, ...) SVKT_DISCARD2_(name, lvl, __VA_ARGS__)
#define SVKT_PLOT(name, value) SVKT_DISCARD_(name, value)
#define SVKT_PLOT_DYN(name_sv, value) SVKT_DISCARD_(name_sv, value)
#define SVKT_MESSAGE(lvl, text) SVKT_DISCARD_(lvl, text)
#define SVKT_MESSAGEF(lvl, ...) SVKT_DISCARD_(lvl, __VA_ARGS__)
#define SVKT_MESSAGE_SEV(lvl, sev, text) SVKT_DISCARD_(lvl, sev, text)
#define SVKT_MESSAGEF_SEV(lvl, sev, ...) SVKT_DISCARD_(lvl, sev, __VA_ARGS__)
#define SVKT_WARN_MESSAGE(text) SVKT_DISCARD_(text)
#define SVKT_WARN_MESSAGEF(...) SVKT_DISCARD_(__VA_ARGS__)
#define SVKT_ERROR_MESSAGE(text) SVKT_DISCARD_(text)
#define SVKT_ERROR_MESSAGEF(...) SVKT_DISCARD_(__VA_ARGS__)
#define SVKT_FRAME(name) SVKT_DISCARD_(name)
#define SVKT_FLOW_BEGIN(id) SVKT_DISCARD_(id)
#define SVKT_FLOW_STEP(id) SVKT_DISCARD_(id)
#define SVKT_FLOW_END(id) SVKT_DISCARD_(id)
#define SVKT_FLOW_BEGIN_N(name, id) SVKT_DISCARD_(name, id)
#define SVKT_FLOW_STEP_N(name, id) SVKT_DISCARD_(name, id)
#define SVKT_FLOW_END_N(name, id) SVKT_DISCARD_(name, id)
#define SVKT_THREAD_NAME(name) SVKT_DISCARD_(name)
#define SVKT_FIBER_ZONE(fiber, name) SVKT_DISCARD_(fiber, name)
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name) \
    SVKT_DISCARD_(fiber, name);                 \
    [[maybe_unused]] ::svkt::detail::NullZone var
#define SVKT_ASYNC_BEGIN(az, group, name_sv) SVKT_ASYNC_BEGIN_L(az, group, name_sv, ::svkt::Level::Normal)
#define SVKT_ASYNC_BEGIN_L(az, group, name_sv, lvl) \
    if constexpr (false) {                          \
        ::svkt::detail::unused_(az, group, lvl);    \
        ::svkt::detail::unused_name_(name_sv);      \
    } else ::svkt::detail::NullZone{}.self_()

#endif  // SVKT_ENABLED
