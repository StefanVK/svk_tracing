// SVKT - low-overhead instrumentation-based tracing. Public C++ API (C++20).
//
// Design: docs/DESIGN.md section 1; wire/file format: docs/PROTOCOL.md. Version: <svkt/version.h>
// (SVKT_VERSION, SVKT_VERSION_STRING). Version 0.x: the source API may still change between minor
// versions. The wire and file formats are versioned separately (PROTOCOL.md).
//
// Quick start
//   svkt::init();                                                  // once, early in main()
//   void f() { SVKT_FUNCTION(); ... }                              // zone named after the function
//   SVKT_ZONE("decode").args("bytes", n, "camera", cam);           // zone with args, to the end of the scope
//   SVKT_ZONE("tile", svkt::Level::Detail).name(tile_name);        // level option, runtime name
//   SVKT_INSTANT("grab failed", svkt::Severity::Error).arg("rc", rc);
//   SVKT_MESSAGEF(svkt::Level::Important, "camera %d: slow %.1f ms", cam, ms);
//   svkt::save("trace.svkt");                                      // snapshot of everything retained
//
// Hot-path guarantees: recording a zone/instant/counter/message performs no heap allocation, no
// system call and no I/O, and does not wait for other threads. Events go into the calling thread's
// current chunk of a pool shared by all threads, without a lock. About once per 1000 small events the
// thread switches to a new chunk, also lock-free in the common case; only when no free chunk is left
// does it try the pool lock for at most ~50 us (spinning, never sleeping), and if it does not get it the
// event is dropped and counted (Stats::events_dropped_no_chunk). What may wait for the pool lock (held
// briefly by the library's threads): a thread's first event (or register_thread()), creating or
// entering a Fiber, and new_flow_id().
// Nothing stored in trace memory is a pointer: names, keys and strings are copied.
//
// Compile-time switches
//   SVKT_ENABLED=0            all SVKT_* macros compile to no code (functions remain available)
//   SVKT_MIN_COMPILE_LEVEL=n  macros whose (constant) level is < n compile to nothing
//                             (0 Detail, 1 Normal, 2 Important, 3 Critical)
// See "Macros" below for the rules (options, chained calls, which arguments are evaluated when).
#pragma once

// MSVC reports the language version in _MSVC_LANG (__cplusplus only with /Zc:__cplusplus).
#if (defined(_MSVC_LANG) ? _MSVC_LANG : __cplusplus) <= 201703L
#error "svkt.hpp requires C++20 (MSVC /std:c++20, g++ / clang -std=c++20)"
#endif

#include <svkt/version.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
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
// Set by SVKT_WARN / SVKT_ERROR, a Severity option of SVKT_INSTANT / SVKT_MESSAGE*, .severity() on a zone;
// every other record is Info.
enum class Severity : uint8_t { Info = 0, Warning = 1, Error = 2 };

// A site's display color (0xRRGGBB; 0 = automatic), an option of the zone / instant / plot macros.
struct Color {
    uint32_t rgb;
};

// One retention tier. `bytes` is the tier's share of the shared chunk pool (rounded down to
// whole chunks, at least one chunk). Tier 0 receives every recorded event with level >=
// min_level; tier k+1 is fed by demotion out of tier k (only events with level >= its
// min_level survive). min_levels should be non-decreasing (they are clamped to be).
struct TierConfig {
    uint64_t bytes;
    Level min_level;
};

// Optional authentication of consumers (PROTOCOL 3.3). Nothing set = none (the default). Every method that is set is
// offered; a consumer needs one of them. Not encryption: password and token travel in clear unless the consumer comes
// through an ssh tunnel, and the producer does not prove its own identity (USER_GUIDE "Remote access").
//
// A configuration error (below) starts no server: init() still returns true and records, and the library writes
// "svkt: streaming server not started: auth: <reason>" to stderr (the reason never contains a credential). So a
// misconfigured authentication never opens an unauthenticated port. Errors: `required` with no method set;
// password_check together with username / password; only one of username / password; token_check together with
// token; an allowed_keys entry that is not exactly a usable "ssh-ed25519 <base64> [comment]" line; a fixed credential
// above its size limit (user name 256, password 1024, token 4096 bytes), not valid UTF-8 or containing U+0000; no OS
// random source.
//
// The library keeps only SHA-512 digests of the fixed user name, password and token; the strings in its own copies of
// the Config are wiped before init() returns (also when it fails). Like the other server settings, the configuration of the first
// successful init() is kept for the life of the process.
//
// Callbacks (password_check, token_check):
//  * They run on the library thread "svkt-auth", one call at a time per server, never on an application thread or
//    on the streaming thread; they must be safe to call from there. A callback may block (a database lookup):
//    streaming to connected consumers goes on, only other logins wait. One that never returns blocks every later
//    login.
//  * They are called for every attempt of ANY peer that reaches the port: up to 5 at once per method, then 1 per
//    second. Do not check against accounts that lock after failed attempts (an attacker who knows a user name could
//    lock it), and never check directory passwords (LDAP, OS accounts) unless every consumer connects through an
//    ssh tunnel to a producer it trusts.
//  * Returning true allows the consumer. An exception counts as false. The string_views are valid during the call
//    only (the library wipes its copies afterwards). Empty passwords and tokens never reach a callback; an empty user
//    name can.
//  * They must not call svkt::init() or svkt::shutdown(); recording trace events is fine. After a shutdown() that
//    timed out (3 s, a hung callback) a callback may still be running, also while calls from the next init()'s server
//    start. Code in a DLL that is unloaded while the library lives must not be a callback.
struct AuthConfig {
    // true: no server is started unless at least one method below is set. Set it whenever a credential comes from a
    // file, the environment or a configuration list, so an empty value cannot silently turn authentication off.
    bool required = false;
    // Password method: either one fixed pair (both non-empty) ...
    std::string username;
    std::string password;
    // ... or a check of your own (do not set both).
    std::function<bool(std::string_view username, std::string_view password)> password_check;
    // Token method: one fixed token, or a check of your own (do not set both).
    std::string token;
    std::function<bool(std::string_view token)> token_check;
    // Key method: OpenSSH public key lines ("ssh-ed25519 AAAA... comment", no options); the consumer proves that it
    // holds the private key of one of them. allowed_keys_file: an authorized_keys-style file (UTF-8 path), read at
    // each attempt, so keys can be added or removed while the application runs; only unrestricted ssh-ed25519 lines
    // count (lines with options such as from= or command= are skipped). A missing file is not an error (nobody gets
    // in with a key until it exists). The file and its directory must be writable only by the application's user.
    std::vector<std::string> allowed_keys;
    std::string allowed_keys_file;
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
    // fibers that have a name and open-zone tracking while alive (up to max_fibers / 4 more alive fibers,
    // at least 64, still record, under a fallback name until they end; a Fiber created beyond that is
    // inert and records nothing). An ended fiber's metadata is kept in trace memory with its data
    // (DESIGN 1.8).
    uint32_t max_fibers = 4096;
    // VirtualLock / mlock the chunk pool (stats().memory_locked tells whether it worked). Windows:
    // the process minimum working set is raised by the pool size, and a soft maximum too; a hard
    // maximum (QUOTA_LIMITS_HARDWS_MAX_ENABLE) is respected, so locking fails if the pool does
    // not fit under it. The previous limits are restored if locking fails.
    bool lock_memory = false;
    bool enable_server = true;
    // IPv4 address the server listens on. The default is loopback: only consumers on this machine can
    // connect. The stream is not encrypted and, unless `auth` is set, not authenticated, so listening on the network
    // is an explicit choice: "0.0.0.0" (every interface) or one interface's address. For a remote viewer
    // prefer an SSH tunnel to the loopback port (USER_GUIDE "Remote access"). An empty string is refused
    // (no server; it would otherwise listen on every interface). The local registry file is written
    // only for "127.0.0.1" and "0.0.0.0", where a local consumer can reach the port on 127.0.0.1.
    std::string bind_address = "127.0.0.1";
    // If no port of the range can be bound (or bind_address is not a usable IPv4 address), init() still
    // returns true and records without the server; the library writes one line to stderr then (its only
    // console output): "svkt: streaming server not started: <reason>".
    uint16_t port = 47474;  // tries port..port+port_range-1; 0 = ephemeral
    uint16_t port_range = 16;
    // Local registry file (PROTOCOL 7.2): how consumers on this machine find the process.
    bool enable_discovery = true;
    // Also announce by multicast (PROTOCOL 7.1; needs enable_discovery), only where the server listens:
    // on every up interface for 0.0.0.0, on loopback only for a 127.x.x.x address (the producer is then
    // not visible on the network, as with the default bind_address), else on that interface only.
    // false = registry file only (for hosts or networks where multicast is unwanted).
    bool discovery_multicast = true;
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
    // Authentication of consumers (see AuthConfig); default: none. Ignored when enable_server is false.
    AuthConfig auth;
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

// Library counters (events = records: a zone, instant, counter sample, message, ...). Read without a
// lock, so the fields are not one consistent snapshot. All zero before init().
struct Stats {
    uint64_t events_written;  // records written into trace memory (tier 0) by all threads
    uint64_t events_demoted;  // records moved on to the next tier when a chunk was recycled
    // records removed from trace memory: below the next tier's min_level at demotion, the oldest data
    // of the last tier, or a chunk given up under pool pressure
    uint64_t events_discarded;
    uint64_t events_streamed;        // records sent to consumers (viewers, `svkt capture`), summed over them
    uint64_t events_dropped_stream;  // records consumers did not get (fell behind; reported to them as Dropped)
    // events not recorded: no free chunk in time (see "Hot-path guarantees") or no free thread slot
    // (Config::max_threads)
    uint64_t events_dropped_no_chunk;
    // events not recorded because the thread was already inside the library recording another one (e.g.
    // from a signal handler)
    uint64_t events_dropped_reentrant;
    uint64_t chunks_total;  // chunks in the pool (all tiers)
    uint64_t chunks_free;   // of them, free right now
    uint32_t threads;       // live threads holding a thread-table slot (library threads included)
    uint32_t fibers;        // fibers alive now (AsyncZone and coroutine fibers included)
    bool client_connected;  // at least one consumer is connected
    uint16_t port;          // port the streaming server listens on; 0 = no server
    bool memory_locked;     // Config::lock_memory succeeded
    // connections refused with "authentication failed" (Config::auth) since the first init(); an application can
    // alarm on it
    uint64_t auth_failures;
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

// Inline payload buffer of the C API's zones / args and of coro.hpp's lifetime zone: TLV-encoded runtime
// name, flows and args (the macros size theirs at compile time, see ZoneN below).
inline constexpr uint32_t kZonePayloadBytes = 256;
struct Payload {
    uint16_t len = 0;
    uint16_t flags = 0;              // wire flags (TRUNCATED, severity)
    uint8_t buf[kZonePayloadBytes];  // intentionally not initialized
    // User-provided: with "= default", value-initialization (Payload{}) would zero buf.
    Payload() noexcept {}  // NOLINT(modernize-use-equals-default)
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
// Ends a zone with a payload of up to kMaxPayloadBytes (larger: the record is dropped); pl_flags carries
// TRUNCATED and the severity bits.
void zone_end_x(ZoneState& z, const uint8_t* pl, uint32_t pl_len, uint16_t pl_flags) noexcept;
void instant(const SourceLoc& loc, const Payload* p) noexcept;
// The same with a severity (separate entry points: the Info ones above do no extra work).
void instant_sev(const SourceLoc& loc, Severity sev, const Payload* p) noexcept;
// An instant with a payload of up to kMaxPayloadBytes (larger: dropped); flags carries TRUNCATED and the
// severity bits.
void instant_x(const SourceLoc& loc, const uint8_t* pl, uint32_t pl_len, uint16_t flags) noexcept;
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
// Leave by identity (used by FiberScope and TracedPromise): if the calling thread holds an entered
// frame of the fiber with track fiber_track, leaves every frame above it first (fibers left entered
// above it, e.g. a coroutine whose exception escaped through a rethrowing unhandled_exception(): their
// slices are recorded and their ownership released), then that frame. Does nothing if the thread holds
// no such frame (a Fiber destroyed inside its scope was left already by ~Fiber). fiber_leave() is the
// positional leave of the innermost frame, whatever fiber it belongs to.
void fiber_leave_to(uint64_t fiber_track) noexcept;
// Track id of the calling thread's current context (thread or entered fiber); 0 if unknown.
uint64_t current_track() noexcept;

}  // namespace detail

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
    // In library memory that is never freed while the library lives (a fiber-table entry, or a context of
    // the untracked side pool when the table is full), never inside this object: a zone or a thread that
    // still refers to it after ~Fiber never touches freed memory.
    detail::Context* ctx_ = nullptr;
    uint64_t track_ = 0;
    uint32_t entry_ = 0xFFFFFFFFu;
};

// The chain and the encoders below are small templates that must be inlined into the instrumented function,
// or the hot path pays a call plus a closure per chained call (measured with clang 18 at -O3: +8..+14 ns per
// zone with args when the chain was not inlined, DESIGN 1.4).
#if defined(_MSC_VER) && !defined(__clang__)
#define SVKT_INL_ __forceinline
#define SVKT_INL_FN_ __forceinline
#define SVKT_LAMBDA_INL_
#else
#define SVKT_INL_ __attribute__((always_inline))
#define SVKT_INL_FN_ inline __attribute__((always_inline))
#define SVKT_LAMBDA_INL_ __attribute__((always_inline))
#endif

namespace detail {

inline constexpr uint32_t kStringBudget = 256;  // default room for the runtime strings of one chained call
inline constexpr uint32_t kNamedBytes = 256;    // payload of SVKT_ZONE_NAMED / SVKT_FIBER_ZONE_NAMED
inline constexpr uint32_t kAsyncBytes = 256;    // payload of svkt::AsyncZone
// Largest payload of one record. A chain's whole payload (all its calls together, and each call's budget)
// must fit: enforced by static_assert in Builder. It keeps every record below the 16-bit size of the internal
// record header (also after demotion adds src + track) and of the wire record body, so the u16 lengths
// written by enc:: below cannot wrap either. The recorder drops larger payloads at run time. A record must
// also fit one chunk (Config::chunk_size, 32 KiB by default): one that does not is dropped as well.
inline constexpr uint32_t kMaxPayloadBytes = 32 * 1024;

// ---- site options ----------------------------------------------------------------------------------------
// The options of a macro: a level, a color, a severity, each optional; combined with `|` or given as
// separate macro arguments (later ones win). Constant expressions: the level decides compile-time stripping.
class Opts {
public:
    constexpr Opts() noexcept = default;
    constexpr Opts(Level l) noexcept : level(l), has_level(true) {}
    constexpr Opts(Color c) noexcept : color(c.rgb) {}
    constexpr Opts(Severity s) noexcept : sev(s) {}

    Level level = Level::Normal;
    bool has_level = false;
    uint32_t color = 0;
    Severity sev = Severity::Info;

    // b's options replace a's (a color of 0 is "not given")
    friend constexpr Opts merge(Opts a, Opts b) noexcept {
        if (b.has_level) {
            a.level = b.level;
            a.has_level = true;
        }
        if (b.color) a.color = b.color;
        if (b.sev != Severity::Info) a.sev = b.sev;
        return a;
    }
    // (a hidden friend: found by argument-dependent lookup wherever a macro expands)
    friend constexpr Opts operator|(Opts a, Opts b) noexcept { return merge(a, b); }
};
template <class... A>
constexpr Opts opts(A... a) noexcept {
    Opts o;
    ((o = merge(o, Opts(a))), ...);
    return o;
}
// Level of an instant / message: a Warning or Error without a level of its own is Critical, so it survives
// tier demotion and stream level filters (an explicit level wins).
constexpr Level event_level(const Opts& o) noexcept {
    return (o.has_level || o.sev == Severity::Info) ? o.level : Level::Critical;
}

}  // namespace detail

// svkt::Level::Detail | svkt::Color{0xff8000}, svkt::Level::Important | svkt::Severity::Warning, ... (a
// further `|` takes the Opts result: Opts' hidden friend)
constexpr detail::Opts operator|(Level a, Color b) noexcept { return detail::Opts(a) | detail::Opts(b); }
constexpr detail::Opts operator|(Color a, Level b) noexcept { return detail::Opts(a) | detail::Opts(b); }
constexpr detail::Opts operator|(Level a, Severity b) noexcept { return detail::Opts(a) | detail::Opts(b); }
constexpr detail::Opts operator|(Severity a, Level b) noexcept { return detail::Opts(a) | detail::Opts(b); }
constexpr detail::Opts operator|(Color a, Severity b) noexcept { return detail::Opts(a) | detail::Opts(b); }
constexpr detail::Opts operator|(Severity a, Color b) noexcept { return detail::Opts(a) | detail::Opts(b); }

namespace detail {

// ---- payload encoding (the TLV format of the pl_* functions above, into a buffer of any size) -------------
namespace enc {

template <class T>
using R = std::remove_reference_t<T>;
template <class T>
using D = std::remove_cvref_t<T>;

// An array of const char (a string literal, a static const char[]): its size bounds the length.
template <class T>
inline constexpr bool is_lit_v = std::is_array_v<R<T>> && std::is_same_v<std::remove_extent_t<R<T>>, const char>;
template <class T>
inline constexpr bool is_num_v =
    std::is_same_v<D<T>, bool> || std::is_enum_v<D<T>> || std::is_integral_v<D<T>> || std::is_floating_point_v<D<T>>;
template <class T>
inline constexpr bool is_str_v =
    !is_num_v<T> && (std::is_convertible_v<const D<T>&, std::string_view> ||
                     std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*>);

template <class T>
constexpr uint32_t lit_len() noexcept {
    return static_cast<uint32_t>(std::extent_v<R<T>> > 0 ? std::extent_v<R<T>> - 1 : 0);
}

// Exact bytes of a value (strings: the 2-byte length plus, for a literal, its bytes) and whether it
// draws on the call's string budget.
template <class V>
constexpr uint32_t value_fixed() noexcept {
    static_assert(is_num_v<V> || is_str_v<V>,
                  "svkt: unsupported arg value type (use integer, float, bool or string-like)");
    if constexpr (std::is_same_v<D<V>, bool>) return 1;
    else if constexpr (is_num_v<V>) return 8;
    else if constexpr (is_lit_v<V>) return 2 + lit_len<V>();
    else return 2;
}
template <class V>
constexpr bool value_runtime() noexcept {
    return is_str_v<V> && !is_lit_v<V>;
}
template <class K>
constexpr uint32_t key_fixed() noexcept {
    if constexpr (is_lit_v<K>) return lit_len<K>() < 255 ? lit_len<K>() : 255;
    else return 0;
}

template <class... P>
struct Pairs {
    static constexpr uint32_t fixed = 0;
    static constexpr bool runtime = false;
};
template <class K, class V, class... Rest>
struct Pairs<K, V, Rest...> {
    static constexpr uint32_t fixed = 3 + key_fixed<K>() + value_fixed<V>() + Pairs<Rest...>::fixed;
    static constexpr bool runtime = !is_lit_v<K> || value_runtime<V>() || Pairs<Rest...>::runtime;
};

struct Sink {
    uint8_t* buf;
    uint32_t len;
    uint16_t flags;
    SVKT_INL_ void put(const void* s, size_t n) noexcept {
        std::memcpy(buf + len, s, n);
        len += static_cast<uint32_t>(n);
    }
    SVKT_INL_ void put8(uint8_t v) noexcept { buf[len++] = v; }
    // Room up to lim (the capacity minus the bytes reserved for exact-size items after this one).
    uint32_t room(uint32_t lim) const noexcept { return lim > len ? lim - len : 0; }
};

inline bool arg_head(Sink& s, uint32_t lim, std::string_view key, uint8_t type, size_t value_min) noexcept {
    const uint32_t r = s.room(lim);
    if (r < 3 + value_min + (key.empty() ? 0 : 1)) {
        s.flags |= kPlTruncated;
        return false;
    }
    const size_t l = r - 3 - value_min;
    const size_t kl = utf8_fit(key, l < 255 ? l : 255);
    if (kl < key.size()) {
        s.flags |= kPlTruncated;
        if (kl == 0) return false;
    }
    const uint8_t h[3] = {kPlTagArg, type, static_cast<uint8_t>(kl)};
    s.put(h, 3);
    if (kl) s.put(key.data(), kl);
    return true;
}
inline void arg_str(Sink& s, uint32_t lim, std::string_view key, std::string_view v) noexcept {
    if (!arg_head(s, lim, key, kPlArgStr, 2)) return;
    const size_t n = utf8_fit(v, s.room(lim) - 2);
    if (n < v.size()) s.flags |= kPlTruncated;
    const uint16_t n16 = static_cast<uint16_t>(n);
    s.put(&n16, 2);
    if (n) s.put(v.data(), n);
}
template <class T>
inline void arg(Sink& s, uint32_t lim, std::string_view key, const T& v) noexcept {
    using V = D<T>;
    if constexpr (std::is_same_v<V, bool>) {
        if (arg_head(s, lim, key, kPlArgBool, 1)) s.put8(v ? 1 : 0);
    } else if constexpr (std::is_enum_v<V>) {
        arg(s, lim, key, static_cast<std::underlying_type_t<V>>(v));
    } else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>) {
        const int64_t x = static_cast<int64_t>(v);  // NOLINT(bugprone-signed-char-misuse): a signed value stays signed
        if (arg_head(s, lim, key, kPlArgI64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_integral_v<V>) {
        const uint64_t x = static_cast<uint64_t>(v);
        if (arg_head(s, lim, key, kPlArgU64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_floating_point_v<V>) {
        const double x = static_cast<double>(v);
        if (arg_head(s, lim, key, kPlArgF64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*>) {
        const char* p = v;
        arg_str(s, lim, key, p ? std::string_view(p) : std::string_view());
    } else {
        arg_str(s, lim, key, std::string_view(v));
    }
}

// A string literal's bytes: its array size minus the terminator, unless the array is longer than its text
// (a `static const char k[64] = "abc"`).
template <class T>
SVKT_INL_FN_ std::string_view lit_view(const T& a) noexcept {
    constexpr size_t n = lit_len<T>();
    if constexpr (n == 0) {  // (if constexpr: MSVC 19.38 warns C4127 on a constant condition)
        return std::string_view(a, n);
    } else {
        if (a[n - 1] != '\0') return std::string_view(a, n);
        return std::string_view(a);
    }
}
template <class T>
SVKT_INL_FN_ size_t lit_size(const T& a) noexcept {
    constexpr size_t n = lit_len<T>();
    if constexpr (n == 0) {
        return n;
    } else {
        if (a[n - 1] != '\0') [[likely]]
            return n;
        return std::char_traits<char>::length(a);
    }
}
// Writes a literal's bytes as a constant-size copy of the whole array (inside the room reserved for it: the
// compiler need not see the text to emit plain stores), then advances by its real length `l` (<= the size).
template <class T>
SVKT_INL_FN_ void put_lit(Sink& s, const T& a, size_t l) noexcept {
    constexpr size_t n = lit_len<T>();
    if constexpr (n > 0) std::memcpy(s.buf + s.len, a, n);
    s.len += static_cast<uint32_t>(l);
}
template <class K>
SVKT_INL_FN_ std::string_view key_view(const K& k) noexcept {
    if constexpr (is_lit_v<const K&>) return lit_view(k);
    else return std::string_view(k);
}

// An enum's underlying type, any other type itself.
template <class T, bool = std::is_enum_v<T>>
struct num_base {
    using type = T;
};
template <class T>
struct num_base<T, true> {
    using type = std::underlying_type_t<T>;
};
template <class T>
using num_base_t = typename num_base<T>::type;

// An item whose room was reserved exactly (literal key, number / bool / literal value): no room checks.
template <class K, class V>
SVKT_INL_FN_ void arg_exact(Sink& s, const K& k, const V& v) noexcept {
    static_assert(lit_len<K>() <= 255, "longer keys take the checked path (put_pairs)");
    using T = D<V>;
    uint8_t type;
    if constexpr (std::is_same_v<T, bool>) type = kPlArgBool;
    else if constexpr (std::is_floating_point_v<T>) type = kPlArgF64;
    else if constexpr (is_lit_v<const V&>) type = kPlArgStr;
    else if constexpr (std::is_signed_v<num_base_t<T>>) type = kPlArgI64;
    else type = kPlArgU64;
    const size_t kl = lit_size(k);
    const uint8_t h[3] = {kPlTagArg, type, static_cast<uint8_t>(kl)};
    s.put(h, 3);
    put_lit(s, k, kl);
    if constexpr (std::is_same_v<T, bool>) {
        s.put8(v ? 1 : 0);
    } else if constexpr (std::is_floating_point_v<T>) {
        const double x = static_cast<double>(v);
        s.put(&x, 8);
    } else if constexpr (is_lit_v<const V&>) {
        const size_t vl = lit_size(v);
        const uint16_t n16 = static_cast<uint16_t>(vl);
        s.put(&n16, 2);
        put_lit(s, v, vl);
    } else {
        // signed values are sign-extended to 64 bits (as pl_arg_i64 does), then stored as raw bits
        const uint64_t x = static_cast<uint64_t>(static_cast<int64_t>(static_cast<num_base_t<T>>(v)));
        s.put(&x, 8);
    }
}

// Exact = the buffer has the room Pairs<> computed for these items (a chained call); otherwise (the fixed
// buffer of a named zone) every item is checked.
template <bool Exact>
SVKT_INL_FN_ void put_pairs(Sink&, uint32_t) noexcept {}
template <bool Exact, class K, class V, class... Rest>
SVKT_INL_FN_ void put_pairs(Sink& s, uint32_t cap, K&& k, V&& v, Rest&&... rest) noexcept {
    if constexpr (Exact && is_lit_v<K> && lit_len<K>() <= 255 && !value_runtime<V>()) {
        arg_exact(s, k, v);
    } else {
        // Leave room for the exact-size items after this one. (A chained call's buffer always has it; the
        // fixed buffer of a named zone may not: then this item gets nothing, never more than the buffer.)
        constexpr uint32_t later = Pairs<Rest...>::fixed;
        arg(s, cap > later ? cap - later : 0, key_view(k), v);
    }
    put_pairs<Exact>(s, cap, std::forward<Rest>(rest)...);
}

// The u16 lengths written here (and in arg_str / arg_exact) cannot wrap: lim and every literal are below
// kMaxPayloadBytes (static_assert in Builder and Store).
inline void name(Sink& s, uint32_t lim, std::string_view n) noexcept {
    const uint32_t r = s.room(lim);
    if (r < 3) {
        s.flags |= kPlTruncated;
        return;
    }
    const size_t l = utf8_fit(n, r - 3);
    if (l < n.size()) s.flags |= kPlTruncated;
    s.put8(kPlTagName);
    const uint16_t l16 = static_cast<uint16_t>(l);
    s.put(&l16, 2);
    if (l) s.put(n.data(), l);
}
SVKT_INL_FN_ void flow_exact(Sink& s, uint8_t phase, uint64_t id) noexcept {
    if (!id) return;
    const uint8_t h[2] = {kPlTagFlow, phase};
    s.put(h, 2);
    s.put(&id, 8);
}
inline void flow(Sink& s, uint32_t lim, uint8_t phase, uint64_t id) noexcept {
    if (!id) return;
    if (s.room(lim) < 10) {
        s.flags |= kPlTruncated;
        return;
    }
    s.put8(kPlTagFlow);
    s.put8(phase);
    s.put(&id, 8);
}

// Room a runtime name needs: exact for a literal, the budget otherwise.
template <class S, uint32_t B>
constexpr uint32_t name_bytes() noexcept {
    if constexpr (is_lit_v<S>) return 3 + lit_len<S>();
    else return 3 + B;
}

template <size_t N, bool HasPayload>
struct Store {
    static_assert(N <= kMaxPayloadBytes, "svkt: payload larger than svkt::detail::kMaxPayloadBytes");
    uint16_t len = 0;
    uint16_t flags = 0;
    uint8_t buf[N > 0 ? N : 1];  // intentionally not initialized
};
template <size_t N>
struct Store<N, false> {};

}  // namespace enc

// ---- the chain: what the calls chained onto a macro build ------------------------------------------------
// The chained calls do not encode anything: each returns a Builder that holds references to its arguments
// (they live until the end of the macro's statement) and the payload size so far (kEnd, a compile-time
// constant). A zone / instant macro ends in `head ->* Builder<chain::Root>{}`; `.` binds tighter than `->*`,
// so the chain attaches to the Builder and operator->* receives the whole chain. It constructs the zone once,
// begins it in place and, only if it is active, encodes every item straight into the zone's buffer: no zone
// state or payload is copied between chained calls (DESIGN 1.4).
namespace chain {

struct Root {
    static constexpr uint32_t kEnd = 0;
    SVKT_INL_ void fill(enc::Sink&) noexcept {}
};
template <class Prev, class Item>
struct Link {
    static constexpr uint32_t kEnd = Item::kEnd;
    Prev prev;
    Item item;
    SVKT_INL_ void fill(enc::Sink& s) noexcept {
        prev.fill(s);
        item.fill(s);
    }
};
template <uint32_t End, class... KV>
struct Args {
    static constexpr uint32_t kEnd = End;
    std::tuple<KV&&...> t;
    SVKT_INL_ void fill(enc::Sink& s) noexcept { fill_(s, std::index_sequence_for<KV...>{}); }

private:
    // Not std::apply: clang 18 left its std::__invoke_impl call in the hot path (+9 ns per zone with args).
    template <size_t... I>
    SVKT_INL_ void fill_(enc::Sink& s, std::index_sequence<I...>) noexcept {
        enc::put_pairs<true>(s, End, std::forward<KV>(std::get<I>(t))...);
    }
};
template <uint32_t End, class S>
struct Name {
    static constexpr uint32_t kEnd = End;
    S&& n;
    SVKT_INL_ void fill(enc::Sink& s) noexcept {
        if constexpr (std::is_invocable_v<S&>) enc::name(s, End, std::string_view(n()));  // only when active
        else enc::name(s, End, std::string_view(n));
    }
};
template <uint32_t End>
struct NameView {  // .name(std::string_view): held by value (a braced list such as {buf} lands here)
    static constexpr uint32_t kEnd = End;
    std::string_view n;
    SVKT_INL_ void fill(enc::Sink& s) noexcept { enc::name(s, End, n); }
};
template <uint32_t End>
struct Flow {
    static constexpr uint32_t kEnd = End;
    uint8_t phase;
    uint64_t id;
    SVKT_INL_ void fill(enc::Sink& s) noexcept { enc::flow_exact(s, phase, id); }
};
template <uint32_t End>
struct Sev {
    static constexpr uint32_t kEnd = End;
    uint16_t bits;
    SVKT_INL_ void fill(enc::Sink& s) noexcept {
        s.flags = static_cast<uint16_t>((s.flags & ~kPlSeverityMask) | bits);  // the last one wins
    }
};

}  // namespace chain

template <class C>
struct Builder {
    // The payload so far (checked at every chained call, also for sites compiled out by their level). Each
    // call's budget B is checked too, so the uint32 sum C::kEnd + ... + B cannot wrap.
    static_assert(C::kEnd <= kMaxPayloadBytes,
                  "svkt: the chained calls need more payload than svkt::detail::kMaxPayloadBytes");
    C c;

    // Key / value pairs. Keys: string-like (a literal is sized exactly). Values: integers, enums, floats, bool,
    // strings (a literal is sized exactly; other strings share the call's budget B, cut when it runs out).
    template <uint32_t B = kStringBudget, class... KV>
    SVKT_INL_ auto args(KV&&... kv) && noexcept {
        static_assert(sizeof...(KV) % 2 == 0, "svkt: args() takes key/value pairs");
        static_assert(B <= kMaxPayloadBytes, "svkt: string budget larger than svkt::detail::kMaxPayloadBytes");
        using P = enc::Pairs<KV...>;
        using I = chain::Args<C::kEnd + P::fixed + (P::runtime ? B : 0), KV...>;
        return link(I{std::forward_as_tuple(std::forward<KV>(kv)...)});
    }
    template <uint32_t B = kStringBudget, class K, class V>
    SVKT_INL_ auto arg(K&& k, V&& v) && noexcept {
        return std::move(*this).template args<B>(std::forward<K>(k), std::forward<V>(v));
    }
    // A runtime name (the site's static name stays the fallback): a literal is sized exactly, a string draws
    // the budget B, an invocable (returning something convertible to std::string_view) is called only for an
    // active zone.
    template <uint32_t B = kStringBudget, class S>
    SVKT_INL_ auto name(S&& n) && noexcept {
        static_assert(B <= kMaxPayloadBytes, "svkt: string budget larger than svkt::detail::kMaxPayloadBytes");
        constexpr uint32_t add = std::is_invocable_v<S&> ? 3 + B : enc::name_bytes<S, B>();
        return link(chain::Name<C::kEnd + add, S>{std::forward<S>(n)});
    }
    // (non-template: a braced list, .name({buf}) / .name({p, n}), cannot be deduced by the template above)
    SVKT_INL_ auto name(std::string_view n) && noexcept {
        return link(chain::NameView<C::kEnd + 3 + kStringBudget>{n});
    }
    SVKT_INL_ auto flow_begin(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{1, id}); }
    SVKT_INL_ auto flow_step(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{2, id}); }
    SVKT_INL_ auto flow_end(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{3, id}); }
    // Marks the zone / instant as a warning or an error (may be a run-time value); the last call wins.
    SVKT_INL_ auto severity(Severity sev) && noexcept { return link(chain::Sev<C::kEnd>{severity_flags(sev)}); }

private:
    template <class I>
    SVKT_INL_ Builder<chain::Link<C, I>> link(I&& item) noexcept {
        return Builder<chain::Link<C, I>>{chain::Link<C, I>{std::move(c), std::forward<I>(item)}};
    }
};

// ---- zones -----------------------------------------------------------------------------------------------
// A scoped zone with room for N payload bytes (HasPayload = false: none at all, 32 bytes). Built by
// operator->* from a chain (begun in place, the chain encoded into it if active), or declared by
// SVKT_ZONE_NAMED, whose calls on the named zone (an lvalue) write into its fixed buffer and truncate when it
// is full. Recorded once, at scope end.
template <size_t N, bool HasPayload = (N > 0)>
class [[nodiscard]] ZoneN : private enc::Store<N, HasPayload> {
public:
    explicit ZoneN(const SourceLoc& loc, Fiber* fiber = nullptr) noexcept { begin_(loc, fiber); }
    template <class C>
    SVKT_INL_ ZoneN(const SourceLoc& loc, Fiber* fiber, C& c) noexcept {
        begin_(loc, fiber);
        if constexpr (HasPayload) {
            if (s_.ctx) {
                // The cursor starts at a constant 0, not at this->len: zone_begin() received &s_, a part of this
                // object, so g++ assumes it may have changed len, and every offset became a run-time value
                // (fortified __memcpy_chk calls instead of plain stores).
                enc::Sink s{this->buf, 0, 0};
                c.fill(s);
                this->len = static_cast<uint16_t>(s.len);
                this->flags = s.flags;
            }
        } else {
            (void)c;
        }
    }
    ~ZoneN() {
        if (!s_.ctx) return;
        if constexpr (HasPayload) zone_end_x(s_, this->buf, this->len, this->flags);
        else zone_end(s_);
    }
    ZoneN(const ZoneN&) = delete;
    ZoneN& operator=(const ZoneN&) = delete;

    // Not filtered (library active, level not below set_min_level()): calls on a named zone then record.
    bool active() const noexcept { return s_.ctx != nullptr; }

    // --- on a named zone: in place, truncating when the buffer is full. Their arguments are always
    // evaluated (guard expensive ones with `if (z.active())`, or pass an invocable to name()).
    template <class... KV>
    ZoneN& args(KV&&... kv) & noexcept
        requires(N > 0)
    {
        static_assert(sizeof...(KV) % 2 == 0, "svkt: args() takes key/value pairs");
        if (s_.ctx) fill_([&](enc::Sink& s) SVKT_LAMBDA_INL_ { enc::put_pairs<false>(s, N, std::forward<KV>(kv)...); });
        return *this;
    }
    template <class K, class V>
    ZoneN& arg(K&& k, V&& v) & noexcept
        requires(N > 0)
    {
        return args(std::forward<K>(k), std::forward<V>(v));
    }
    template <class S>
    ZoneN& name(S&& n) & noexcept
        requires(N > 0)
    {
        if (s_.ctx) {
            if constexpr (std::is_invocable_v<S&>)
                fill_([&](enc::Sink& s) SVKT_LAMBDA_INL_ { enc::name(s, N, std::string_view(n())); });
            else fill_([&](enc::Sink& s) SVKT_LAMBDA_INL_ { enc::name(s, N, std::string_view(n)); });
        }
        return *this;
    }
    ZoneN& name(std::string_view n) & noexcept  // a braced list: name({buf})
        requires(N > 0)
    {
        if (s_.ctx) fill_([&](enc::Sink& s) SVKT_LAMBDA_INL_ { enc::name(s, N, n); });
        return *this;
    }
    ZoneN& flow_begin(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(1, id);
    }
    ZoneN& flow_step(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(2, id);
    }
    ZoneN& flow_end(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(3, id);
    }
    // Written with the zone's end; the last call wins; the zone keeps its level.
    ZoneN& severity(Severity sev) & noexcept
        requires(HasPayload)
    {
        if (s_.ctx) this->flags = static_cast<uint16_t>((this->flags & ~kPlSeverityMask) | severity_flags(sev));
        return *this;
    }

private:
    SVKT_INL_ void begin_(const SourceLoc& loc, Fiber* fiber) noexcept {
        if (fiber) zone_begin_fiber(s_, loc, *fiber);
        else zone_begin(s_, loc);
    }
    template <class F>
    SVKT_INL_ void fill_(F&& f) noexcept {
        enc::Sink s{this->buf, this->len, this->flags};
        f(s);
        this->len = static_cast<uint16_t>(s.len);
        this->flags = s.flags;
    }
    ZoneN& flow_ip_(uint8_t phase, uint64_t id) noexcept {
        if (s_.ctx) fill_([&](enc::Sink& s) SVKT_LAMBDA_INL_ { enc::flow(s, N, phase, id); });
        return *this;
    }

    ZoneState s_;
};

// Stand-in for a compiled-out zone / async zone: every call is a no-op (an invocable name is not called).
// Calls on a temporary return a new one (the chained calls of a stripped macro), calls on a variable the
// variable (SVKT_ZONE_NAMED).
class NullZone {
public:
    constexpr NullZone() noexcept = default;
    template <class... A>
    explicit constexpr NullZone(const A&...) noexcept {}
    constexpr bool active() const noexcept { return false; }
    template <uint32_t = 0, class... A>
    constexpr NullZone args(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class... A>
    constexpr NullZone arg(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class S>
    constexpr NullZone name(const S&) && noexcept {
        return {};
    }
    constexpr NullZone name(std::string_view) && noexcept { return {}; }
    constexpr NullZone flow_begin(uint64_t) && noexcept { return {}; }
    constexpr NullZone flow_step(uint64_t) && noexcept { return {}; }
    constexpr NullZone flow_end(uint64_t) && noexcept { return {}; }
    constexpr NullZone severity(Severity) && noexcept { return {}; }
    template <class... A>
    constexpr NullZone& args(const A&...) & noexcept {
        return *this;
    }
    template <class... A>
    constexpr NullZone& arg(const A&...) & noexcept {
        return *this;
    }
    template <class S>
    constexpr NullZone& name(const S&) & noexcept {
        return *this;
    }
    constexpr NullZone& name(std::string_view) & noexcept { return *this; }
    constexpr NullZone& flow_begin(uint64_t) & noexcept { return *this; }
    constexpr NullZone& flow_step(uint64_t) & noexcept { return *this; }
    constexpr NullZone& flow_end(uint64_t) & noexcept { return *this; }
    constexpr NullZone& severity(Severity) & noexcept { return *this; }
};

template <bool On>
using NamedZone = std::conditional_t<On, ZoneN<kNamedBytes>, NullZone>;

// Left operand of the zone macros' `->*`: the site, an explicit fiber (or none), whether the site's level
// is compiled in.
template <bool On>
struct ZoneHead {
    const SourceLoc* loc;
    Fiber* fiber;
};
template <class C>
SVKT_INL_FN_ auto operator->*(ZoneHead<true> h, Builder<C>&& b) noexcept {
    if constexpr (std::is_same_v<C, chain::Root>) return ZoneN<0, false>(*h.loc, h.fiber, b.c);
    else return ZoneN<C::kEnd, true>(*h.loc, h.fiber, b.c);
}
template <class C>
constexpr NullZone operator->*(ZoneHead<false>, Builder<C>&&) noexcept {
    return {};
}

// ---- instants --------------------------------------------------------------------------------------------
// `InstantHead ->* chain` records the instant right away (the macro is a statement: no object outlives it).
struct InstantHead {
    const SourceLoc* loc;
    uint16_t sev;  // wire severity bits of the macro's option; a chained .severity() replaces them
};
template <class C>
SVKT_INL_FN_ void operator->*(InstantHead h, Builder<C>&& b) noexcept {
    if constexpr (std::is_same_v<C, chain::Root>) {
        instant_x(*h.loc, nullptr, 0, h.sev);
    } else {
        uint8_t buf[C::kEnd > 0 ? C::kEnd : 1];  // intentionally not initialized
        enc::Sink s{buf, 0, h.sev};
        b.c.fill(s);
        instant_x(*h.loc, buf, s.len, s.flags);
    }
}

struct NullInstant {
    constexpr NullInstant() noexcept = default;
    template <class... A>
    explicit constexpr NullInstant(const A&...) noexcept {}
    template <uint32_t = 0, class... A>
    constexpr NullInstant args(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class... A>
    constexpr NullInstant arg(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class S>
    constexpr NullInstant name(const S&) && noexcept {
        return {};
    }
    constexpr NullInstant name(std::string_view) && noexcept { return {}; }
    constexpr NullInstant flow_begin(uint64_t) && noexcept { return {}; }
    constexpr NullInstant flow_step(uint64_t) && noexcept { return {}; }
    constexpr NullInstant flow_end(uint64_t) && noexcept { return {}; }
    constexpr NullInstant severity(Severity) && noexcept { return {}; }
};

// ---- plots -----------------------------------------------------------------------------------------------
// SVKT_PLOT("name", v).name(runtime_name): the only chained call of a plot is a runtime name.
struct PlotName {
    std::string_view n;
    constexpr PlotName name(std::string_view s) && noexcept { return {s}; }
};
struct PlotHead {
    const SourceLoc* loc;
    double value;
};
SVKT_INL_FN_ void operator->*(PlotHead h, PlotName&& n) noexcept { counter(*h.loc, h.value, n.n); }
struct NullPlot {
    constexpr NullPlot() noexcept = default;
    template <class... A>
    explicit constexpr NullPlot(const A&...) noexcept {}
    constexpr NullPlot name(std::string_view) && noexcept { return {}; }
};

}  // namespace detail

// A zone that is not a scope: a command, request or job that begins in one place and ends in another,
// possibly on another thread, while others of its kind overlap it (DESIGN 1.8 "Async zones"). Each one
// is a Fiber of kind Async named after its group, holding one zone at depth 0; viewers show the group
// like a fiber group, marked async, whose rows never put two overlapping ones side by side.
//
//   struct Command { std::string name; svkt::AsyncZone trace; ... };
//   SVKT_ASYNC_BEGIN(cmd.trace, "Commands").name(cmd.name).arg("id", cmd.id);   // when it arrives
//   cmd.trace.end();                                                              // when done (any thread)
//
// Begun with SVKT_ASYNC_BEGIN (the location lives at the call site); ended by end() or by destruction.
// begin and end may run on different threads but not at the same time, and the object must stay
// where it is (not copyable or movable: keep it in the object it traces, a std::optional or a
// std::unique_ptr). Begin it again after it ended for the next one. A runtime name and args are
// written with the zone's end (up to 256 bytes; more is cut and flagged TRUNCATED): until then (a live
// view of a running one) the zone is named after the group. fiber() is the fiber, for FiberScope /
// SVKT_FIBER_ZONE / coro::note_wake while it runs. Not active (no fiber, nothing recorded) when the library
// is inactive or the level is filtered out.
class AsyncZone {
    using Zone = detail::ZoneN<detail::kAsyncBytes>;

public:
    // User-provided: with "= default", value-initialization (AsyncZone{}) would zero the payload buffer.
    AsyncZone() noexcept {}  // NOLINT(modernize-use-equals-default)
    ~AsyncZone() { end(); }
    AsyncZone(const AsyncZone&) = delete;
    AsyncZone& operator=(const AsyncZone&) = delete;

    // Ends the previous one if it is still open, then begins: a fiber named loc.name (the group; at
    // most 47 bytes kept), parent = the calling thread's current track, and a zone at loc on it.
    AsyncZone& begin(const SourceLoc& loc) noexcept {
        end();
        Fiber* f = ::new (static_cast<void*>(fiber_buf_)) Fiber(loc.name ? loc.name : "", 0, FiberKind::Async);
        Zone* z = ::new (static_cast<void*>(zone_buf_)) Zone(loc, f);
        if (!z->active()) {
            z->~Zone();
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
        zone()->~Zone();
        std::launder(reinterpret_cast<Fiber*>(fiber_buf_))->~Fiber();
    }
    bool active() const noexcept { return open_; }
    Fiber* fiber() noexcept { return open_ ? std::launder(reinterpret_cast<Fiber*>(fiber_buf_)) : nullptr; }

    // As on a named zone (copied now, written at the end); an empty name keeps the group's. An invocable
    // name is called only if open.
    template <class S>
    AsyncZone& name(S&& n) noexcept {
        if (!open_) return *this;
        if constexpr (std::is_invocable_v<S&>) {
            const auto v = n();
            if (!std::string_view(v).empty()) zone()->name(std::string_view(v));
        } else if (!std::string_view(n).empty()) {
            zone()->name(std::string_view(n));
        }
        return *this;
    }
    AsyncZone& name(std::string_view n) noexcept {  // a braced list: name({buf})
        if (open_ && !n.empty()) zone()->name(n);
        return *this;
    }
    template <class K, class V>
    AsyncZone& arg(K&& key, V&& value) noexcept {
        if (open_) zone()->arg(std::forward<K>(key), std::forward<V>(value));
        return *this;
    }
    template <class... KV>
    AsyncZone& args(KV&&... kv) noexcept {
        if (open_) zone()->args(std::forward<KV>(kv)...);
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

private:
    Zone* zone() noexcept { return std::launder(reinterpret_cast<Zone*>(zone_buf_)); }
    alignas(Fiber) unsigned char fiber_buf_[sizeof(Fiber)];
    alignas(Zone) unsigned char zone_buf_[sizeof(Zone)];
    bool open_ = false;
};

namespace detail {

// Argument sinks of the SVKT_ENABLED=0 macros. They are only named inside `if constexpr (false)`, the
// never-evaluated operand of a conditional or a loop that never runs (Once<false>; NullZone / NullInstant /
// NullPlot take the arguments there the same way): nothing is evaluated, but variables used only for tracing count
// as used (no unused-variable warning). Not an unevaluated operand (sizeof), which would reject co_await and
// make clang warn about side effects (-Wunevaluated-expression).
template <class... A>
constexpr void unused_(const A&...) noexcept {}

// (a function, so comparing an 8-bit level against 0 does not trigger -Wtype-limits; the
// threshold is an argument so TUs with different SVKT_MIN_COMPILE_LEVEL don't violate the ODR)
constexpr bool level_ge(int level, int min_level) noexcept { return level >= min_level; }

// The range of the statement macros' range-for: one element if the site is compiled in, none if not. The
// macro's chained calls are the loop body, so they run once or never, and the statement ends in that body:
// no `if ... else` that an unbraced user `if` could take for its own (-Wdangling-else on g++ / clang), no
// constant condition (C4127).
template <bool On>
struct Once {
    static constexpr int kOne[1] = {0};
    constexpr const int* begin() const noexcept { return kOne; }
    constexpr const int* end() const noexcept { return kOne + (On ? 1 : 0); }
};

}  // namespace detail
}  // namespace svkt

// ---------------------------------------------------------------------------------------
// Macros
//
//   SVKT_ZONE("name"[, options])          zone to the end of the scope    + chained calls (below)
//   SVKT_FUNCTION([options])              the same, named after the function
//   SVKT_FIBER_ZONE(fiber, "name"[, options])  zone on an explicit svkt::Fiber
//   SVKT_ZONE_NAMED(var, "name"[, options])    a zone variable for args added later: var.arg(k, v)
//   SVKT_FIBER_ZONE_NAMED(var, fiber, "name"[, options])
//   SVKT_INSTANT("name"[, options])       point event                      + chained calls
//   SVKT_WARN("name"[, options]) / SVKT_ERROR(...)   instants with severity Warning / Error
//   SVKT_MESSAGE(options, text)           log message (text: std::string_view, <= 1 KiB)
//   SVKT_MESSAGEF(options, fmt, ...)      log message, printf format (checked by g++ / clang)
//   SVKT_PLOT("name", value[, options])   counter sample                   + .name(runtime_name)
//   SVKT_FRAME("name")                    frame boundary (level Important)
//   SVKT_FLOW_BEGIN(id[, "point name"]) / SVKT_FLOW_STEP / SVKT_FLOW_END   flow points (PROTOCOL 5.4)
//   SVKT_ASYNC_BEGIN(async_zone, "group"[, options])   begins an svkt::AsyncZone + chained calls
//
// Names are string literals (a static const char array also works): they belong to the site, cost nothing
// per event and are the fallback of a runtime name.
//
// Options: constant expressions, any number, any order, later ones win: svkt::Level (default Normal),
// svkt::Color{0xRRGGBB}, svkt::Severity (instants and messages: Warning / Error make the default level
// Critical, so they survive tier demotion and stream level filters; an explicit level wins). Several can be
// combined with `|`: SVKT_MESSAGE(svkt::Level::Detail | svkt::Severity::Warning, "retry").
//
// Chained calls (zones, instants, SVKT_ASYNC_BEGIN; part of the macro's statement):
//   .args("k1", v1, "k2", v2, ...)  .arg("k", v)   values: integers, enums, floats, bool, strings
//                          (bound by reference: write +v or a cast for a bit-field, a member of a packed
//                          struct or an in-class static const member without a definition)
//   .name(runtime_name)    a std::string / string_view / char*, or an invocable called only for an active zone
//   .flow_begin(id) .flow_step(id) .flow_end(id)   flow points bound to the zone / instant
//   .severity(svkt::Severity::Error)   may be a run-time value; the last one wins; the level stays
// A zone's payload is sized at compile time from its chained calls (no calls: 32 bytes): numbers, flows and
// literal keys / values exactly; the run-time strings of one call (std::string, string_view, char*, a char
// buffer, a runtime name) share a budget of 256 bytes, filled in order and cut (TRUNCATED) when it runs out
// (.args<1024>(...) / .name<B>(...) set the budget of one call). The exact-size items of a call are reserved
// first, so a long string never pushes them out. The whole payload is limited to 32 KiB
// (svkt::detail::kMaxPayloadBytes, a compile error beyond), and a record larger than a chunk is dropped.
// SVKT_ZONE_NAMED, SVKT_FIBER_ZONE_NAMED and AsyncZone have a fixed 256-byte buffer instead (filled in call
// order).
//
// One zone macro per source line. SVKT_ZONE, SVKT_FUNCTION, SVKT_FIBER_ZONE and the _NAMED macros declare
// locals named after __LINE__ (svkt_zone_<line>, svkt_fzone_<line>, and <var>_loc), so two of them on one
// line, also in nested blocks or a lambda on that line, or a user macro that expands to two of them, fail to
// compile ("redefinition") or warn about a hidden local (C4456 / -Wshadow). (__COUNTER__ is not used: in
// inline functions of headers it would give different names in different translation units.) The same
// warning can come from an instant inside the lambda of another instant's lazy .name([&] { ... }) (both
// declare svkt_inst_loc_). The other macros are single statements (also safe as the body of an unbraced
// if / else) and have no such limit.
//
// A zone macro is a declaration that lasts to the end of the enclosing scope, so it cannot be the body of
// an unbraced if / else / for / while: `if (x) SVKT_ZONE("a");` does not compile (an error about an
// undeclared svkt_zone_<line>_loc / <var>_loc) instead of silently recording the zone whatever x is.
// Write `if (x) { SVKT_ZONE("a"); ... }`. (With SVKT_ENABLED=0 such a line compiles and does nothing.)
//
// Argument evaluation:
// - SVKT_ENABLED=0: no argument and no chained call is evaluated. The arguments are named only in a
//   discarded `if constexpr` statement, the never-evaluated operand of a conditional (zones) or the body of
//   a range-for over an empty range (instants, plots, async zones), so they are still
//   compiled (a variable declared only under `#if SVKT_ENABLED` cannot be used in a macro), locals used only
//   in them count as used (no unused-variable warning), and a co_await / co_yield in one compiles but is
//   skipped.
// - Level stripped (constant level below SVKT_MIN_COMPILE_LEVEL): instants, messages, plots, frames, flows
//   and SVKT_ASYNC_BEGIN evaluate nothing either (their chained calls included); the fiber of
//   SVKT_FIBER_ZONE* is not evaluated. The chained calls of a stripped ZONE / FUNCTION / FIBER_ZONE ARE
//   evaluated (they are function arguments; nothing is recorded or encoded), like calls on a named zone.
// - Compiled in: every argument is evaluated whenever the statement runs, like a function argument; the
//   chained calls of a zone are evaluated before the zone begins (their cost is not inside the zone) and
//   encoded only if the zone is active (not filtered by set_min_level(), library initialized). Use the
//   invocable form of .name() for an expensive name (std::format...): it is called only for an active zone.
// ---------------------------------------------------------------------------------------
#define SVKT_CAT2_(a, b) a##b
#define SVKT_CAT_(a, b) SVKT_CAT2_(a, b)
#define SVKT_UNIQ_(prefix) SVKT_CAT_(prefix, __LINE__)
#define SVKT_LEVEL_ON_(lvl) (::svkt::detail::level_ge(static_cast<int>(lvl), SVKT_MIN_COMPILE_LEVEL))
#define SVKT_OPTS_(...) (::svkt::detail::opts(__VA_ARGS__))

#if defined(__clang__)
#define SVKT_NO_INIT_ [[clang::uninitialized]]
#elif defined(__GNUC__) && __GNUC__ >= 12
#define SVKT_NO_INIT_ [[gnu::uninitialized]]
#else
#define SVKT_NO_INIT_
#endif

// The range-for of the single-statement macros (detail::Once): the body runs once if `on`, never if not.
#define SVKT_ONCE_(on) \
    [[maybe_unused]] int svkt_once_ : ::svkt::detail::Once<(on)> {}

// Discards the arguments of a compiled-out statement macro (see "Argument evaluation").
#define SVKT_DISCARD_(...)                        \
    do {                                          \
        if constexpr (false) {                    \
            ::svkt::detail::unused_(__VA_ARGS__); \
        }                                         \
    } while (0)

#if SVKT_ENABLED

#define SVKT_LOC_(var, name, lvl, color)                                                                 \
    static constinit ::svkt::SourceLoc var {                                                             \
        name, __FUNCTION__, __FILE__, static_cast<uint32_t>(__LINE__), static_cast<uint32_t>(color), lvl \
    }

// --- zones. The location is declared first: as the body of an unbraced if / for it would then be the
// whole sub-statement, and the zone variable below fails to compile (see "A zone macro is a declaration").
// NOLINTBEGIN(bugprone-macro-parentheses): var is the name of the declared variable, it cannot be parenthesized
#define SVKT_ZONE_IMPL_(var, name, o, fiberp)                                                                        \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, (o).level, (o).color);                                                     \
    static_assert((o).sev == ::svkt::Severity::Info, "svkt: a zone's severity is set with .severity()");             \
    [[maybe_unused]] auto&& var = ::svkt::detail::ZoneHead<SVKT_LEVEL_ON_((o).level)>{&SVKT_CAT_(var, _loc), fiberp} \
                                      ->*::svkt::detail::Builder<::svkt::detail::chain::Root> {}
#define SVKT_ZONE(name, ...) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), name, SVKT_OPTS_(__VA_ARGS__), nullptr)
#define SVKT_FUNCTION(...) SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_zone_), __FUNCTION__, SVKT_OPTS_(__VA_ARGS__), nullptr)
// The fiber expression is evaluated only when the zone is compiled in.
#define SVKT_FIBER_ZONE(fiber, name, ...)                                   \
    SVKT_ZONE_IMPL_(SVKT_UNIQ_(svkt_fzone_), name, SVKT_OPTS_(__VA_ARGS__), \
                    (SVKT_LEVEL_ON_(SVKT_OPTS_(__VA_ARGS__).level) ? &(fiber) : nullptr))

#define SVKT_ZONE_NAMED_IMPL_(var, name, o, fiberp)                                                      \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, (o).level, (o).color);                                         \
    static_assert((o).sev == ::svkt::Severity::Info, "svkt: a zone's severity is set with .severity()"); \
    SVKT_NO_INIT_ [[maybe_unused]] ::svkt::detail::NamedZone<SVKT_LEVEL_ON_((o).level)> var {            \
        SVKT_CAT_(var, _loc), fiberp                                                                     \
    }
// NOLINTEND(bugprone-macro-parentheses)
#define SVKT_ZONE_NAMED(var, name, ...) SVKT_ZONE_NAMED_IMPL_(var, name, SVKT_OPTS_(__VA_ARGS__), nullptr)
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name, ...)          \
    SVKT_ZONE_NAMED_IMPL_(var, name, SVKT_OPTS_(__VA_ARGS__), \
                          (SVKT_LEVEL_ON_(SVKT_OPTS_(__VA_ARGS__).level) ? &(fiber) : nullptr))

// --- instants: one statement, a range-for over detail::Once (see there); the location lives in its
// init-statement (so __FUNCTION__ is the enclosing function's); the chained calls are the loop body, not
// run when the level is stripped.
#define SVKT_INSTANT_IMPL_(name, o)                                                           \
    for (SVKT_LOC_(svkt_inst_loc_, name, ::svkt::detail::event_level(o), (o).color);          \
         SVKT_ONCE_(SVKT_LEVEL_ON_(::svkt::detail::event_level(o))))                          \
        ::svkt::detail::InstantHead{&svkt_inst_loc_, ::svkt::detail::severity_flags((o).sev)} \
                ->*::svkt::detail::Builder<::svkt::detail::chain::Root> {}
#define SVKT_INSTANT(name, ...) SVKT_INSTANT_IMPL_(name, SVKT_OPTS_(__VA_ARGS__))
#define SVKT_WARN(name, ...) SVKT_INSTANT_IMPL_(name, (SVKT_OPTS_(::svkt::Severity::Warning) | SVKT_OPTS_(__VA_ARGS__)))
#define SVKT_ERROR(name, ...) SVKT_INSTANT_IMPL_(name, (SVKT_OPTS_(::svkt::Severity::Error) | SVKT_OPTS_(__VA_ARGS__)))

// --- messages (text limited to 1 KiB: longer text is cut on a UTF-8 code-point boundary, flagged TRUNCATED)
#define SVKT_MESSAGE(o, text)                                                                                          \
    do {                                                                                                               \
        if constexpr (SVKT_LEVEL_ON_(::svkt::detail::event_level(SVKT_OPTS_(o)))) {                                    \
            SVKT_LOC_(svkt_msg_loc_, "", ::svkt::detail::event_level(SVKT_OPTS_(o)), SVKT_OPTS_(o).color);             \
            if constexpr (SVKT_OPTS_(o).sev == ::svkt::Severity::Info) ::svkt::detail::message(svkt_msg_loc_, (text)); \
            else ::svkt::detail::message_sev(svkt_msg_loc_, SVKT_OPTS_(o).sev, (text));                                \
        }                                                                                                              \
    } while (0)
#define SVKT_MESSAGEF(o, ...)                                                                              \
    do {                                                                                                   \
        if constexpr (SVKT_LEVEL_ON_(::svkt::detail::event_level(SVKT_OPTS_(o)))) {                        \
            SVKT_LOC_(svkt_msg_loc_, "", ::svkt::detail::event_level(SVKT_OPTS_(o)), SVKT_OPTS_(o).color); \
            if constexpr (SVKT_OPTS_(o).sev == ::svkt::Severity::Info)                                     \
                ::svkt::detail::messagef(svkt_msg_loc_, __VA_ARGS__);                                      \
            else ::svkt::detail::messagef_sev(svkt_msg_loc_, SVKT_OPTS_(o).sev, __VA_ARGS__);              \
        }                                                                                                  \
    } while (0)

// --- plots, frames, flows
#define SVKT_PLOT_IMPL_(name, value, o)                                                                \
    for (SVKT_LOC_(svkt_plot_loc_, name, (o).level, (o).color); SVKT_ONCE_(SVKT_LEVEL_ON_((o).level))) \
        ::svkt::detail::PlotHead{&svkt_plot_loc_, static_cast<double>(value)}->*::svkt::detail::PlotName {}
#define SVKT_PLOT(name, value, ...) SVKT_PLOT_IMPL_(name, value, SVKT_OPTS_(__VA_ARGS__))

#define SVKT_FRAME(name)                                                   \
    do {                                                                   \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Important)) {          \
            SVKT_LOC_(svkt_frame_loc_, name, ::svkt::Level::Important, 0); \
            ::svkt::detail::frame(svkt_frame_loc_);                        \
        }                                                                  \
    } while (0)

// The optional point name is a string literal (what happens here, e.g. "post" where a task is handed to
// another scheduler): viewers show it next to the point; it costs nothing per event (it belongs to the
// site). `"" __VA_ARGS__` is "" without one.
#define SVKT_FLOW_IMPL_(name, phase, id)                               \
    do {                                                               \
        if constexpr (SVKT_LEVEL_ON_(::svkt::Level::Normal)) {         \
            SVKT_LOC_(svkt_flow_loc_, name, ::svkt::Level::Normal, 0); \
            ::svkt::detail::flow(svkt_flow_loc_, phase, (id));         \
        }                                                              \
    } while (0)
#define SVKT_FLOW_BEGIN(id, ...) SVKT_FLOW_IMPL_("" __VA_ARGS__, 1, id)
#define SVKT_FLOW_STEP(id, ...) SVKT_FLOW_IMPL_("" __VA_ARGS__, 2, id)
#define SVKT_FLOW_END(id, ...) SVKT_FLOW_IMPL_("" __VA_ARGS__, 3, id)

// --- async zones: SVKT_ASYNC_BEGIN(async_zone, "group"[, options]) begins svkt::AsyncZone `async_zone` (an
// lvalue, evaluated only when compiled in) as a fiber named "group" with a zone at this site; the chained
// calls (.name(n), .arg(k, v), ...) go to the async zone.
#define SVKT_ASYNC_BEGIN_IMPL_(az, group, o)                                                             \
    for (SVKT_LOC_(svkt_async_loc_, group, (o).level, (o).color); SVKT_ONCE_(SVKT_LEVEL_ON_((o).level))) \
    (az).begin(svkt_async_loc_)
#define SVKT_ASYNC_BEGIN(az, group, ...) SVKT_ASYNC_BEGIN_IMPL_(az, group, SVKT_OPTS_(__VA_ARGS__))

#else  // !SVKT_ENABLED

// Zones: the chained calls bind to the never-evaluated last operand of the conditional.
#define SVKT_ZONE(name, ...)                         \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svkt_zone_) = \
        true ? ::svkt::detail::NullZone{} : ::svkt::detail::NullZone(name, SVKT_OPTS_(__VA_ARGS__))
#define SVKT_FUNCTION(...)                           \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svkt_zone_) = \
        true ? ::svkt::detail::NullZone{} : ::svkt::detail::NullZone(SVKT_OPTS_(__VA_ARGS__))
#define SVKT_FIBER_ZONE(fiber, name, ...)             \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svkt_fzone_) = \
        true ? ::svkt::detail::NullZone{} : ::svkt::detail::NullZone(fiber, name, SVKT_OPTS_(__VA_ARGS__))
#define SVKT_ZONE_NAMED(var, name, ...)           \
    SVKT_DISCARD_(name, SVKT_OPTS_(__VA_ARGS__)); \
    [[maybe_unused]] ::svkt::detail::NullZone var
#define SVKT_FIBER_ZONE_NAMED(var, fiber, name, ...)     \
    SVKT_DISCARD_(fiber, name, SVKT_OPTS_(__VA_ARGS__)); \
    [[maybe_unused]] ::svkt::detail::NullZone var

// Single-statement macros: the arguments and the chained calls are the body of a loop that never runs.
#define SVKT_INSTANT(name, ...) \
    for (SVKT_ONCE_(false)) ::svkt::detail::NullInstant(name, SVKT_OPTS_(__VA_ARGS__))
#define SVKT_WARN(name, ...) SVKT_INSTANT(name, __VA_ARGS__)
#define SVKT_ERROR(name, ...) SVKT_INSTANT(name, __VA_ARGS__)
#define SVKT_MESSAGE(o, text) SVKT_DISCARD_(SVKT_OPTS_(o), text)
#define SVKT_MESSAGEF(o, ...) SVKT_DISCARD_(SVKT_OPTS_(o), __VA_ARGS__)
#define SVKT_PLOT(name, value, ...) \
    for (SVKT_ONCE_(false)) ::svkt::detail::NullPlot(name, value, SVKT_OPTS_(__VA_ARGS__))
#define SVKT_FRAME(name) SVKT_DISCARD_(name)
#define SVKT_FLOW_BEGIN(id, ...) SVKT_DISCARD_(id, "" __VA_ARGS__)
#define SVKT_FLOW_STEP(id, ...) SVKT_DISCARD_(id, "" __VA_ARGS__)
#define SVKT_FLOW_END(id, ...) SVKT_DISCARD_(id, "" __VA_ARGS__)
#define SVKT_ASYNC_BEGIN(az, group, ...) \
    for (SVKT_ONCE_(false)) ::svkt::detail::NullZone(az, group, SVKT_OPTS_(__VA_ARGS__))

#endif  // SVKT_ENABLED
