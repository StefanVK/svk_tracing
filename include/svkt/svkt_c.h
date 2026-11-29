/* SVKT - C API (DESIGN 1.10), for C code linked against the static svkt library.
 *
 * Version 0.x (<svkt/version.h>: SVKT_VERSION, SVKT_VERSION_STRING): the API may still change between minor
 * versions; SVKT_C_API_VERSION changes with it, and svkt_c_api_version() tells a binding which version the
 * library it loaded implements. The flow functions (svkt_flow, svkt_zone_flow, svkt_args_flow,
 * SVKT_FLOW_PHASE_*) are provisional: their names may change before 1.0.
 *
 * Only a static library is built, and these declarations carry no export attribute, so ctypes / cffi /
 * P-Invoke cannot load them as they are. To use them from another language today, build your own shared
 * library that links svkt and exports the svkt_* functions: on Windows list them in a .def file (EXPORTS
 * also pulls c_api.obj out of svkt.lib; WINDOWS_EXPORT_ALL_SYMBOLS alone exports nothing from a static
 * library); on Linux build svkt with POSITION_INDEPENDENT_CODE and link it with -Wl,--whole-archive.
 * Build the binding's struct layouts (svkt_config, svkt_zone_ctx, svkt_args, svkt_stats) from this header of
 * the same version: svkt_config_init() writes sizeof(svkt_config) bytes. svkt_init() and svkt_get_stats()
 * read / write only the struct_size bytes the caller declares.
 *
 * Mirrors the C++ API (svkt.hpp). Source locations are registered once with svkt_loc_register()
 * (strings copied) and referenced by their id; zones use a caller-held svkt_zone_ctx (stack or
 * binding object, no allocation). All strings are UTF-8. String parameters with a length accept
 * SVKT_NTS for NUL-terminated strings. Every function is safe to call before svkt_init() and
 * after svkt_shutdown() (events are then ignored).
 *
 *   static uint32_t loc_decode;  // registered once, after svkt_init() and before worker threads start
 *   void app_init(void) {
 *       svkt_config cfg; svkt_config_init(&cfg); cfg.process_name = "app"; svkt_init(&cfg);
 *       loc_decode = svkt_loc_register("decode", "decode_frame", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
 *   }
 *   void decode_frame(int frame) {  // any thread
 *       svkt_zone_ctx z; svkt_zone_begin(&z, loc_decode); svkt_zone_arg_i64(&z, "frame", frame); ... svkt_zone_end(&z);
 *   }
 *
 * svkt_loc_register() is thread safe, but each call creates a new location: do not register lazily from code that
 * several threads run (an unsynchronised "if (!loc) loc = ..." is a data race and registers duplicates); register
 * at startup, or guard it with pthread_once / call_once / C11 atomics.
 */
#ifndef SVKT_C_H
#define SVKT_C_H

#include <stddef.h>
#include <stdint.h>

#include <svkt/version.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 2: severities (svkt_instant_sev, svkt_message_sev, svkt_zone_severity)
 * 3: svkt_stats.struct_size (set by the caller), svkt_c_api_version()
 * 4: svkt_config.reserved0 (no tail padding), svkt_init() fails for struct_size 0 */
#define SVKT_C_API_VERSION 4

#define SVKT_LEVEL_DETAIL 0
#define SVKT_LEVEL_NORMAL 1
#define SVKT_LEVEL_IMPORTANT 2
#define SVKT_LEVEL_CRITICAL 3

/* Severity of a record (svkt::Severity): independent of its level, which comes from the loc. A warning or
 * error that must survive tier demotion needs a loc registered with SVKT_LEVEL_CRITICAL. */
#define SVKT_SEVERITY_INFO 0
#define SVKT_SEVERITY_WARNING 1
#define SVKT_SEVERITY_ERROR 2

#define SVKT_FLOW_PHASE_BEGIN 1
#define SVKT_FLOW_PHASE_STEP 2
#define SVKT_FLOW_PHASE_END 3

#define SVKT_NTS ((size_t)-1) /* "NUL-terminated" string length */
#define SVKT_MAX_TIERS 8

typedef struct svkt_tier_config {
    uint64_t bytes;    /* share of the chunk pool */
    uint8_t min_level; /* SVKT_LEVEL_* */
} svkt_tier_config;

/* Configuration; initialize with svkt_config_init() (defaults of svkt::Config), then modify. A caller that fills
 * it by hand zeroes the whole struct first and sets struct_size = sizeof(svkt_config).
 *
 * Versioning: svkt_init() copies the first struct_size bytes over the defaults, so a caller built against an
 * older, smaller layout gets the defaults for the fields appended since. Rule for every change: fields are only
 * appended, and the struct never ends in implicit tail padding (a named reserved field fills it; a later field of
 * the same size may take that field's place), so a field appended later always starts at or after the end of
 * every older layout and is never read from an older caller's padding. struct_size below
 * offsetof(svkt_config, process_name) (0 included: never set) makes svkt_init() fail. */
typedef struct svkt_config {
    uint32_t struct_size;     /* sizeof(svkt_config); set by svkt_config_init() */
    const char* process_name; /* NULL or "" = executable name */
    uint32_t chunk_size;
    uint32_t tier_count; /* 1..SVKT_MAX_TIERS entries of tiers[] are used */
    svkt_tier_config tiers[SVKT_MAX_TIERS];
    uint32_t reserve_chunks;
    uint32_t max_threads;
    uint32_t max_fibers;
    int32_t lock_memory;
    int32_t enable_server;
    const char* bind_address; /* NULL = "127.0.0.1" (this machine only); "0.0.0.0" = every interface;
                                 "" is refused (no server), see svkt::Config::bind_address */
    uint16_t port;            /* 0 = ephemeral */
    uint16_t port_range;
    int32_t enable_discovery; /* local registry file */
    uint32_t stream_interval_ms;
    int32_t use_tsc;
    int32_t allow_remote_save;
    int32_t allow_remote_save_from_network;
    /* UTF-8; NULL or "" = %TEMP%\svkt (Windows), <TMPDIR or /tmp>/svkt-<euid> (POSIX, private 0700) */
    const char* save_directory;
    uint32_t save_max_files;
    uint64_t save_max_bytes;
    uint8_t min_level;
    uint32_t metrics_interval_ms;  /* process metrics ("sys.*" counters); 0 = off */
    uint32_t metrics_important_ms; /* one sample this often at SVKT_LEVEL_IMPORTANT; 0 = none */
    int32_t discovery_multicast;   /* also announce by multicast (needs enable_discovery); default 1 */
    uint32_t max_consumers;        /* consumers served at the same time (1 .. 64); default 4 */
    uint32_t reserved0;            /* must be 0 (svkt_config_init sets it); ends the struct without padding */
} svkt_config;

/* Library counters, filled by svkt_get_stats(); the fields are those of svkt::Stats (documented in svkt.hpp). */
typedef struct svkt_stats {
    /* in: sizeof(svkt_stats), set by the caller before svkt_get_stats(); out: the bytes written */
    uint32_t struct_size;
    uint64_t events_written, events_demoted, events_discarded, events_streamed, events_dropped_stream,
        events_dropped_no_chunk, events_dropped_reentrant;
    uint64_t chunks_total, chunks_free;
    uint32_t threads, fibers;
    int32_t client_connected;
    uint16_t port;
    int32_t memory_locked;
} svkt_stats;

/* Caller-held zone state (runtime name, args and flows are stored inline, 256 bytes max). */
typedef struct svkt_zone_ctx {
    uint64_t opaque[40];
} svkt_zone_ctx;

/* Payload builder for instants (runtime name, args, flows; 256 bytes max). */
typedef struct svkt_args {
    uint64_t opaque[34];
} svkt_args;

typedef struct svkt_fiber svkt_fiber;

/* ---- lifecycle ---- */
uint32_t svkt_c_api_version(void); /* SVKT_C_API_VERSION of the library's own build */
void svkt_config_init(svkt_config* cfg);
/* NULL = defaults; 1 on success, 0 on failure (also for a struct_size that does not reach process_name) */
int svkt_init(const svkt_config* cfg);
void svkt_shutdown(void);
int svkt_is_active(void);
void svkt_set_min_level(uint8_t level);
uint8_t svkt_min_level(void);
void svkt_set_thread_name(const char* name);
void svkt_register_thread(const char* name); /* name may be NULL */
/* svkt::set_system_info: adds / replaces a line of the reported system info (e.g. "version"); value NULL or ""
   removes it. 1 on success, 0 for a NULL / empty or reserved key or too many keys. */
int svkt_set_system_info(const char* key, const char* value);

/* ---- source locations ---- */
/* Registers a location (strings copied/interned once). Returns its id, 0 if not initialized.
 * Register once and cache the id (each call creates a new location). */
uint32_t svkt_loc_register(const char* name, const char* function, const char* file, uint32_t line, uint32_t color,
                           uint8_t level);

/* ---- zones ---- */
void svkt_zone_begin(svkt_zone_ctx* z, uint32_t loc);
void svkt_zone_end(svkt_zone_ctx* z);
int svkt_zone_active(const svkt_zone_ctx* z); /* 0 if filtered out / inactive */
void svkt_zone_name(svkt_zone_ctx* z, const char* name, size_t len);
void svkt_zone_arg_i64(svkt_zone_ctx* z, const char* key, int64_t value);
void svkt_zone_arg_u64(svkt_zone_ctx* z, const char* key, uint64_t value);
void svkt_zone_arg_f64(svkt_zone_ctx* z, const char* key, double value);
void svkt_zone_arg_bool(svkt_zone_ctx* z, const char* key, int value);
void svkt_zone_arg_str(svkt_zone_ctx* z, const char* key, const char* value, size_t len);
void svkt_zone_flow(svkt_zone_ctx* z, uint8_t phase, uint64_t flow_id); /* SVKT_FLOW_PHASE_* */
void svkt_zone_severity(svkt_zone_ctx* z, uint8_t severity);            /* SVKT_SEVERITY_*; the last call wins */

/* ---- instants, counters, messages, frames, flows ---- */
void svkt_args_init(svkt_args* a);
void svkt_args_name(svkt_args* a, const char* name, size_t len);
void svkt_args_i64(svkt_args* a, const char* key, int64_t value);
void svkt_args_u64(svkt_args* a, const char* key, uint64_t value);
void svkt_args_f64(svkt_args* a, const char* key, double value);
void svkt_args_bool(svkt_args* a, const char* key, int value);
void svkt_args_str(svkt_args* a, const char* key, const char* value, size_t len);
void svkt_args_flow(svkt_args* a, uint8_t phase, uint64_t flow_id);

void svkt_instant(uint32_t loc, const svkt_args* args);                       /* args may be NULL */
void svkt_instant_sev(uint32_t loc, uint8_t severity, const svkt_args* args); /* SVKT_SEVERITY_* */
void svkt_plot(uint32_t loc, double value);
void svkt_plot_named(uint32_t loc, const char* name, size_t len, double value);
void svkt_message(uint32_t loc, const char* text, size_t len); /* level and color from the loc */
void svkt_message_sev(uint32_t loc, uint8_t severity, const char* text, size_t len);
void svkt_frame(uint32_t loc);
void svkt_flow(uint32_t loc, uint8_t phase, uint64_t flow_id); /* bound to the innermost zone */

/* ---- fibers ---- */
/* Allocates a fiber (virtual track). parent_track 0 = the calling thread's current track. */
svkt_fiber* svkt_fiber_create(const char* name, uint64_t parent_track);
void svkt_fiber_destroy(svkt_fiber* f); /* marks the track ended and frees it */
uint64_t svkt_fiber_track(const svkt_fiber* f);
void svkt_fiber_set_name(svkt_fiber* f, const char* name);
/* Zone recorded on the fiber's track and depth (no thread involvement). */
void svkt_fiber_zone_begin(svkt_zone_ctx* z, svkt_fiber* f, uint32_t loc);
/* Enter/leave the fiber on the calling thread (events then record on it); pair on one thread. */
int svkt_fiber_enter(svkt_fiber* f);
void svkt_fiber_leave(void);
void svkt_fiber_note_wake(svkt_fiber* f);

/* ---- snapshots, ids, time ---- */
/* path: UTF-8 on every platform (on Windows not the ANSI code page; convert wide paths with
 * WideCharToMultiByte(CP_UTF8, ...)). 1 on success, 0 on failure. */
int svkt_save(const char* path);
int svkt_export_chrome_json(const char* path);
uint64_t svkt_new_flow_id(void);
uint64_t svkt_now_ticks(void);
double svkt_ns_per_tick(void);
uint64_t svkt_instance_id(void);
/* Fills the first out->struct_size bytes of *out (at most sizeof(svkt_stats) of the library's header) and sets
 * out->struct_size to the bytes written: a caller built against an older, smaller struct gets only the fields it
 * knows, a newer, larger one learns which fields were filled (the rest are left as they were). Writes nothing if
 * out is NULL or out->struct_size does not cover the struct_size field itself. */
void svkt_get_stats(svkt_stats* out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SVKT_C_H */
