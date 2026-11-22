// svkt_api_bench: cost of the prototype chainable API (include/svkt/next.hpp) next to the SVKT_* macros.
//
//   svkt_api_bench [--quick]
//
// 1. Single-thread ns per operation, old and new measured alternately, median of 9 rounds.
// 2. Stack bytes per nesting level (a recursive function with one zone per level).
#include <svkt/next.hpp>
#include <svkt/svkt.hpp>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#define BENCH_NOINLINE __declspec(noinline)
#else
#define BENCH_NOINLINE __attribute__((noinline))
#endif

namespace {

using Clock = std::chrono::steady_clock;
volatile uint64_t g_sink = 0;

template <class Fn>
double measure(uint64_t n, Fn&& fn) {
    for (uint64_t i = 0; i < n / 10; ++i) fn(i);
    const auto t0 = Clock::now();
    for (uint64_t i = 0; i < n; ++i) fn(i);
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(n);
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct Case {
    const char* name;
    double (*old_fn)(uint64_t);
    double (*new_fn)(uint64_t);
};

const std::string g_dyn = "dynamic zone name";
const std::string g_model = "model-7b";
uint64_t g_flow = 1;

// --- the cases (each lambda body is one operation) ------------------------------------------------------
double old_static(uint64_t n) {
    return measure(n, [](uint64_t) { SVKT_ZONE("b_static"); });
}
double old_static2(uint64_t n) {
    return measure(n, [](uint64_t) { SVKT_ZONE("b_static2"); });
}
double new_static2(uint64_t n) {
    return measure(n, [](uint64_t) { SVKTX_ZONE("b_static2_x"); });
}
double new_static(uint64_t n) {
    return measure(n, [](uint64_t) { SVKTX_ZONE("b_static_x"); });
}
double old_args2(uint64_t n) {
    return measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED(z, "b_args2");
        z.arg("frame", i).arg("gain", 1.5);
    });
}
double old_args2_macro(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKT_ZONE_ARGS("b_args2m", "frame", i, "gain", 1.5); });
}
double new_args2(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_ZONE("b_args2_x").args("frame", i, "gain", 1.5); });
}
double new_args2_chain(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_ZONE("b_args2c_x").arg("frame", i).arg("gain", 1.5); });
}
double old_dyn_args2(uint64_t n) {
    return measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED_DYN(z, std::string_view(g_dyn));
        z.arg("frame", i).arg("gain", 1.5);
    });
}
double new_dyn_args2(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_ZONE("b_dyn_x").name(g_dyn).args("frame", i, "gain", 1.5); });
}
double old_str_arg(uint64_t n) {
    return measure(n, [](uint64_t) {
        SVKT_ZONE_NAMED(z, "b_str");
        z.arg("model", g_model);
    });
}
double new_str_arg(uint64_t n) {
    return measure(n, [](uint64_t) { SVKTX_ZONE("b_str_x").args("model", g_model); });
}
double old_flow_args(uint64_t n) {
    return measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED(z, "b_flow");
        z.flow_end(g_flow).arg("frame", i).arg("verdict", "ok");
    });
}
double new_flow_args(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_ZONE("b_flow_x").flow_end(g_flow).args("frame", i, "verdict", "ok"); });
}
double old_instant(uint64_t n) {
    return measure(n, [](uint64_t) { SVKT_INSTANT("b_inst"); });
}
double new_instant(uint64_t n) {
    return measure(n, [](uint64_t) { SVKTX_INSTANT("b_inst_x"); });
}
double old_instant_args(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKT_INSTANT_ARGS("b_inst_a", "frame", i, "gain", 1.5); });
}
double new_instant_args(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_INSTANT("b_inst_a_x").args("frame", i, "gain", 1.5); });
}
double old_filtered(uint64_t n) {
    return measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED_L(z, "b_filt", svkt::Level::Detail);
        z.arg("frame", i);
    });
}
double new_filtered(uint64_t n) {
    return measure(n, [](uint64_t i) { SVKTX_ZONE("b_filt_x", svkt::Level::Detail).args("frame", i); });
}

// --- stack per nesting level ----------------------------------------------------------------------------
// Each level records one zone and recurses inside it; the distance between two levels' locals is the frame.
uintptr_t g_addr[4];
BENCH_NOINLINE void rec_old_plain(int d) {
    SVKT_ZONE("s_old_plain");
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_old_plain(d + 1);
}
BENCH_NOINLINE void rec_new_plain(int d) {
    SVKTX_ZONE("s_new_plain");
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_new_plain(d + 1);
}
BENCH_NOINLINE void rec_old_args(int d) {
    SVKT_ZONE_NAMED(z, "s_old_args");
    z.arg("frame", d).arg("gain", 1.5);
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_old_args(d + 1);
}
BENCH_NOINLINE void rec_new_args(int d) {
    SVKTX_ZONE("s_new_args").args("frame", d, "gain", 1.5);
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_new_args(d + 1);
}
BENCH_NOINLINE void rec_new_chain3(int d) {
    SVKTX_ZONE("s_new_chain3").arg("frame", d).arg("gain", 1.5).flow_end(g_flow);
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_new_chain3(d + 1);
}
BENCH_NOINLINE void rec_old_str(int d) {
    SVKT_ZONE_NAMED(z, "s_old_str");
    z.arg("model", g_model);
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_old_str(d + 1);
}
BENCH_NOINLINE void rec_new_str(int d) {
    SVKTX_ZONE("s_new_str").args("model", g_model);
    volatile char mark = 0;
    g_addr[d] = reinterpret_cast<uintptr_t>(&mark);
    if (d < 3) rec_new_str(d + 1);
}
long frame_bytes(void (*f)(int)) {
    f(0);
    return static_cast<long>(g_addr[1] > g_addr[2] ? g_addr[1] - g_addr[2] : g_addr[2] - g_addr[1]);
}

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    const uint64_t n = quick ? 200000 : 2000000;
    const int rounds = quick ? 3 : 9;
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.metrics_interval_ms = 0;
    cfg.min_level = svkt::Level::Normal;  // the "filtered" case records Detail zones
    if (!svkt::init(cfg)) {
        std::fprintf(stderr, "init failed\n");
        return 1;
    }
    g_flow = svkt::new_flow_id();

    const Case cases[] = {
        {"A/A control: static zone vs itself (old)", old_static, old_static2},
        {"A/A control: static zone vs itself (new)", new_static, new_static2},
        {"static zone", old_static, new_static},
        {"static zone (new measured first)", new_static, old_static},
        {"zone + 2 num args (named / .args)", old_args2, new_args2},
        {"zone + 2 num args (ZONE_ARGS / .arg.arg)", old_args2_macro, new_args2_chain},
        {"runtime name + 2 num args", old_dyn_args2, new_dyn_args2},
        {"zone + 1 std::string arg", old_str_arg, new_str_arg},
        {"zone + flow + num + literal", old_flow_args, new_flow_args},
        {"instant", old_instant, new_instant},
        {"instant + 2 num args", old_instant_args, new_instant_args},
        {"filtered Detail zone + 1 arg", old_filtered, new_filtered},
    };
    std::printf("== ns per operation, single thread (%" PRIu64 " ops, median of %d rounds, old/new alternating) ==\n",
                n, rounds);
    std::printf("%-44s %9s %9s %8s\n", "case", "old", "new", "new-old");
    for (const Case& c : cases) {
        std::vector<double> o, w;
        for (int r = 0; r < rounds; ++r) {
            o.push_back(c.old_fn(n));
            w.push_back(c.new_fn(n));
        }
        const double mo = median(o), mw = median(w);
        std::printf("%-44s %9.1f %9.1f %+8.1f\n", c.name, mo, mw, mw - mo);
    }

    std::printf("\n== stack bytes per nesting level (one zone per level) ==\n");
    std::printf("%-44s %9s %9s\n", "case", "old", "new");
    std::printf("%-44s %9ld %9ld\n", "plain zone", frame_bytes(rec_old_plain), frame_bytes(rec_new_plain));
    std::printf("%-44s %9ld %9ld\n", "zone + 2 num args", frame_bytes(rec_old_args), frame_bytes(rec_new_args));
    std::printf("%-44s %9s %9ld\n", "zone + .arg.arg.flow_end (3 links)", "-", frame_bytes(rec_new_chain3));
    std::printf("%-44s %9ld %9ld\n", "zone + 1 std::string arg", frame_bytes(rec_old_str), frame_bytes(rec_new_str));

    const svkt::Stats st = svkt::stats();
    std::printf("\nevents written %" PRIu64 ", dropped (no chunk) %" PRIu64 "\n", st.events_written,
                st.events_dropped_no_chunk);
    g_sink = g_sink + st.events_written;
    svkt::shutdown();
    return 0;
}
