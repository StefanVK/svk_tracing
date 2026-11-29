// svkt_bench: overhead micro-benchmarks of the instrumentation library.
//
//   svkt_bench [--quick] [--threads N] [--json FILE] [--label NAME]
//
// --json FILE writes the numbers of the run as one JSON document, together with a description of the
// machine, the build and the clock, so that runs from different machines can be compared
// (bench/bench_report.py collects several runs and renders the tables). --label NAME names the machine
// in that document.
//
// 1. Single-thread cost per operation (static zone, zones with chained args / a runtime name, SVKT_ZONE_NAMED,
//    instants, plot, filtered zone).
// 2. Multi-thread throughput of static zones for 1..N threads.
// 3. Per-event latency distribution (p50 .. p99.99, max) of a static zone with W writer threads in
//    three situations: steady state (pool full -> background demotion running), plus a concurrent
//    save() loop, plus a "timing only" baseline that shows the OS scheduling noise floor.
#include <svkt/svkt.hpp>
#include <svkt/version.h>

#include "core.hpp"      // internal slow-path diagnostics
#include "platform.hpp"  // system_info()

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define BENCH_X86 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <cpuid.h>
#define BENCH_X86 1
#else
#define BENCH_X86 0
#endif

namespace {

using Clock = std::chrono::steady_clock;

volatile uint64_t g_sink = 0;

// Minimal JSON writer for --json: keys are literals of this file, string values are escaped.
class JsonOut {
public:
    void open(char bracket, const char* key = nullptr) {
        sep(key);
        out_ += bracket;
        first_ = true;
    }
    void close(char bracket) {
        out_ += bracket;
        first_ = false;
    }
    void num(const char* key, double v, int decimals = 3) {
        sep(key);
        if (!std::isfinite(v)) {
            out_ += "null";
            return;
        }
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.*f", decimals, v);
        out_ += buf;
    }
    void u64(const char* key, uint64_t v) {
        sep(key);
        out_ += std::to_string(v);
    }
    void flag(const char* key, bool v) {
        sep(key);
        out_ += v ? "true" : "false";
    }
    void str(const char* key, std::string_view v) {
        sep(key);
        out_ += '"';
        for (const char ch : v) {
            const auto c = static_cast<unsigned char>(ch);
            if (c == '"' || c == '\\') {
                out_ += '\\';
                out_ += ch;
            } else if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                out_ += buf;
            } else {
                out_ += ch;
            }
        }
        out_ += '"';
    }
    const std::string& text() const { return out_; }

private:
    void sep(const char* key) {
        if (!first_) out_ += ',';
        first_ = false;
        if (key) {
            out_ += '"';
            out_ += key;
            out_ += "\":";
        }
    }
    std::string out_;
    bool first_ = true;
};

JsonOut g_json;  // filled by every part of the run, written at the end when --json is given

std::string compiler_name() {
#if defined(__clang__)
    return std::string("Clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("GCC ") + __VERSION__;
#elif defined(_MSC_VER)
    char buf[48];
    std::snprintf(buf, sizeof buf, "MSVC %d.%02d.%05d", _MSC_VER / 100, _MSC_VER % 100, _MSC_FULL_VER % 100000);
    return buf;
#else
    return "unknown";
#endif
}

// Physical cores, to tell 8 threads on 8 cores from 8 threads on 4 cores with SMT; 0 if unknown.
// In a virtual machine this is the topology the hypervisor shows.
unsigned physical_cores() {
#if defined(_WIN32)
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) return 0;
    std::vector<char> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
                                          reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len))
        return 0;
    unsigned cores = 0;
    for (DWORD off = 0; off + sizeof(DWORD) * 2 <= len;) {
        const auto* e = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Size == 0) break;
        if (e->Relationship == RelationProcessorCore) ++cores;
        off += e->Size;
    }
    return cores;
#else
    // One distinct sibling list per core; all cores of the machine, also when a container or an affinity
    // mask allows this process fewer (CPU numbers can have gaps, so every number is tried).
    std::set<std::string> cores;
    for (unsigned cpu = 0; cpu < 1024; ++cpu) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", cpu);
        std::FILE* f = std::fopen(path, "r");
        if (!f) continue;
        char line[128] = {};
        if (std::fgets(line, sizeof line, f)) cores.insert(line);
        std::fclose(f);
    }
    return static_cast<unsigned>(cores.size());
#endif
}

// "none" on bare metal, else the hypervisor's CPUID vendor ("KVMKVMKVM", "Microsoft Hv", ...); empty if
// unknown (not x86). Windows with Hyper-V features on (WSL2, VBS) runs under the hypervisor itself.
std::string hypervisor() {
#if BENCH_X86
    unsigned r[4] = {};
#if defined(_MSC_VER)
    int regs[4] = {};
    __cpuid(regs, 1);
    if (!(static_cast<unsigned>(regs[2]) & (1u << 31))) return "none";
    __cpuid(regs, 0x40000000);
    for (int i = 0; i < 4; ++i) r[i] = static_cast<unsigned>(regs[i]);
#else
    __cpuid(1, r[0], r[1], r[2], r[3]);
    if (!(r[2] & (1u << 31))) return "none";
    __cpuid(0x40000000, r[0], r[1], r[2], r[3]);
#endif
    char v[13] = {};
    std::memcpy(v, &r[1], 4);
    std::memcpy(v + 4, &r[2], 4);
    std::memcpy(v + 8, &r[3], 4);
    std::string s;
    for (const char c : v)
        if (c > 0x20 && c < 0x7f) s += c;
        else if (c == ' ' && !s.empty()) s += c;
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s.empty() ? "unknown" : s;
#else
    return {};
#endif
}

// Linux cgroup v2 CPU limit of this process ("max 100000" = none): a container with a quota is paused
// by the kernel when it has used its share of a period, which shows as latency outliers.
std::string cgroup_cpu_max() {
#if defined(__linux__)
    if (std::FILE* f = std::fopen("/sys/fs/cgroup/cpu.max", "r")) {
        char line[64] = {};
        const bool ok = std::fgets(line, sizeof line, f) != nullptr;
        std::fclose(f);
        if (ok) {
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
            return s;
        }
    }
#endif
    return {};
}

// Size of the clock's steps in ns: the resolution of every duration in a trace and of the latency
// percentiles below. The AMD CPUs measured (Zen 2 to Zen 5) advance the TSC in steps of 10 ns, the Intel
// ones by one or two ticks, a fraction of a ns.
//
// Measured from the differences of timestamps taken a short, varying time apart: with coarse steps nearly
// all of them are multiples of the step, on a fine clock they spread over many values. What ruled out the
// simpler estimates (a greatest common divisor, the smallest frequent difference):
// - 5 to 15 % of the differences are off by one tick (Zen 2: 1, 35 and 107 ticks next to 36, 72, 108);
// - the step need not occur as a difference (a slower loop on the same CPU sees 72 and 108 ticks only);
// - the step need not be a whole number of ticks (a Zen 3 in a virtual machine: 30, 31, 61, 91, 92 ticks,
//   multiples of 30.5).
double timestamp_step_ns() {
    const unsigned samples = 200000;
    std::map<uint64_t, unsigned> diffs;
    volatile unsigned spin = 0;
    uint64_t prev = svkt::now_ticks();
    for (unsigned i = 0; i < samples; ++i) {
        for (unsigned k = 0; k < i % 13; ++k) spin = spin + 1;
        const uint64_t t = svkt::now_ticks();
        ++diffs[t - prev];
        prev = t;
    }
    // Mean distance of the differences from a multiple of `step` ticks, or -1 if fewer than 90 % of them
    // are within one tick of a multiple.
    const auto misfit = [&](double step) {
        unsigned fit = 0;
        double sum = 0;
        for (const auto& [d, n] : diffs) {
            const double x = static_cast<double>(d);
            const double r = std::fabs(x - std::round(x / step) * step);
            if (r <= 1.0) {
                fit += n;
                sum += r * n;
            }
        }
        return fit >= samples / 10 * 9 ? sum / fit : -1.0;
    };
    // Steps in tenths of a tick, downwards from just above the smallest frequent difference: the best one
    // of the first range that fits (below it every divisor of the step fits too). Below 4 ticks every
    // number is "a multiple, give or take one": one tick.
    uint64_t limit = 0;
    for (const auto& [d, n] : diffs) {
        if (d >= 2 && n >= samples / 50) {
            limit = std::min<uint64_t>(d, 65536);
            break;
        }
    }
    double best = 1.0;
    double best_misfit = -1.0;
    for (uint64_t tenths = (limit + 1) * 10; tenths >= 40; --tenths) {
        const double step = static_cast<double>(tenths) / 10.0;
        const double m = misfit(step);
        if (m < 0) {
            if (best_misfit >= 0) break;  // left the first range of steps that fit
            continue;
        }
        if (best_misfit < 0 || m < best_misfit) {
            best = step;
            best_misfit = m;
        }
    }
    return best * svkt::ns_per_tick();
}

void describe_run(const char* label, bool quick, uint64_t pool_chunks) {
    g_json.u64("schema", 1);
    g_json.str("tool", "svkt_bench");
    g_json.str("svkt_version", SVKT_VERSION_STRING);
    g_json.str("label", label);
    g_json.flag("quick", quick);
    char when[32] = "";
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    std::strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &tm);
    g_json.str("time_utc", when);

    g_json.open('{', "machine");
    for (const auto& [key, value] : svkt::detail::os::system_info()) {
        const bool number = !value.empty() && value.find_first_not_of("0123456789") == std::string::npos;
        if (number) g_json.u64(key.c_str(), std::strtoull(value.c_str(), nullptr, 10));
        else g_json.str(key.c_str(), value);
    }
    if (const unsigned cores = physical_cores()) g_json.u64("physical_cores", cores);
    if (const std::string hv = hypervisor(); !hv.empty()) g_json.str("hypervisor", hv);
    if (const std::string quota = cgroup_cpu_max(); !quota.empty()) g_json.str("cgroup_cpu_max", quota);
    g_json.close('}');

    g_json.open('{', "build");
    g_json.str("compiler", compiler_name());
#if defined(NDEBUG)
    g_json.flag("ndebug", true);
#else
    g_json.flag("ndebug", false);
#endif
    g_json.close('}');

    g_json.open('{', "clock");
    g_json.str("source", svkt::ns_per_tick() == 1.0 ? "monotonic" : "tsc");
    g_json.num("ns_per_tick", svkt::ns_per_tick(), 9);
    const double step = timestamp_step_ns();
    g_json.num("step_ns", step);
    g_json.close('}');
    std::printf("timestamp step: %.3f ns\n", step);

    g_json.open('{', "pool");
    g_json.u64("chunks", pool_chunks);
    g_json.num("mib", static_cast<double>(pool_chunks) * 32.0 / 1024.0, 0);
    g_json.close('}');
}

double ns_since(Clock::time_point t0, uint64_t n) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / static_cast<double>(n);
}

template <class Fn>
double measure(uint64_t n, Fn&& fn) {
    // warm up
    for (uint64_t i = 0; i < n / 10; ++i) fn(i);
    auto t0 = Clock::now();
    for (uint64_t i = 0; i < n; ++i) fn(i);
    return ns_since(t0, n);
}

void single_thread(uint64_t n) {
    std::printf("\n== Single-thread cost per operation (%" PRIu64 " ops each) ==\n", n);
    const std::string dyn = "dynamic zone name";
    const std::string path = "/data/cam0/frame_000123.png";
    double base = measure(n, [](uint64_t i) { g_sink = g_sink + i; });
    double zs = measure(n, [](uint64_t) { SVKT_ZONE("bench_static"); });
    double zc = measure(n, [](uint64_t i) { SVKT_ZONE("bench_chain").args("frame", i, "gain", 1.5); });
    double zstr = measure(n, [&](uint64_t) { SVKT_ZONE("bench_string").arg("path", path); });
    double zd =
        measure(n, [&](uint64_t i) { SVKT_ZONE("").name(std::string_view(dyn)).args("frame", i, "gain", 1.5); });
    double zn = measure(n, [](uint64_t i) {
        SVKT_ZONE_NAMED(z, "bench_named");
        z.arg("frame", i).arg("gain", 1.5);
    });
    double zn0 = measure(n, [](uint64_t) { SVKT_ZONE_NAMED(z, "bench_named0"); });
    double zd0 = measure(n, [&](uint64_t) { SVKT_ZONE("").name(std::string_view(dyn)); });
    double in = measure(n, [](uint64_t) { SVKT_INSTANT("bench_instant"); });
    double in2 = measure(n, [](uint64_t i) { SVKT_INSTANT("bench_instant_args").args("frame", i, "gain", 1.5); });
    double pl = measure(n, [](uint64_t i) { SVKT_PLOT("bench_plot", static_cast<double>(i)); });
    double ts = measure(n, [](uint64_t) { g_sink = g_sink + svkt::now_ticks(); });
    svkt::set_min_level(svkt::Level::Important);
    double filt = measure(n, [](uint64_t) { SVKT_ZONE("bench_filtered"); });
    svkt::set_min_level(svkt::Level::Detail);
    // key: the name in the --json document (bench_report.py and committed result files use it: keep it stable)
    const struct {
        const char* key;
        const char* label;
        double ns;
    } rows[] = {
        {"empty_loop", "empty loop", base},
        {"now_ticks", "now_ticks()", ts},
        {"static_zone", "static zone (SVKT_ZONE) enter+exit", zs},
        {"zone_2_args", "zone + 2 numeric args (chain)", zc},
        {"zone_string_arg", "zone + 1 std::string arg", zstr},
        {"zone_named", "SVKT_ZONE_NAMED (256-byte buffer), no args", zn0},
        {"zone_named_2_args", "SVKT_ZONE_NAMED + 2 args (in place)", zn},
        {"zone_runtime_name", "runtime-named zone (.name), no args", zd0},
        {"zone_runtime_name_2_args", "runtime-named zone + 2 args (chain)", zd},
        {"instant", "instant", in},
        {"instant_2_args", "instant + 2 numeric args", in2},
        {"plot", "plot", pl},
        {"zone_filtered", "zone filtered by min_level", filt},
    };
    g_json.open('{', "single_thread");
    g_json.u64("ops", n);
    g_json.open('{', "ns");
    for (const auto& r : rows) {
        std::printf("  %-44s %8.2f ns\n", r.label, r.ns);
        g_json.num(r.key, r.ns);
    }
    g_json.close('}');
    g_json.close('}');
}

void throughput(unsigned max_threads, double seconds) {
    std::printf("\n== Multi-thread throughput: static zones, %.1f s per run ==\n", seconds);
    std::printf("  %7s %14s %16s %10s %14s %14s %10s\n", "threads", "Mzones/s total", "Mzones/s/thread", "dropped",
                "self-recycled", "chunks dropped", "max sw us");
    g_json.open('[', "throughput");
    for (unsigned n = 1; n <= max_threads; n = n < 2 ? n + 1 : n * 2) {
        std::atomic<bool> stop{false};
        std::atomic<unsigned> ready{0};
        std::vector<uint64_t> counts(n * 16, 0);
        std::vector<std::thread> ts;
        const auto before = svkt::stats();
        svkt::detail::reset_slow_path_stats();
        const auto sp0 = svkt::detail::slow_path_stats();
        for (unsigned t = 0; t < n; ++t) {
            ts.emplace_back([&, t] {
                svkt::register_thread("bench-tp");
                ready.fetch_add(1);
                uint64_t c = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    for (int k = 0; k < 256; ++k) {
                        SVKT_ZONE("bench_tp");
                    }
                    c += 256;
                }
                counts[t * 16] = c;
            });
        }
        while (ready.load() < n) std::this_thread::yield();
        auto t0 = Clock::now();
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        stop.store(true);
        for (auto& t : ts) t.join();
        double dt = std::chrono::duration<double>(Clock::now() - t0).count();
        uint64_t total = 0;
        for (unsigned t = 0; t < n; ++t) total += counts[t * 16];
        const auto after = svkt::stats();
        const auto sp1 = svkt::detail::slow_path_stats();
        std::printf("  %7u %14.1f %16.1f %10" PRIu64 " %14" PRIu64 " %14" PRIu64 " %10.1f\n", n,
                    static_cast<double>(total) / dt / 1e6, static_cast<double>(total) / dt / 1e6 / n,
                    after.events_dropped_no_chunk - before.events_dropped_no_chunk,
                    sp1.self_recycles - sp0.self_recycles, sp1.chunks_dropped - sp0.chunks_dropped,
                    sp1.max_switch_ns / 1000.0);
        g_json.open('{');
        g_json.u64("threads", n);
        g_json.num("mzones_per_s", static_cast<double>(total) / dt / 1e6);
        g_json.u64("dropped", after.events_dropped_no_chunk - before.events_dropped_no_chunk);
        g_json.u64("self_recycled", sp1.self_recycles - sp0.self_recycles);
        g_json.u64("chunks_dropped", sp1.chunks_dropped - sp0.chunks_dropped);
        g_json.num("max_switch_us", sp1.max_switch_ns / 1000.0, 1);
        g_json.close('}');
    }
    g_json.close(']');
}

struct LatencyResult {
    std::vector<uint32_t> samples;  // ns
};

void print_percentiles(const char* label, std::vector<uint32_t>& v, double extra_info_demoted, uint64_t saves) {
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) -> uint32_t {
        if (v.empty()) return 0;
        size_t i = static_cast<size_t>(p / 100.0 * static_cast<double>(v.size() - 1));
        return v[i];
    };
    size_t over100us = static_cast<size_t>(v.end() - std::upper_bound(v.begin(), v.end(), 100000u));
    size_t over1ms = static_cast<size_t>(v.end() - std::upper_bound(v.begin(), v.end(), 1000000u));
    std::printf("  %-34s n=%9zu p50=%5u p90=%5u p99=%6u p99.9=%7u p99.99=%8u max=%9u ns  >100us=%zu >1ms=%zu", label,
                v.size(), pct(50), pct(90), pct(99), pct(99.9), pct(99.99), v.empty() ? 0u : v.back(), over100us,
                over1ms);
    if (extra_info_demoted >= 0) std::printf("  demoted=%.0f", extra_info_demoted);
    if (saves) std::printf("  saves=%" PRIu64, saves);
    std::printf("\n");
    // into the object that latency_run() opened
    g_json.u64("n", v.size());
    g_json.u64("p50", pct(50));
    g_json.u64("p90", pct(90));
    g_json.u64("p99", pct(99));
    g_json.u64("p99_9", pct(99.9));
    g_json.u64("p99_99", pct(99.99));
    g_json.u64("max", v.empty() ? 0 : v.back());
    g_json.u64("over_100us", over100us);
    g_json.u64("over_1ms", over1ms);
    if (extra_info_demoted >= 0) g_json.num("demoted", extra_info_demoted, 0);
    g_json.u64("saves", saves);
}

// mode 0: zone measured; mode 1: timing only (noise floor). key: the run's name in the --json document.
void latency_run(const char* key, const char* label, unsigned writers, uint64_t per_thread, int mode,
                 bool concurrent_save) {
    const double npt = svkt::ns_per_tick();
    std::vector<std::vector<uint32_t>> res(writers);
    for (auto& r : res) r.resize(per_thread);
    std::atomic<bool> go{false}, done{false};
    std::atomic<unsigned> ready{0}, finished{0};
    std::atomic<uint64_t> saves{0};
    const auto before = svkt::stats();
    svkt::detail::reset_slow_path_stats();
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < writers; ++t) {
        ts.emplace_back([&, t] {
            svkt::register_thread("bench-lat");
            uint32_t* out = res[t].data();
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            for (uint64_t i = 0; i < per_thread; ++i) {
                const uint64_t a = svkt::now_ticks();
                if (mode == 0) {
                    SVKT_ZONE("bench_lat");
                }
                const uint64_t b = svkt::now_ticks();
                double ns = static_cast<double>(b - a) * npt;
                out[i] = ns > 4e9 ? 4000000000u : static_cast<uint32_t>(ns);
            }
            finished.fetch_add(1);
        });
    }
    std::thread saver;
    if (concurrent_save) {
        saver = std::thread([&] {
            const std::string p = (std::filesystem::temp_directory_path() / "svkt_bench_save.svkt").string();
            while (!go.load()) std::this_thread::yield();
            while (!done.load()) {
                svkt::save(p.c_str());
                saves.fetch_add(1);
            }
            std::error_code ec;
            std::filesystem::remove(p, ec);
        });
    }
    while (ready.load() < writers) std::this_thread::yield();
    go.store(true);
    while (finished.load() < writers) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    done.store(true);
    for (auto& t : ts) t.join();
    if (saver.joinable()) saver.join();
    const auto after = svkt::stats();
    std::vector<uint32_t> all;
    all.reserve(per_thread * writers);
    for (auto& r : res) all.insert(all.end(), r.begin(), r.end());
    g_json.open('{');
    g_json.str("name", key);
    print_percentiles(label, all, static_cast<double>(after.events_demoted - before.events_demoted), saves.load());
    const auto sp = svkt::detail::slow_path_stats();
    if (mode == 0) {
        std::printf("  %-34s chunk switches=%" PRIu64 " (self-recycled %" PRIu64 ", >100us %" PRIu64
                    ") max switch=%.1f us, chunks dropped (overload) total=%" PRIu64 "\n",
                    "", sp.switches, sp.self_recycles, sp.over_100us, sp.max_switch_ns / 1000.0, sp.chunks_dropped);
        g_json.u64("switches", sp.switches);
        g_json.u64("self_recycled", sp.self_recycles);
        g_json.u64("switches_over_100us", sp.over_100us);
        g_json.num("max_switch_us", sp.max_switch_ns / 1000.0, 1);
        g_json.u64("chunks_dropped", sp.chunks_dropped);
    }
    g_json.close('}');
}

bool write_file(const char* path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    f.close();
    return !f.fail();
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    unsigned max_threads = std::max(1u, std::thread::hardware_concurrency());
    const char* json_path = nullptr;
    const char* label = "";
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--quick")) quick = true;
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc)
            max_threads = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--json") && i + 1 < argc) json_path = argv[++i];
        else if (!std::strcmp(argv[i], "--label") && i + 1 < argc) label = argv[++i];
        else {
            std::fprintf(stderr, "usage: svkt_bench [--quick] [--threads N] [--json FILE] [--label NAME]\n");
            return 2;
        }
    }
    svkt::Config cfg;
    cfg.enable_server = false;
    cfg.enable_discovery = false;
    cfg.process_name = "svkt_bench";
    if (!svkt::init(cfg)) {
        std::fprintf(stderr, "svkt::init failed\n");
        return 1;
    }
    svkt::register_thread("bench-main");
    const svkt::Stats s0 = svkt::stats();
    std::printf("svkt_bench: ns_per_tick=%.6f (%s), pool chunks=%" PRIu64 " (%.0f MiB), hw threads=%u\n",
                svkt::ns_per_tick(), svkt::ns_per_tick() == 1.0 ? "monotonic clock" : "TSC", s0.chunks_total,
                static_cast<double>(s0.chunks_total) * 32.0 / 1024.0, std::thread::hardware_concurrency());
    g_json.open('{');
    describe_run(label, quick, s0.chunks_total);

    single_thread(quick ? 2000000 : 20000000);
    throughput(max_threads, quick ? 0.5 : 1.0);

    const unsigned writers = std::min(4u, std::max(1u, std::thread::hardware_concurrency() / 2));
    const uint64_t per_thread = quick ? 1000000 : 5000000;
    g_json.open('{', "latency");
    g_json.u64("writers", writers);
    g_json.u64("events_per_writer", per_thread);
    g_json.open('[', "runs");
    // make sure the pool is full so that every following run demotes continuously
    latency_run("fill_pool", "fill pool (zone)", writers, per_thread, 0, false);
    std::printf("\n== Per-event latency of a static zone (%u writer threads, %" PRIu64 " events each) ==\n", writers,
                per_thread);
    latency_run("timing_only", "timing only (noise floor)", writers, per_thread, 1, false);
    latency_run("zone_demotion", "zone, background demotion", writers, per_thread, 0, false);
    latency_run("zone_demotion_save", "zone, demotion + concurrent save", writers, per_thread, 0, true);
    latency_run("timing_only_save", "timing only + concurrent save", writers, per_thread, 1, true);
    g_json.close(']');
    g_json.close('}');

    const svkt::Stats s = svkt::stats();
    std::printf("\nstats: written=%" PRIu64 " demoted=%" PRIu64 " discarded=%" PRIu64 " dropped_no_chunk=%" PRIu64
                " dropped_reentrant=%" PRIu64 " chunks_free=%" PRIu64 "/%" PRIu64 "\n",
                s.events_written, s.events_demoted, s.events_discarded, s.events_dropped_no_chunk,
                s.events_dropped_reentrant, s.chunks_free, s.chunks_total);
    g_json.open('{', "stats");
    g_json.u64("events_written", s.events_written);
    g_json.u64("events_demoted", s.events_demoted);
    g_json.u64("events_discarded", s.events_discarded);
    g_json.u64("events_dropped_no_chunk", s.events_dropped_no_chunk);
    g_json.u64("events_dropped_reentrant", s.events_dropped_reentrant);
    g_json.close('}');
    g_json.close('}');
    svkt::shutdown();
    if (json_path) {
        if (!write_file(json_path, g_json.text() + "\n")) {
            std::fprintf(stderr, "svkt_bench: cannot write %s\n", json_path);
            return 1;
        }
        std::printf("results written to %s\n", json_path);
    }
    return 0;
}
