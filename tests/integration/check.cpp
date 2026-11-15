// svkt_integration_check: model-level assertions for the cross-component integration tests.
//
//   svkt_integration_check summary FILE...
//       Loads the files into one TraceModel and prints streams, alignment, counts and flow chains.
//   svkt_integration_check expect FILE... [--streams N] [--process NAME]... [--library PREFIX]...
//                                        [--min-zones N] [--same-domain] [--mutually-aligned] [--overlap-ms MS]
//                                        [--cross-flows N] [--causal-tolerance-us US]
//       Same as summary, then checks the given expectations; exit code 0 = all hold, 1 = a check failed.
//   svkt_integration_check save-request HOST:PORT [--format native|json] [--tag TAG] [--timeout S]
//       Connects with the reader's Connection, waits for the history to complete, sends a SaveRequest and waits
//       for the Response. Prints "saved: <path>" and exits 0 when the producer reports success.
//
// Loading several files into one model exercises the multi-stream merge (streams keyed by instance_id) and the
// file alignment rules (same clock domain as the consumer / as each other).
#include <svkt/reader/reader.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace R = svkt::reader;
namespace P = svkt::proto;

namespace {

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int g_failures = 0;
void check(bool ok, const char* fmt, const std::string& detail = {}) {
    std::printf("[%s] %s%s%s\n", ok ? "ok" : "FAIL", fmt, detail.empty() ? "" : ": ", detail.c_str());
    if (!ok) ++g_failures;
}

std::string fmt_ms(int64_t ns) {
    char b[64];
    std::snprintf(b, sizeof b, "%.3f ms", double(ns) / 1e6);
    return b;
}

struct FlowSummary {
    uint64_t chains = 0;           // distinct flow ids
    uint64_t complete = 0;         // begin and end present, every point bound to a zone
    uint64_t cross_stream = 0;     // complete chains whose points lie in >= 2 streams
    uint64_t causal_violations = 0;  // complete cross-stream chains whose zone begins go backwards in time
    int64_t worst_violation_ns = 0;
    int64_t max_back_ns = R::kTimeMin;  // largest backward step seen in any complete cross-stream chain (<0: none)
};

// Tolerance for causality checks on the shared timeline (--causal-tolerance-us). Producers on one host share the
// monotonic clock, but ticks (TSC) are mapped to it by linear interpolation between clock samples (10/s), which errs
// by up to about (rate change x sample spacing / 4) between samples. Windows (QPC) and native Linux (NTP slew
// <= 500 ppm) stay in the microseconds; WSL2 steps the TSC -> CLOCK_MONOTONIC rate by ~5 % (up to ~1 ms). The
// driver passes 1000 us on WSL kernels and keeps the default elsewhere.
int64_t g_causal_tolerance_ns = 200'000;

FlowSummary analyse_flows(const R::TraceModel& m) {
    FlowSummary fs;
    if (m.timeline_first() > m.timeline_last()) return fs;
    const std::vector<uint64_t> ids = m.flows_in_range(m.timeline_first(), m.timeline_last());
    fs.chains = ids.size();
    for (uint64_t id : ids) {
        const std::vector<R::ResolvedFlowPoint> chain = m.flow_chain(id);
        bool has_begin = false, has_end = false, all_bound = !chain.empty();
        std::set<uint32_t> streams;
        for (const auto& p : chain) {
            has_begin |= p.phase == uint8_t(P::FlowPhase::Begin);
            has_end |= p.phase == uint8_t(P::FlowPhase::End);
            all_bound &= p.bound;
            streams.insert(p.stream);
        }
        if (!(has_begin && has_end && all_bound)) continue;
        ++fs.complete;
        if (streams.size() < 2) continue;
        ++fs.cross_stream;
        // The chain is ordered begin -> steps -> end. Each zone must begin no earlier than the previous zone
        // began: the work item is handed over inside the earlier zone. Checks cross-process alignment.
        for (size_t i = 1; i < chain.size(); ++i) {
            const int64_t back = chain[i - 1].zone_begin_timeline - chain[i].zone_begin_timeline;
            fs.max_back_ns = std::max(fs.max_back_ns, back);
            if (back > g_causal_tolerance_ns) {
                ++fs.causal_violations;
                fs.worst_violation_ns = std::max(fs.worst_violation_ns, back);
                if (fs.causal_violations <= 5) {  // diagnostics: the offending chain
                    std::printf("causality violation in flow 0x%016llx (%s back):\n", static_cast<unsigned long long>(id),
                                fmt_ms(back).c_str());
                    for (const auto& p : chain) {
                        const R::Track& t = *m.tracks()[p.track];
                        std::printf("  phase %u  %-14s %-12s zone [%lld, %lld] ns on the timeline\n", p.phase,
                                    m.stream(p.stream).info.process_name.c_str(), t.name.c_str(),
                                    static_cast<long long>(p.zone_begin_timeline - m.timeline_first()),
                                    static_cast<long long>(p.zone_end_timeline - m.timeline_first()));
                    }
                }
                break;
            }
        }
    }
    return fs;
}

bool load(R::TraceModel& m, const std::vector<std::string>& files) {
    for (const std::string& f : files) {
        std::string err;
        if (!m.load_file(f, &err)) {
            std::printf("[FAIL] cannot load %s: %s\n", f.c_str(), err.c_str());
            return false;
        }
    }
    m.flush_pending();
    return true;
}

void print_summary(const R::TraceModel& m, const FlowSummary& fs) {
    std::printf("%zu stream(s), %llu zones, %llu events, timeline span %s\n", m.streams().size(),
                static_cast<unsigned long long>(m.total_zones()), static_cast<unsigned long long>(m.total_events()),
                fmt_ms(m.timeline_last() - m.timeline_first()).c_str());
    for (const auto& sp : m.streams()) {
        const R::Stream& s = *sp;
        std::printf("  stream %u: %-20s pid %-6u lib '%s' zones %llu events %llu tracks %zu dropped %llu malformed %llu"
                    " | align %s offset %lld ns%s | timeline [%s, %s]\n",
                    s.index, s.info.process_name.c_str(), s.info.pid, s.info.client_library.c_str(),
                    static_cast<unsigned long long>(s.zone_count()), static_cast<unsigned long long>(s.event_count()),
                    s.tracks().size(), static_cast<unsigned long long>(s.dropped_count()),
                    static_cast<unsigned long long>(s.malformed_count()), R::align_method_name(s.alignment.method),
                    static_cast<long long>(s.alignment.offset_ns), s.alignment.approximate ? " (approx)" : "",
                    fmt_ms(s.to_timeline(s.first_ns()) - m.timeline_first()).c_str(),
                    fmt_ms(s.to_timeline(s.last_ns()) - m.timeline_first()).c_str());
    }
    std::printf("flows: %llu chains, %llu complete, %llu complete across processes, %llu causality violations"
                " (worst %s; largest backward step %s, tolerance %s)\n",
                static_cast<unsigned long long>(fs.chains), static_cast<unsigned long long>(fs.complete),
                static_cast<unsigned long long>(fs.cross_stream), static_cast<unsigned long long>(fs.causal_violations),
                fmt_ms(fs.worst_violation_ns).c_str(),
                fs.max_back_ns == R::kTimeMin ? "n/a" : fmt_ms(fs.max_back_ns).c_str(), fmt_ms(g_causal_tolerance_ns).c_str());
}

int cmd_expect(int argc, char** argv, bool summary_only) {
    std::vector<std::string> files, processes, libraries;
    long long want_streams = -1, min_zones = 1, want_cross = -1;
    double overlap_ms = -1;
    bool same_domain = false, mutually_aligned = false;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--streams") want_streams = std::atoll(next());
        else if (a == "--process") processes.push_back(next());
        else if (a == "--library") libraries.push_back(next());
        else if (a == "--min-zones") min_zones = std::atoll(next());
        else if (a == "--same-domain") same_domain = true;
        else if (a == "--mutually-aligned") mutually_aligned = true;
        else if (a == "--overlap-ms") overlap_ms = std::atof(next());
        else if (a == "--cross-flows") want_cross = std::atoll(next());
        else if (a == "--causal-tolerance-us") g_causal_tolerance_ns = std::atoll(next()) * 1000;
        else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        } else files.push_back(a);
    }
    if (files.empty()) return 2;
    R::TraceModel m;
    if (!load(m, files)) return 1;
    const FlowSummary fs = analyse_flows(m);
    print_summary(m, fs);
    if (summary_only) return 0;

    for (const auto& sp : m.streams()) {
        check(sp->malformed_count() == 0, "no malformed messages", sp->info.process_name);
        check(sp->have_hello, "stream has a Hello", sp->info.process_name);
    }
    if (want_streams >= 0)
        check(static_cast<long long>(m.streams().size()) == want_streams, "stream count",
              std::to_string(m.streams().size()) + " (expected " + std::to_string(want_streams) + ")");
    for (const std::string& p : processes) {
        const R::Stream* found = nullptr;
        for (const auto& sp : m.streams())
            if (sp->info.process_name == p) found = sp.get();
        check(found != nullptr, "process present", p);
        if (found)
            check(static_cast<long long>(found->zone_count()) >= min_zones, "process has enough zones",
                  p + ": " + std::to_string(found->zone_count()) + " >= " + std::to_string(min_zones));
    }
    for (const std::string& l : libraries) {
        bool found = false;
        for (const auto& sp : m.streams()) found |= sp->info.client_library.rfind(l, 0) == 0;
        check(found, "client library present", l);
    }
    if (same_domain) {
        for (const auto& sp : m.streams())
            check(sp->alignment.method == P::AlignMethod::SameDomain && !sp->alignment.approximate,
                  "aligned by same clock domain",
                  sp->info.process_name + " (" + R::align_method_name(sp->alignment.method) + ", domain '" +
                      sp->info.clock_domain_id + "')");
    }
    if (mutually_aligned && !m.streams().empty()) {
        // Files saved earlier may legitimately fail the consumer check (PROTOCOL 2.3: realtime - monotonic must
        // agree within 50 ms, and a wall-clock step since the save breaks that); then the first stream falls back
        // to realtime alignment and the others must be aligned to it exactly (same clock domain among themselves).
        const R::Stream& s0 = *m.streams().front();
        size_t realtime = 0;
        for (const auto& sp : m.streams()) {
            realtime += sp->alignment.method == P::AlignMethod::Realtime;
            check(sp->alignment.offset_ns == s0.alignment.offset_ns &&
                      (sp->alignment.method == P::AlignMethod::SameDomain ||
                       (sp.get() == &s0 && sp->alignment.method == P::AlignMethod::Realtime)),
                  "aligned exactly to the other streams (same clock domain)",
                  sp->info.process_name + " (" + R::align_method_name(sp->alignment.method) + ", offset " +
                      std::to_string(sp->alignment.offset_ns) + " ns)");
        }
        if (realtime) std::printf("note: the files' realtime-monotonic offset no longer matches this host's "
                                  "(wall clock stepped since they were saved): realtime fallback for the anchor\n");
    }
    if (overlap_ms >= 0 && !m.streams().empty()) {
        int64_t lo = R::kTimeMin, hi = R::kTimeMax;
        for (const auto& sp : m.streams()) {
            if (sp->first_ns() > sp->last_ns()) continue;
            lo = std::max(lo, sp->to_timeline(sp->first_ns()));
            hi = std::min(hi, sp->to_timeline(sp->last_ns()));
        }
        const int64_t ov = hi - lo;
        check(double(ov) >= overlap_ms * 1e6, "streams overlap on the shared timeline",
              fmt_ms(ov) + " (need " + std::to_string(overlap_ms) + " ms)");
    }
    if (want_cross >= 0) {
        check(static_cast<long long>(fs.cross_stream) >= want_cross, "complete cross-process flow chains",
              std::to_string(fs.cross_stream) + " >= " + std::to_string(want_cross));
        check(fs.causal_violations == 0, "cross-process flow chains are causally ordered on the timeline",
              std::to_string(fs.causal_violations) + " violations, worst " + fmt_ms(fs.worst_violation_ns));
    }
    std::printf("%s (%d failed check(s))\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}

int cmd_save_request(int argc, char** argv) {
    std::string endpoint, tag = "integration";
    P::SaveFormat fmt = P::SaveFormat::Native;
    double timeout = 30;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--format" && i + 1 < argc) {
            std::string f = argv[++i];
            fmt = f == "json" ? P::SaveFormat::ChromeJson : P::SaveFormat::Native;
        } else if (a == "--tag" && i + 1 < argc) tag = argv[++i];
        else if (a == "--timeout" && i + 1 < argc) timeout = std::atof(argv[++i]);
        else endpoint = a;
    }
    R::ConnectionOptions co;
    if (endpoint.empty() || !R::parse_host_port(endpoint, co.host, co.port)) {
        std::fprintf(stderr, "bad endpoint '%s'\n", endpoint.c_str());
        return 2;
    }
    R::Connection c(co);
    c.start();
    const double deadline = now_s() + timeout;
    R::Batch b;
    bool sent = false;
    uint32_t req = 0;
    while (now_s() < deadline) {
        while (c.pop(b)) {  // keep draining so backpressure never stalls the producer
        }
        const R::ConnectionStatus st = c.status();
        if (st.state == R::ConnState::Failed || st.state == R::ConnState::Closed) {
            std::printf("[FAIL] connection ended: %s\n", st.error.c_str());
            return 1;
        }
        if (!sent && st.history_done) {
            if (!(st.hello.capabilities & P::caps::SaveRequest)) {
                std::printf("[FAIL] producer '%s' does not advertise SaveRequest\n", st.hello.process_name.c_str());
                return 1;
            }
            sent = c.save_request(fmt, tag, &req);
        }
        if (sent) {
            for (const R::ResponseInfo& r : c.take_responses()) {
                if (r.request_id != req) continue;
                c.stop(true);
                if (r.status == P::ResponseStatus::Ok) {
                    std::printf("saved: %s\n", r.message.c_str());
                    return 0;
                }
                std::printf("[FAIL] save refused/failed (status %d): %s\n", int(r.status), r.message.c_str());
                return 1;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("[FAIL] timed out (%s)\n", sent ? "no Response" : "history never completed");
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: svkt_integration_check summary FILE...\n"
                     "       svkt_integration_check expect FILE... [--streams N] [--process NAME]... [--library P]...\n"
                     "              [--min-zones N] [--same-domain] [--mutually-aligned] [--overlap-ms MS]\n"
                     "              [--cross-flows N] [--causal-tolerance-us US]\n"
                     "       svkt_integration_check save-request HOST:PORT [--format native|json] [--tag T]\n");
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "summary") return cmd_expect(argc - 2, argv + 2, true);
    if (cmd == "expect") return cmd_expect(argc - 2, argv + 2, false);
    if (cmd == "save-request") return cmd_save_request(argc - 2, argv + 2);
    std::fprintf(stderr, "unknown command %s\n", cmd.c_str());
    return 2;
}
