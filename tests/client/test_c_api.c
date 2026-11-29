/* C API scenario (compiled as C). Called by test_c_api_main.cpp, which decodes the saved file. */
#include <svkt/svkt_c.h>

#include <string.h>

/* svkt_config ends without implicit tail padding (versioning rule in svkt_c.h), checked by the C compiler too
 * (C99 has no _Static_assert: a negative array size fails the build). */
typedef char svkt_config_has_no_tail_padding[sizeof(svkt_config) == offsetof(svkt_config, reserved0) + sizeof(uint32_t)
                                                 ? 1
                                                 : -1];

/* The size of the layout before metrics_interval_ms was appended: a caller built against it. */
#define SVKT_C_OLDER_CONFIG_SIZE offsetof(svkt_config, metrics_interval_ms)

int svkt_c_scenario_init(void) {
    svkt_config cfg, older;
    svkt_config_init(&cfg);
    if (cfg.struct_size != sizeof(svkt_config) || cfg.reserved0 != 0) return 0;
    if (cfg.tier_count < 1 || cfg.port != 47474) return 0;
    /* defaults keep a producer off the network: loopback listener (NULL), so multicast (on) stays on loopback */
    if (cfg.bind_address != NULL || !cfg.enable_discovery || cfg.discovery_multicast != 1) return 0;
    cfg.process_name = "svkt_c_test";
    cfg.enable_server = 0;
    cfg.enable_discovery = 0;
    cfg.port = 0;
    cfg.bind_address = "127.0.0.1";
    cfg.tier_count = 2;
    cfg.tiers[0].bytes = 8u << 20;
    cfg.tiers[0].min_level = SVKT_LEVEL_DETAIL;
    cfg.tiers[1].bytes = 2u << 20;
    cfg.tiers[1].min_level = SVKT_LEVEL_IMPORTANT;
    cfg.max_threads = 16;
    cfg.max_fibers = 64;

    /* struct_size never set (0) or too small to reach process_name: refused, nothing initialized */
    memcpy(&older, &cfg, sizeof older);
    older.struct_size = 0;
    if (svkt_init(&older) || svkt_is_active()) return 0;
    older.struct_size = 4;
    if (svkt_init(&older) || svkt_is_active()) return 0;

    /* A caller built against an older, smaller layout: the bytes after its struct_size are garbage (0xAB), and
     * the fields appended since (metrics_*, discovery_multicast, max_consumers, reserved0) get their defaults
     * (checked by test_c_api_main.cpp in the library's effective configuration). */
    memset(&older, 0xAB, sizeof older);
    memcpy(&older, &cfg, SVKT_C_OLDER_CONFIG_SIZE);
    older.struct_size = (uint32_t)SVKT_C_OLDER_CONFIG_SIZE;
    return svkt_init(&older);
}

/* svkt_get_stats() writes only the struct_size bytes the caller declares (forward compatibility, as svkt_config). */
static int svkt_c_scenario_stats_sizes(void) {
    svkt_stats st;
    struct newer {
        svkt_stats s;
        uint64_t added_later;
    } big;
    const uint32_t older = (uint32_t)offsetof(svkt_stats, chunks_total); /* an older struct: up to the event counts */

    memset(&st, 0xAB, sizeof st);
    st.struct_size = 0; /* not set: nothing is written */
    svkt_get_stats(&st);
    if (st.struct_size != 0 || st.events_written != 0xABABABABABABABABull) return 0;
    svkt_get_stats(NULL);

    memset(&st, 0xAB, sizeof st);
    st.struct_size = older;
    svkt_get_stats(&st);
    if (st.struct_size != older || st.events_written == 0xABABABABABABABABull) return 0;
    if (st.chunks_total != 0xABABABABABABABABull || (uint32_t)st.memory_locked != 0xABABABABu) return 0;

    memset(&big, 0xAB, sizeof big);
    big.s.struct_size = (uint32_t)sizeof big;
    svkt_get_stats(&big.s);
    if (big.s.struct_size != sizeof(svkt_stats) || big.s.chunks_total == 0) return 0;
    if (big.added_later != 0xABABABABABABABABull) return 0;
    return 1;
}

/* Library and header versions agree; the version macros are usable in C preprocessor conditions. */
#if !defined(SVKT_VERSION) || \
    SVKT_VERSION != SVKT_VERSION_NUMBER(SVKT_VERSION_MAJOR, SVKT_VERSION_MINOR, SVKT_VERSION_PATCH)
#error "svkt_c.h must provide the version macros of svkt/version.h"
#endif
static int svkt_c_scenario_versions(void) {
    static const char version[] = SVKT_VERSION_STRING;
    return svkt_c_api_version() == SVKT_C_API_VERSION && SVKT_C_API_VERSION >= 4 && sizeof version >= 6;
}

/* Records a known set of events; returns 1 on success. *out_fiber_track and *out_flow receive the
 * fiber track and the flow id used. */
int svkt_c_scenario(const char* save_path, const char* json_path, uint64_t* out_fiber_track, uint64_t* out_flow) {
    static uint32_t loc_zone, loc_inner, loc_instant, loc_plot, loc_msg, loc_frame, loc_flow, loc_fzone, loc_dyn,
        loc_warn, loc_sev_zone;
    svkt_zone_ctx z, inner, fz, dz;
    svkt_args a;
    svkt_fiber* fiber;
    svkt_stats st;
    uint64_t flow;

    if (!svkt_is_active()) return 0;
    if (!svkt_c_scenario_versions()) return 0;
    svkt_set_thread_name("c main");
    if (!svkt_set_system_info("c_version", "1.0")) return 0;
    if (svkt_set_system_info("os", "refused")) return 0;
    loc_zone = svkt_loc_register("c_zone", "svkt_c_scenario", __FILE__, __LINE__, 0x112233, SVKT_LEVEL_NORMAL);
    loc_inner = svkt_loc_register("c_inner", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_DETAIL);
    loc_instant = svkt_loc_register("c_instant", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_IMPORTANT);
    loc_plot = svkt_loc_register("c_plot", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
    loc_msg = svkt_loc_register("", "svkt_c_scenario", __FILE__, __LINE__, 0xFF0000, SVKT_LEVEL_CRITICAL);
    loc_frame = svkt_loc_register("c_camera", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_IMPORTANT);
    loc_flow = svkt_loc_register("", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
    loc_fzone = svkt_loc_register("c_fiber_zone", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
    loc_dyn = svkt_loc_register("", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
    loc_warn = svkt_loc_register("c_warn", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_CRITICAL);
    loc_sev_zone = svkt_loc_register("c_sev_zone", "svkt_c_scenario", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
    if (!loc_zone || !loc_inner || loc_zone == loc_inner) return 0;

    flow = svkt_new_flow_id();
    if (!flow) return 0;
    *out_flow = flow;

    svkt_zone_begin(&z, loc_zone);
    if (!svkt_zone_active(&z)) return 0;
    svkt_zone_arg_i64(&z, "i64", -5);
    svkt_zone_arg_u64(&z, "u64", 18446744073709551615ull);
    svkt_zone_arg_f64(&z, "f64", 2.5);
    svkt_zone_arg_bool(&z, "flag", 1);
    svkt_zone_arg_str(&z, "str", "hello world", 5); /* "hello" */
    svkt_zone_arg_str(&z, "nts", "full", SVKT_NTS);
    svkt_zone_flow(&z, SVKT_FLOW_PHASE_BEGIN, flow);
    {
        svkt_zone_begin(&inner, loc_inner);
        svkt_zone_end(&inner);
        svkt_zone_end(&inner); /* second end is a no-op */
    }
    svkt_args_init(&a);
    svkt_args_i64(&a, "count", 3);
    svkt_args_flow(&a, SVKT_FLOW_PHASE_STEP, flow);
    svkt_instant(loc_instant, &a);
    svkt_instant(loc_instant, NULL);
    svkt_plot(loc_plot, 1.25);
    svkt_plot_named(loc_plot, "c_plot_named", SVKT_NTS, 7.0);
    svkt_message(loc_msg, "c message text", SVKT_NTS);
    svkt_frame(loc_frame);
    svkt_flow(loc_flow, SVKT_FLOW_PHASE_END, flow);
    svkt_zone_end(&z);

    svkt_zone_begin(&dz, loc_dyn);
    svkt_zone_name(&dz, "c_dynamic_name", SVKT_NTS);
    svkt_zone_end(&dz);

    /* severities */
    svkt_instant_sev(loc_warn, SVKT_SEVERITY_WARNING, NULL);
    svkt_args_init(&a);
    svkt_args_i64(&a, "code", 4);
    svkt_instant_sev(loc_warn, SVKT_SEVERITY_ERROR, &a);
    svkt_message_sev(loc_msg, SVKT_SEVERITY_ERROR, "c error text", SVKT_NTS);
    svkt_zone_begin(&dz, loc_sev_zone); /* severity only, no payload */
    svkt_zone_severity(&dz, SVKT_SEVERITY_WARNING);
    svkt_zone_end(&dz);

    /* invalid loc ids are ignored */
    svkt_zone_begin(&dz, 0);
    if (svkt_zone_active(&dz)) return 0;
    svkt_zone_end(&dz);
    svkt_instant(0xFFFFFFF0u, NULL);

    /* level filter */
    svkt_set_min_level(SVKT_LEVEL_IMPORTANT);
    if (svkt_min_level() != SVKT_LEVEL_IMPORTANT) return 0;
    svkt_zone_begin(&dz, loc_zone);
    if (svkt_zone_active(&dz)) return 0; /* Normal < Important */
    svkt_zone_end(&dz);
    svkt_set_min_level(SVKT_LEVEL_DETAIL);

    /* fibers */
    fiber = svkt_fiber_create("c fiber", 0);
    if (!fiber || !svkt_fiber_track(fiber)) return 0;
    *out_fiber_track = svkt_fiber_track(fiber);
    svkt_fiber_zone_begin(&fz, fiber, loc_fzone);
    svkt_zone_end(&fz);
    if (!svkt_fiber_enter(fiber)) return 0;
    svkt_zone_begin(&inner, loc_inner); /* recorded on the fiber while entered */
    svkt_zone_end(&inner);
    svkt_fiber_leave();
    svkt_fiber_set_name(fiber, "c fiber renamed");
    svkt_fiber_destroy(fiber);

    if (svkt_now_ticks() == 0 || svkt_ns_per_tick() <= 0 || svkt_instance_id() == 0) return 0;
    memset(&st, 0, sizeof st);
    st.struct_size = sizeof st;
    svkt_get_stats(&st);
    if (st.struct_size != sizeof st) return 0;
    if (st.events_written < 10 || st.chunks_total == 0 || st.port != 0) return 0;
    if (!svkt_c_scenario_stats_sizes()) return 0;

    if (!svkt_save(save_path)) return 0;
    if (!svkt_export_chrome_json(json_path)) return 0;
    if (svkt_save(NULL)) return 0;
    return 1;
}
