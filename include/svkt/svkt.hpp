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
//   SVKT_ENABLED=0            all SVKT_* macros compile to nothing (functions remain available)
//   SVKT_MIN_COMPILE_LEVEL=n  macros whose (constant) level is < n compile to nothing
//                             (0 Detail, 1 Normal, 2 Important, 3 Critical)
//
// Level arguments of the macros must be constant expressions (e.g. svkt::Level::Detail).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

// One retention tier. `bytes` is the tier's share of the shared chunk pool (rounded down to
// whole chunks, at least one chunk). Tier 0 receives every recorded event with level >=
// min_level; tier k+1 is fed by demotion out of tier k (only events with level >= its
// min_level survive). min_levels should be non-decreasing (they are clamped to be).
struct TierConfig {
    uint64_t bytes;
    Level min_level;
};

struct Config {
    std::string process_name;                 // default: executable name
    uint32_t chunk_size = 32 * 1024;          // all trace memory is one pool of chunks of this size (4 KiB .. 1 MiB)
    std::vector<TierConfig> tiers = {         // SHARED by all threads (1..8 tiers)
        {64ull << 20, Level::Detail},         // short term, full detail
        {16ull << 20, Level::Normal},         // medium term
        {8ull << 20, Level::Important}};      // long term
    uint32_t reserve_chunks = 16;             // background service keeps this many free chunks
    uint32_t max_threads = 1024;              // fixed-size thread metadata table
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
    std::string bind_address = "0.0.0.0";
    uint16_t port = 47474;                    // tries port..port+port_range-1; 0 = ephemeral
    uint16_t port_range = 16;
    bool enable_discovery = true;             // multicast announce + local registry file
    uint32_t stream_interval_ms = 2;          // streamer poll period
    bool use_tsc = true;                      // rdtsc when an invariant TSC is available
    bool allow_remote_save = true;            // SaveRequest from loopback peers
    bool allow_remote_save_from_network = false;  // SaveRequest from non-loopback peers
    // default: Windows %TEMP%/svkt; POSIX <TMPDIR or /tmp>/svkt-<euid> (created 0700, refused unless it is
    // a real directory owned by the user). A configured directory is used as-is.
    std::string save_directory;
    uint32_t save_max_files = 50;
    uint64_t save_max_bytes = 2ull << 30;
    Level min_level = Level::Detail;          // runtime recording filter
};

// Initializes the library (allocates and pre-faults the chunk pool, calibrates clocks,
// starts the background service thread). Returns true on success. Calling init() while
// already active returns true and ignores the new config. After shutdown(), init()
// re-activates recording with the existing pool (memory configuration is kept).
bool init(const Config& cfg = {});
// Stops recording and the background threads. Memory is never freed, so late events from
// other threads are safe (they are ignored). Retained data can still be saved.
void shutdown();
bool is_active();
void set_min_level(Level level);
Level min_level();
// Names the calling thread (copied, <= 63 bytes). May be called before init().
void set_thread_name(std::string_view name);
// Optional: claims the thread-table slot and a chunk for the calling thread now.
void register_thread(std::string_view name = {});

// Snapshot of all retained data (all tiers, all threads, open zones, clock log). Runs on the
// calling thread and may be slow; application threads are never blocked beyond the short
// per-chunk pin critical sections.
bool save(const char* path);                // native .svkt (PROTOCOL 8)
bool export_chrome_json(const char* path);  // Chrome Trace Event JSON (PROTOCOL 9)
uint64_t new_flow_id();                     // PROTOCOL 5.4
uint64_t now_ticks();                       // current timestamp in producer ticks
double ns_per_tick();                       // calibrated tick period
uint64_t instance_id();                     // random per process run, non-zero

struct Stats {
    uint64_t events_written, events_demoted, events_discarded, events_streamed,
        events_dropped_stream, events_dropped_no_chunk, events_dropped_reentrant;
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
    const char* name;      // static name ("" or nullptr for runtime-named sites)
    const char* function;
    const char* file;
    uint32_t line;
    uint32_t color;        // 0xRRGGBB, 0 = automatic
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
    uint16_t flags = 0;  // wire flags (TRUNCATED)
    uint8_t buf[kZonePayloadBytes];  // intentionally not initialized
    Payload() noexcept {}
};

// Payload TLV encoding (see src/client/record.hpp; values mirror svkt::proto, checked there).
// Inline so that constant-length keys/values compile to plain stores.
inline constexpr uint8_t kPlTagName = 1, kPlTagFlow = 2, kPlTagArg = 3;
inline constexpr uint8_t kPlArgI64 = 1, kPlArgU64 = 2, kPlArgF64 = 3, kPlArgBool = 4, kPlArgStr = 5;
inline constexpr uint16_t kPlTruncated = 0x0002;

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
void counter(const SourceLoc& loc, double value, std::string_view runtime_name) noexcept;
void message(const SourceLoc& loc, std::string_view text) noexcept;
void messagef(const SourceLoc& loc, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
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
class Fiber {
public:
    explicit Fiber(std::string_view name) noexcept;
    // parent_track: 0 = the calling thread's current track.
    Fiber(std::string_view name, uint64_t parent_track) noexcept;
    ~Fiber();
    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;

    uint64_t track_id() const noexcept { return track_; }
    void set_name(std::string_view name) noexcept;
    detail::Context* context() const noexcept { return ctx_; }

private:
    void create(std::string_view name, uint64_t parent_track) noexcept;
    detail::Context* ctx_ = nullptr;
    uint64_t track_ = 0;
    // Fallback context (no open-zone stack) used when the fiber table is full.
    alignas(8) unsigned char fallback_[64];
    uint32_t entry_ = 0xFFFFFFFFu;
};

namespace detail {

// No-op stand-in used when a macro is compiled out (SVKT_ENABLED=0 or level stripped).
class NullZone {
public:
    template <class... A>
    explicit constexpr NullZone(A&&...) noexcept {}
    constexpr bool active() const noexcept { return false; }
    template <class T>
    NullZone& name(const T&) noexcept { return *this; }
    template <class K, class T>
    NullZone& arg(const K&, const T&) noexcept { return *this; }
    template <class... KV>
    NullZone& args(const KV&...) noexcept { return *this; }
    NullZone& flow_begin(uint64_t) noexcept { return *this; }
    NullZone& flow_step(uint64_t) noexcept { return *this; }
    NullZone& flow_end(uint64_t) noexcept { return *this; }
};

// (a function, so comparing an 8-bit level against 0 does not trigger -Wtype-limits; the
// threshold is an argument so TUs with different SVKT_MIN_COMPILE_LEVEL don't violate the ODR)
constexpr bool level_ge(int level, int min_level) noexcept { return level >= min_level; }

template <bool On>
using ZoneSel = std::conditional_t<On, Zone, NullZone>;
template <bool On>
using ZoneExSel = std::conditional_t<On, ZoneEx, NullZone>;

inline void instant_args(const SourceLoc& loc) noexcept { instant(loc, nullptr); }
template <class... KV>
inline void instant_args(const SourceLoc& loc, const KV&... kv) noexcept {
    static_assert(sizeof...(KV) % 2 == 0, "svkt: instant args take key/value pairs");
    Payload p;
    pl_args(p, kv...);
    instant(loc, &p);
}

}  // namespace detail
}  // namespace svkt

// ---------------------------------------------------------------------------------------
// Macros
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

#define SVKT_LOC_(var, name, lvl, color)                                                     \
    static constinit ::svkt::SourceLoc var {                                                 \
        name, __FUNCTION__, __FILE__, static_cast<uint32_t>(__LINE__), static_cast<uint32_t>(color), lvl \
    }

#define SVKT_ZONE_IMPL_(var, name, lvl, color)                    \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, lvl, color);            \
    ::svkt::detail::ZoneSel<SVKT_LEVEL_ON_(lvl)> var { SVKT_CAT_(var, _loc) }

#define SVKT_ZONEEX_IMPL_(var, name, lvl)                                \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, lvl, 0);                       \
    SVKT_NO_INIT_ ::svkt::detail::ZoneExSel<SVKT_LEVEL_ON_(lvl)> var { SVKT_CAT_(var, _loc) }

#define SVKT_ZONE(name) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, ::svkt::Level::Normal, 0)
#define SVKT_ZONE_L(name, lvl) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, lvl, 0)
#define SVKT_ZONE_C(name, lvl, color) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, lvl, color)
#define SVKT_FUNCTION() SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), __FUNCTION__, ::svkt::Level::Normal, 0)
#define SVKT_FUNCTION_L(lvl) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), __FUNCTION__, lvl, 0)

#define SVKT_ZONE_DYN(name_sv) SVKT_ZONE_DYN_L(name_sv, ::svkt::Level::Normal)
#define SVKT_ZONE_DYN_L(name_sv, lvl)                          \
    SVKT_ZONEEX_IMPL_(SVKT_UNIQ_(svkt_zone_), "", lvl);        \
    SVKT_UNIQ_(svkt_zone_).name(name_sv)

#define SVKT_ZONE_NAMED(var, name) SVKT_ZONEEX_IMPL_(var, name, ::svkt::Level::Normal)
#define SVKT_ZONE_NAMED_L(var, name, lvl) SVKT_ZONEEX_IMPL_(var, name, lvl)
#define SVKT_ZONE_NAMED_DYN(var, name_sv)                          \
    SVKT_ZONEEX_IMPL_(var, "", ::svkt::Level::Normal);             \
    var.name(name_sv)

#define SVKT_ZONE_ARGS(name, ...)                                              \
    SVKT_ZONEEX_IMPL_(SVKT_UNIQ_(svkt_zone_), name, ::svkt::Level::Normal);    \
    SVKT_UNIQ_(svkt_zone_).args(__VA_ARGS__)

#define SVKT_INSTANT(name) SVKT_INSTANT_L(name, ::svkt::Level::Normal)
#define SVKT_INSTANT_L(name, lvl)                                       \
    do {                                                                \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                            \
            SVKT_LOC_(svkt_inst_loc_, name, lvl, 0);                    \
            ::svkt::detail::instant(svkt_inst_loc_, nullptr);           \
        }                                                               \
    } while (0)
#define SVKT_INSTANT_ARGS(name, ...)                                              \
    do {                                                                          \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                    \
            SVKT_LOC_(svkt_inst_loc_, name, ::svkt::Level::Normal, 0);            \
            ::svkt::detail::instant_args(svkt_inst_loc_, __VA_ARGS__);            \
        }                                                                         \
    } while (0)

#define SVKT_PLOT(name, value)                                                        \
    do {                                                                              \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                        \
            SVKT_LOC_(svkt_plot_loc_, name, ::svkt::Level::Normal, 0);                \
            ::svkt::detail::counter(svkt_plot_loc_, static_cast<double>(value), {});  \
        }                                                                             \
    } while (0)
#define SVKT_PLOT_DYN(name_sv, value)                                                         \
    do {                                                                                      \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                                \
            SVKT_LOC_(svkt_plot_loc_, "", ::svkt::Level::Normal, 0);                          \
            ::svkt::detail::counter(svkt_plot_loc_, static_cast<double>(value), (name_sv));   \
        }                                                                                     \
    } while (0)

// Log message on the current thread's track. The text (SVKT_MESSAGEF: the formatted text) is
// limited to 1 KiB: longer text is cut on a UTF-8 code-point boundary and the record is flagged
// TRUNCATED.
#define SVKT_MESSAGE(lvl, text)                                          \
    do {                                                                 \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                             \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);                        \
            ::svkt::detail::message(svkt_msg_loc_, (text));              \
        }                                                                \
    } while (0)
#define SVKT_MESSAGEF(lvl, ...)                                          \
    do {                                                                 \
        if constexpr (SVKT_LEVEL_ON_(lvl)) {                             \
            SVKT_LOC_(svkt_msg_loc_, "", lvl, 0);                        \
            ::svkt::detail::messagef(svkt_msg_loc_, __VA_ARGS__);        \
        }                                                                \
    } while (0)

#define SVKT_FRAME(name)                                                   \
    do {                                                                   \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Important)) {          \
            SVKT_LOC_(svkt_frame_loc_, name, ::svkt::Level::Important, 0); \
            ::svkt::detail::frame(svkt_frame_loc_);                        \
        }                                                                  \
    } while (0)

#define SVKT_FLOW_IMPL_(phase, id)                                            \
    do {                                                                      \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {                \
            SVKT_LOC_(svkt_flow_loc_, "", ::svkt::Level::Normal, 0);          \
            ::svkt::detail::flow(svkt_flow_loc_, phase, (id));                \
        }                                                                     \
    } while (0)
#define SVKT_FLOW_BEGIN(id) SVKT_FLOW_IMPL_(1, id)
#define SVKT_FLOW_STEP(id) SVKT_FLOW_IMPL_(2, id)
#define SVKT_FLOW_END(id) SVKT_FLOW_IMPL_(3, id)

#define SVKT_THREAD_NAME(name) ::svkt::set_thread_name(name)

#define SVKT_FIBER_ZONE(fiber, name)                                                       \
    SVKT_LOC_(SVKT_CAT_(SVKT_UNIQ_(svkt_fzone_), _loc), name, ::svkt::Level::Normal, 0);   \
    ::svkt::detail::ZoneSel<SVKT_LEVEL_ON_(::svkt::Level::Normal)> SVKT_UNIQ_(svkt_fzone_) { \
        SVKT_CAT_(SVKT_UNIQ_(svkt_fzone_), _loc), fiber                                    \
    }
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name)                                        \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, ::svkt::Level::Normal, 0);                   \
    SVKT_NO_INIT_ ::svkt::detail::ZoneExSel<SVKT_LEVEL_ON_(::svkt::Level::Normal)> var { \
        SVKT_CAT_(var, _loc), fiber                                                    \
    }

#else  // !SVKT_ENABLED

#define SVKT_ZONE(name)
#define SVKT_ZONE_L(name, lvl)
#define SVKT_ZONE_C(name, lvl, color)
#define SVKT_FUNCTION()
#define SVKT_FUNCTION_L(lvl)
#define SVKT_ZONE_DYN(name_sv)
#define SVKT_ZONE_DYN_L(name_sv, lvl)
#define SVKT_ZONE_NAMED(var, name) ::svkt::detail::NullZone var
#define SVKT_ZONE_NAMED_L(var, name, lvl) ::svkt::detail::NullZone var
#define SVKT_ZONE_NAMED_DYN(var, name_sv) ::svkt::detail::NullZone var
#define SVKT_ZONE_ARGS(name, ...)
#define SVKT_INSTANT(name) do { } while (0)
#define SVKT_INSTANT_L(name, lvl) do { } while (0)
#define SVKT_INSTANT_ARGS(name, ...) do { } while (0)
#define SVKT_PLOT(name, value) do { } while (0)
#define SVKT_PLOT_DYN(name_sv, value) do { } while (0)
#define SVKT_MESSAGE(lvl, text) do { } while (0)
#define SVKT_MESSAGEF(lvl, ...) do { } while (0)
#define SVKT_FRAME(name) do { } while (0)
#define SVKT_FLOW_BEGIN(id) do { } while (0)
#define SVKT_FLOW_STEP(id) do { } while (0)
#define SVKT_FLOW_END(id) do { } while (0)
#define SVKT_THREAD_NAME(name) do { } while (0)
#define SVKT_FIBER_ZONE(fiber, name)
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name) ::svkt::detail::NullZone var

#endif  // SVKT_ENABLED
