// C API (include/svkt/svkt_c.h) on top of the C++ entry points.
#include <svkt/svkt_c.h>

#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include "core.hpp"

#include <svkt/auth.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>

using namespace svkt;
using namespace svkt::detail;

namespace {

struct CZone {
    ZoneState s;
    Payload p;
};
static_assert(sizeof(CZone) <= sizeof(svkt_zone_ctx), "svkt_zone_ctx too small");
static_assert(alignof(CZone) <= alignof(svkt_zone_ctx), "svkt_zone_ctx alignment");
static_assert(sizeof(Payload) <= sizeof(svkt_args), "svkt_args too small");
static_assert(alignof(Payload) <= alignof(svkt_args), "svkt_args alignment");
// svkt_config ends without tail padding (versioning rule in svkt_c.h): its last member ends at sizeof.
static_assert(sizeof(svkt_config) == offsetof(svkt_config, auth_allowed_keys_file) + sizeof(const char*),
              "svkt_config must not end in implicit padding: append a reserved field");
// The C API 5 fields start at the end of the version 4 layout (which ended with reserved0 and no padding).
static_assert(offsetof(svkt_config, auth_required) == offsetof(svkt_config, reserved0) + sizeof(uint32_t),
              "svkt_config: the auth fields must follow reserved0 without a gap");

inline CZone* zc(svkt_zone_ctx* z) noexcept { return reinterpret_cast<CZone*>(z); }
inline const CZone* zc(const svkt_zone_ctx* z) noexcept { return reinterpret_cast<const CZone*>(z); }
inline Payload* pa(svkt_args* a) noexcept { return reinterpret_cast<Payload*>(a); }
inline const Payload* pa(const svkt_args* a) noexcept { return reinterpret_cast<const Payload*>(a); }
inline Fiber* fb(svkt_fiber* f) noexcept { return reinterpret_cast<Fiber*>(f); }

inline std::string_view sv(const char* s, size_t len) noexcept {
    if (!s) return {};
    return len == SVKT_NTS ? std::string_view(s) : std::string_view(s, len);
}
inline std::string_view key_sv(const char* s) noexcept { return s ? std::string_view(s) : std::string_view(); }

// A SourceLoc stand-in for a registered loc id: the id is preset, so no registration happens;
// level and color come from the loc table.
struct LocRef {
    SourceLoc loc{nullptr, nullptr, nullptr, 0, 0, Level::Normal};
    bool ok = false;
    explicit LocRef(uint32_t id) noexcept {
        Global* g = G();
        LocEntry e;
        if (!g || !get_loc(*g, id, e)) return;
        loc.color = e.color;
        loc.level = static_cast<Level>(e.level & 3);
        loc.line = e.line;
        loc.id.store(id, std::memory_order_relaxed);
        ok = true;
    }
};

Level to_level(uint8_t l) noexcept { return static_cast<Level>(l > 3 ? 3 : l); }

// The auth_* fields of the C struct into cfg.auth. Returns "" or the configuration error the C API adds to those
// of svkt::AuthConfig: a non-NULL empty string, or a key list without any key line (the caller clearly tried to set
// one). Credentials cannot contain NUL (PROTOCOL 3.3), so NUL-terminated strings lose nothing.
std::string auth_from_c(const svkt_config& c, AuthConfig& a) {
    std::string err;
    auto take = [&](const char* s, std::string& out, const char* field) {
        if (!s) return;
        if (!*s && err.empty()) err = std::string(field) + " is an empty string";
        out = s;
    };
    a.required = c.auth_required != 0;
    take(c.auth_username, a.username, "auth_username");
    take(c.auth_password, a.password, "auth_password");
    take(c.auth_token, a.token, "auth_token");
    take(c.auth_allowed_keys_file, a.allowed_keys_file, "auth_allowed_keys_file");
    if (c.auth_password_fn) {
        const svkt_auth_password_fn fn = c.auth_password_fn;
        void* const ud = c.auth_user_data;
        a.password_check = [fn, ud](std::string_view user, std::string_view password) {
            std::string u(user), p(password);
            const bool ok = fn(ud, u.c_str(), p.c_str()) != 0;
            auth::wipe(u);
            auth::wipe(p);
            return ok;
        };
    }
    if (c.auth_token_fn) {
        const svkt_auth_token_fn fn = c.auth_token_fn;
        void* const ud = c.auth_user_data;
        a.token_check = [fn, ud](std::string_view token) {
            std::string t(token);
            const bool ok = fn(ud, t.c_str()) != 0;
            auth::wipe(t);
            return ok;
        };
    }
    if (c.auth_allowed_keys) {
        // lines separated by '\n'; '\r' and empty lines ignored
        std::string_view rest(c.auth_allowed_keys);
        while (!rest.empty()) {
            const size_t nl = rest.find('\n');
            std::string_view line = rest.substr(0, nl);
            rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
            std::string l;
            for (const char ch : line)
                if (ch != '\r') l.push_back(ch);
            if (l.find_first_not_of(" \t") != std::string::npos) a.allowed_keys.push_back(std::move(l));
        }
        if (a.allowed_keys.empty() && err.empty()) err = "auth_allowed_keys holds no key line";
    }
    return err;
}

}  // namespace

extern "C" {

uint32_t svkt_c_api_version(void) { return SVKT_C_API_VERSION; }

void svkt_config_init(svkt_config* c) {
    if (!c) return;
    std::memset(c, 0, sizeof *c);
    const Config d;
    c->struct_size = sizeof(svkt_config);
    c->process_name = nullptr;
    c->chunk_size = d.chunk_size;
    c->tier_count = static_cast<uint32_t>(std::min<size_t>(d.tiers.size(), SVKT_MAX_TIERS));
    for (uint32_t i = 0; i < c->tier_count; ++i) {
        c->tiers[i].bytes = d.tiers[i].bytes;
        c->tiers[i].min_level = static_cast<uint8_t>(d.tiers[i].min_level);
    }
    c->reserve_chunks = d.reserve_chunks;
    c->max_threads = d.max_threads;
    c->max_fibers = d.max_fibers;
    c->lock_memory = d.lock_memory ? 1 : 0;
    c->enable_server = d.enable_server ? 1 : 0;
    c->bind_address = nullptr;
    c->port = d.port;
    c->port_range = d.port_range;
    c->enable_discovery = d.enable_discovery ? 1 : 0;
    c->stream_interval_ms = d.stream_interval_ms;
    c->use_tsc = d.use_tsc ? 1 : 0;
    c->allow_remote_save = d.allow_remote_save ? 1 : 0;
    c->allow_remote_save_from_network = d.allow_remote_save_from_network ? 1 : 0;
    c->save_directory = nullptr;
    c->save_max_files = d.save_max_files;
    c->save_max_bytes = d.save_max_bytes;
    c->min_level = static_cast<uint8_t>(d.min_level);
    c->metrics_interval_ms = d.metrics_interval_ms;
    c->metrics_important_ms = d.metrics_important_ms;
    c->discovery_multicast = d.discovery_multicast ? 1 : 0;
    c->max_consumers = d.max_consumers;
    c->reserved0 = 0;
}

int svkt_init(const svkt_config* in) {
    try {
        if (!in) return svkt::init(Config{}) ? 1 : 0;
        // Forward compatibility: a caller compiled against an older (smaller) struct gets
        // defaults for the fields it does not know (the struct has no tail padding, svkt_c.h). A
        // struct_size that does not even cover process_name (0: never set) is refused: the struct
        // behind it may be smaller than ours.
        if (in->struct_size < offsetof(svkt_config, process_name)) return 0;
        svkt_config c;
        svkt_config_init(&c);
        const size_t n = std::min<size_t>(in->struct_size, sizeof c);
        std::memcpy(&c, in, n);
        Config cfg;
        if (c.process_name) cfg.process_name = c.process_name;
        cfg.chunk_size = c.chunk_size;
        if (c.tier_count > 0) {
            cfg.tiers.clear();
            for (uint32_t i = 0; i < c.tier_count && i < SVKT_MAX_TIERS; ++i)
                cfg.tiers.push_back({c.tiers[i].bytes, to_level(c.tiers[i].min_level)});
        }
        cfg.reserve_chunks = c.reserve_chunks;
        cfg.max_threads = c.max_threads;
        cfg.max_fibers = c.max_fibers;
        cfg.lock_memory = c.lock_memory != 0;
        cfg.enable_server = c.enable_server != 0;
        if (c.bind_address) cfg.bind_address = c.bind_address;
        cfg.port = c.port;
        cfg.port_range = c.port_range;
        cfg.enable_discovery = c.enable_discovery != 0;
        cfg.stream_interval_ms = c.stream_interval_ms;
        cfg.use_tsc = c.use_tsc != 0;
        cfg.allow_remote_save = c.allow_remote_save != 0;
        cfg.allow_remote_save_from_network = c.allow_remote_save_from_network != 0;
        if (c.save_directory) cfg.save_directory = c.save_directory;
        cfg.save_max_files = c.save_max_files;
        cfg.save_max_bytes = c.save_max_bytes;
        cfg.min_level = to_level(c.min_level);
        cfg.metrics_interval_ms = c.metrics_interval_ms;
        cfg.metrics_important_ms = c.metrics_important_ms;
        cfg.discovery_multicast = c.discovery_multicast != 0;
        cfg.max_consumers = c.max_consumers;
        struct Wipe {
            AuthConfig& a;
            ~Wipe() { wipe_fixed_credentials(a); }
        } wiper{cfg.auth};
        const std::string auth_err = auth_from_c(c, cfg.auth);
        if (!auth_err.empty()) {
            // Fail closed like a C++ configuration error: init() records, but no server is started (only the first
            // init()'s configuration counts; a later one is ignored anyway).
            if (cfg.enable_server && !G())
                std::fprintf(stderr, "svkt: streaming server not started: auth: %s\n", auth_err.c_str());
            cfg.enable_server = false;
            wipe_fixed_credentials(cfg.auth);
            cfg.auth = AuthConfig{};
        }
        return svkt::init(cfg) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

void svkt_shutdown(void) { svkt::shutdown(); }
int svkt_is_active(void) { return svkt::is_active() ? 1 : 0; }
void svkt_set_min_level(uint8_t level) { svkt::set_min_level(to_level(level)); }
uint8_t svkt_min_level(void) { return static_cast<uint8_t>(svkt::min_level()); }
void svkt_set_thread_name(const char* name) { svkt::set_thread_name(key_sv(name)); }
void svkt_register_thread(const char* name) { svkt::register_thread(key_sv(name)); }
int svkt_set_system_info(const char* key, const char* value) {
    return svkt::set_system_info(key_sv(key), key_sv(value)) ? 1 : 0;
}

uint32_t svkt_loc_register(const char* name, const char* function, const char* file, uint32_t line, uint32_t color,
                           uint8_t level) {
    return register_loc(name ? name : "", function ? function : "", file ? file : "", line, color,
                        static_cast<uint8_t>(level > 3 ? 3 : level));
}

// ---- zones ----
void svkt_zone_begin(svkt_zone_ctx* z, uint32_t loc) {
    if (!z) return;
    CZone* c = zc(z);
    c->p.len = 0;
    c->p.flags = 0;
    LocRef r(loc);
    if (!r.ok) {
        c->s.ctx = nullptr;
        return;
    }
    zone_begin(c->s, r.loc);
}

void svkt_fiber_zone_begin(svkt_zone_ctx* z, svkt_fiber* f, uint32_t loc) {
    if (!z) return;
    CZone* c = zc(z);
    c->p.len = 0;
    c->p.flags = 0;
    LocRef r(loc);
    if (!r.ok || !f) {
        c->s.ctx = nullptr;
        return;
    }
    zone_begin_fiber(c->s, r.loc, *fb(f));
}

void svkt_zone_end(svkt_zone_ctx* z) {
    if (!z) return;
    CZone* c = zc(z);
    if (!c->s.ctx) return;
    if (c->p.len || c->p.flags) zone_end_payload(c->s, c->p);
    else zone_end(c->s);
    c->s.ctx = nullptr;  // a second end is a no-op
}

int svkt_zone_active(const svkt_zone_ctx* z) { return z && zc(z)->s.ctx ? 1 : 0; }

void svkt_zone_name(svkt_zone_ctx* z, const char* name, size_t len) {
    if (z && zc(z)->s.ctx) pl_name(zc(z)->p, sv(name, len));
}
void svkt_zone_arg_i64(svkt_zone_ctx* z, const char* key, int64_t v) {
    if (z && zc(z)->s.ctx) pl_arg_i64(zc(z)->p, key_sv(key), v);
}
void svkt_zone_arg_u64(svkt_zone_ctx* z, const char* key, uint64_t v) {
    if (z && zc(z)->s.ctx) pl_arg_u64(zc(z)->p, key_sv(key), v);
}
void svkt_zone_arg_f64(svkt_zone_ctx* z, const char* key, double v) {
    if (z && zc(z)->s.ctx) pl_arg_f64(zc(z)->p, key_sv(key), v);
}
void svkt_zone_arg_bool(svkt_zone_ctx* z, const char* key, int v) {
    if (z && zc(z)->s.ctx) pl_arg_bool(zc(z)->p, key_sv(key), v != 0);
}
void svkt_zone_arg_str(svkt_zone_ctx* z, const char* key, const char* v, size_t len) {
    if (z && zc(z)->s.ctx) pl_arg_str(zc(z)->p, key_sv(key), sv(v, len));
}
void svkt_zone_flow(svkt_zone_ctx* z, uint8_t phase, uint64_t id) {
    if (z && zc(z)->s.ctx && id && phase >= 1 && phase <= 3) pl_flow(zc(z)->p, phase, id);
}
void svkt_zone_severity(svkt_zone_ctx* z, uint8_t severity) {
    if (!z || !zc(z)->s.ctx) return;
    Payload& p = zc(z)->p;
    p.flags =
        static_cast<uint16_t>((p.flags & ~kPlSeverityMask) | severity_flags(static_cast<svkt::Severity>(severity)));
}

// ---- payload builder ----
void svkt_args_init(svkt_args* a) {
    if (!a) return;
    Payload* p = pa(a);
    p->len = 0;
    p->flags = 0;
}
void svkt_args_name(svkt_args* a, const char* name, size_t len) {
    if (a) pl_name(*pa(a), sv(name, len));
}
void svkt_args_i64(svkt_args* a, const char* key, int64_t v) {
    if (a) pl_arg_i64(*pa(a), key_sv(key), v);
}
void svkt_args_u64(svkt_args* a, const char* key, uint64_t v) {
    if (a) pl_arg_u64(*pa(a), key_sv(key), v);
}
void svkt_args_f64(svkt_args* a, const char* key, double v) {
    if (a) pl_arg_f64(*pa(a), key_sv(key), v);
}
void svkt_args_bool(svkt_args* a, const char* key, int v) {
    if (a) pl_arg_bool(*pa(a), key_sv(key), v != 0);
}
void svkt_args_str(svkt_args* a, const char* key, const char* v, size_t len) {
    if (a) pl_arg_str(*pa(a), key_sv(key), sv(v, len));
}
void svkt_args_flow(svkt_args* a, uint8_t phase, uint64_t id) {
    if (a && id && phase >= 1 && phase <= 3) pl_flow(*pa(a), phase, id);
}

// ---- events ----
void svkt_instant(uint32_t loc, const svkt_args* args) {
    LocRef r(loc);
    if (!r.ok) return;
    instant(r.loc, args ? pa(args) : nullptr);
}
void svkt_instant_sev(uint32_t loc, uint8_t severity, const svkt_args* args) {
    LocRef r(loc);
    if (!r.ok) return;
    instant_sev(r.loc, static_cast<svkt::Severity>(severity), args ? pa(args) : nullptr);
}
void svkt_plot(uint32_t loc, double value) {
    LocRef r(loc);
    if (r.ok) counter(r.loc, value, {});
}
void svkt_plot_named(uint32_t loc, const char* name, size_t len, double value) {
    LocRef r(loc);
    if (r.ok) counter(r.loc, value, sv(name, len));
}
void svkt_message(uint32_t loc, const char* text, size_t len) {
    LocRef r(loc);
    if (r.ok) message(r.loc, sv(text, len));
}
void svkt_message_sev(uint32_t loc, uint8_t severity, const char* text, size_t len) {
    LocRef r(loc);
    if (r.ok) message_sev(r.loc, static_cast<svkt::Severity>(severity), sv(text, len));
}
void svkt_frame(uint32_t loc) {
    LocRef r(loc);
    if (r.ok) frame(r.loc);
}
void svkt_flow(uint32_t loc, uint8_t phase, uint64_t id) {
    LocRef r(loc);
    if (r.ok) flow(r.loc, phase, id);
}

// ---- fibers ----
svkt_fiber* svkt_fiber_create(const char* name, uint64_t parent_track) {
    Fiber* f = new (std::nothrow) Fiber(key_sv(name), parent_track);
    return reinterpret_cast<svkt_fiber*>(f);
}
void svkt_fiber_destroy(svkt_fiber* f) { delete fb(f); }
uint64_t svkt_fiber_track(const svkt_fiber* f) { return f ? reinterpret_cast<const Fiber*>(f)->track_id() : 0; }
void svkt_fiber_set_name(svkt_fiber* f, const char* name) {
    if (f) fb(f)->set_name(key_sv(name));
}
int svkt_fiber_enter(svkt_fiber* f) {
    if (!f || !fiber_enter(*fb(f))) return 0;
    fiber_resumed(*fb(f));
    return 1;
}
void svkt_fiber_leave(void) { fiber_leave(); }
void svkt_fiber_note_wake(svkt_fiber* f) {
    if (f) fiber_note_wake(*fb(f));
}

// ---- misc ----
int svkt_save(const char* path) { return path && svkt::save(path) ? 1 : 0; }
int svkt_export_chrome_json(const char* path) { return path && svkt::export_chrome_json(path) ? 1 : 0; }
uint64_t svkt_new_flow_id(void) { return svkt::new_flow_id(); }
uint64_t svkt_now_ticks(void) { return svkt::now_ticks(); }
double svkt_ns_per_tick(void) { return svkt::ns_per_tick(); }
uint64_t svkt_instance_id(void) { return svkt::instance_id(); }

// Forward compatibility as svkt_init(): the caller declares its struct's size and gets only the bytes it has
// room for (a caller built against an older, smaller svkt_stats is never overrun).
void svkt_get_stats(svkt_stats* out) {
    if (!out || out->struct_size < sizeof out->struct_size) return;
    const Stats s = svkt::stats();
    svkt_stats r;
    std::memset(&r, 0, sizeof r);
    r.events_written = s.events_written;
    r.events_demoted = s.events_demoted;
    r.events_discarded = s.events_discarded;
    r.events_streamed = s.events_streamed;
    r.events_dropped_stream = s.events_dropped_stream;
    r.events_dropped_no_chunk = s.events_dropped_no_chunk;
    r.events_dropped_reentrant = s.events_dropped_reentrant;
    r.chunks_total = s.chunks_total;
    r.chunks_free = s.chunks_free;
    r.threads = s.threads;
    r.fibers = s.fibers;
    r.client_connected = s.client_connected ? 1 : 0;
    r.port = s.port;
    r.memory_locked = s.memory_locked ? 1 : 0;
    r.auth_failures = s.auth_failures;
    r.struct_size = static_cast<uint32_t>(std::min<size_t>(out->struct_size, sizeof r));
    std::memcpy(out, &r, r.struct_size);
}

}  // extern "C"
