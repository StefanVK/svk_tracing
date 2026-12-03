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
//   svkt_integration_check auth HOST:PORT [--auth-user U] [--auth-password P] [--auth-token T] [--auth-key FILE]
//                                        [--auth-method password|token|key] [--expect accepted|refused|...]
//                                        [--expect-used M] [--expect-tried M,M] [--expect-offered M,M]
//                                        [--until goodbye|history] [--process NAME] [--min-zones N] [--timeout S]
//       Connects with the reader's Connection and these credentials (PROTOCOL 3.3; never the default key) into a
//       TraceModel and checks how the authentication ended (ConnectionStatus::auth). accepted: streams until the
//       producer's Goodbye (or, --until history, until the history is complete) and checks the capture: Hello,
//       history, zones, no malformed messages. Any other outcome: no Hello and no data. Exit 0 = all checks hold.
//       Secrets on the command line are for tests only.
//
// Loading several files into one model exercises the multi-stream merge (streams keyed by instance_id) and the
// file alignment rules (same clock domain as the consumer / as each other).
#include <svkt/reader/reader.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace R = svkt::reader;
namespace P = svkt::proto;

namespace {

double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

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
    uint64_t chains = 0;             // distinct flow ids
    uint64_t complete = 0;           // begin and end present, every point bound to a zone
    uint64_t cross_stream = 0;       // complete chains whose points lie in >= 2 streams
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
                    std::printf("causality violation in flow 0x%016llx (%s back):\n",
                                static_cast<unsigned long long>(id), fmt_ms(back).c_str());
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
    // An empty model (a refused authentication) has no time range: its first / last are the sentinels.
    const bool has_range = m.timeline_last() >= m.timeline_first();
    std::printf("%zu stream(s), %llu zones, %llu events, timeline span %s\n", m.streams().size(),
                static_cast<unsigned long long>(m.total_zones()), static_cast<unsigned long long>(m.total_events()),
                has_range ? fmt_ms(m.timeline_last() - m.timeline_first()).c_str() : "-");
    for (const auto& sp : m.streams()) {
        const R::Stream& s = *sp;
        std::printf(
            "  stream %u: %-20s pid %-6u lib '%s' zones %llu events %llu tracks %zu dropped %llu malformed %llu"
            " | align %s offset %lld ns%s | timeline [%s, %s]\n",
            s.index, s.info.process_name.c_str(), s.info.pid, s.info.client_library.c_str(),
            static_cast<unsigned long long>(s.zone_count()), static_cast<unsigned long long>(s.event_count()),
            s.tracks().size(), static_cast<unsigned long long>(s.dropped_count()),
            static_cast<unsigned long long>(s.malformed_count()), R::align_method_name(s.alignment.method),
            static_cast<long long>(s.alignment.offset_ns), s.alignment.approximate ? " (approx)" : "",
            fmt_ms(s.to_timeline(s.first_ns()) - m.timeline_first()).c_str(),
            fmt_ms(s.to_timeline(s.last_ns()) - m.timeline_first()).c_str());
    }
    std::printf(
        "flows: %llu chains, %llu complete, %llu complete across processes, %llu causality violations"
        " (worst %s; largest backward step %s, tolerance %s)\n",
        static_cast<unsigned long long>(fs.chains), static_cast<unsigned long long>(fs.complete),
        static_cast<unsigned long long>(fs.cross_stream), static_cast<unsigned long long>(fs.causal_violations),
        fmt_ms(fs.worst_violation_ns).c_str(), fs.max_back_ns == R::kTimeMin ? "n/a" : fmt_ms(fs.max_back_ns).c_str(),
        fmt_ms(g_causal_tolerance_ns).c_str());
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
        if (realtime)
            std::printf(
                "note: the files' realtime-monotonic offset no longer matches this host's "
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

const char* outcome_name(R::AuthOutcome o) {
    switch (o) {
        case R::AuthOutcome::None: return "none";
        case R::AuthOutcome::Sent: return "sent";
        case R::AuthOutcome::Accepted: return "accepted";
        case R::AuthOutcome::NoCredentials: return "nocredentials";
        case R::AuthOutcome::Refused: return "refused";
        case R::AuthOutcome::Unavailable: return "unavailable";
    }
    return "?";
}

// "password" / "token" / "key" -> AuthMethod id, 0 for anything else.
uint8_t method_id(const std::string& s) {
    if (s == "password") return uint8_t(P::AuthMethod::Password);
    if (s == "token") return uint8_t(P::AuthMethod::Token);
    if (s == "key") return uint8_t(P::AuthMethod::Ed25519);
    return 0;
}

// "key,password" -> bit set (bit m = method id m). False for an unknown name.
bool method_bits(const std::string& list, uint32_t& bits) {
    bits = 0;
    size_t i = 0;
    while (i <= list.size()) {
        const size_t comma = std::min(list.find(',', i), list.size());
        const uint8_t m = method_id(list.substr(i, comma - i));
        if (!m) return false;
        bits |= 1u << m;
        i = comma + 1;
    }
    return true;
}

std::string bits_text(uint32_t bits) { return bits ? R::auth_methods_text(bits) : std::string("(none)"); }

int cmd_auth(int argc, char** argv) {
    std::string endpoint, expect = "accepted", until = "goodbye", process, used_name;
    std::string tried_list, offered_list;
    long long min_zones = 1;
    double timeout = 60;
    R::ConnectionOptions co;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--auth-user") co.auth.username = next();
        else if (a == "--auth-password") co.auth.password = next();
        else if (a == "--auth-token") co.auth.token = next();
        else if (a == "--auth-key") co.auth.key_file = next();
        else if (a == "--auth-method") {
            const std::string m = next();
            co.auth.method = method_id(m);
            if (!co.auth.method) {
                std::fprintf(stderr, "unknown method %s\n", m.c_str());
                return 2;
            }
        } else if (a == "--expect") expect = next();
        else if (a == "--expect-used") used_name = next();
        else if (a == "--expect-tried") tried_list = next();
        else if (a == "--expect-offered") offered_list = next();
        else if (a == "--until") until = next();
        else if (a == "--process") process = next();
        else if (a == "--min-zones") min_zones = std::atoll(next().c_str());
        else if (a == "--timeout") timeout = std::atof(next().c_str());
        else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        } else endpoint = a;
    }
    uint32_t want_tried = 0, want_offered = 0;
    const uint8_t want_used = used_name.empty() ? 0 : method_id(used_name);
    if (endpoint.empty() || !R::parse_host_port(endpoint, co.host, co.port)) {
        std::fprintf(stderr, "bad endpoint '%s'\n", endpoint.c_str());
        return 2;
    }
    if ((!used_name.empty() && !want_used) || (!tried_list.empty() && !method_bits(tried_list, want_tried)) ||
        (!offered_list.empty() && !method_bits(offered_list, want_offered)) ||
        (until != "goodbye" && until != "history")) {
        std::fprintf(stderr, "bad --expect-used / --expect-tried / --expect-offered / --until value\n");
        return 2;
    }
    const bool accepted = expect == "accepted";

    auto conn = std::make_shared<R::Connection>(co);
    R::TraceModel m;
    m.add_connection(conn);
    if (!conn->start()) {
        std::printf("[FAIL] connection did not start\n");
        return 1;
    }
    const double t0 = now_s(), deadline = t0 + timeout;
    bool timed_out = true;
    auto print_log = [&] {  // the model's ingest() collects the connection's log lines
        for (const std::string& l : m.take_log()) std::printf("  log: %s\n", l.c_str());
    };
    while (now_s() < deadline) {
        m.ingest();
        print_log();
        if (conn->finished()) {  // network thread ended (Goodbye, close or failure) and every batch was ingested
            timed_out = false;
            break;
        }
        const R::ConnectionStatus st = conn->status();
        if (accepted && until == "history" && st.history_done && !m.streams().empty() &&
            m.streams().front()->history_complete) {
            timed_out = false;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const R::ConnectionStatus st = conn->status();
    conn->stop(true);
    m.ingest();
    print_log();
    m.flush_pending();
    std::printf(
        "%s: state %s after %.2f s, auth %s (offered %s, used %s, tried %s%s%s), hello %d, history %d, goodbye "
        "%d%s%s\n",
        endpoint.c_str(), R::conn_state_name(st.state), now_s() - t0, outcome_name(st.auth.outcome),
        bits_text(st.auth.offered).c_str(), st.auth.used ? R::auth_method_name(st.auth.used) : "(none)",
        bits_text(st.auth.tried).c_str(), st.auth.automatic ? ", automatic" : "",
        st.auth.cleartext_blocked ? ", cleartext blocked" : "", st.have_hello ? 1 : 0, st.history_done ? 1 : 0,
        st.goodbye ? 1 : 0, st.error.empty() ? "" : ", error: ", st.error.c_str());
    const FlowSummary fs = analyse_flows(m);
    print_summary(m, fs);

    check(!timed_out, "connection reached the expected end in time", until + ", " + std::to_string(timeout) + " s");
    check(std::string(outcome_name(st.auth.outcome)) == expect, "authentication outcome",
          std::string(outcome_name(st.auth.outcome)) + " (expected " + expect + ")");
    check(!st.auth.automatic, "no automatic (default) key was used");
    if (want_used)
        check(
            st.auth.used == want_used, "method of the last response",
            std::string(st.auth.used ? R::auth_method_name(st.auth.used) : "(none)") + " (expected " + used_name + ")");
    if (!tried_list.empty())
        check(st.auth.tried == want_tried, "methods tried",
              bits_text(st.auth.tried) + " (expected " + bits_text(want_tried) + ")");
    if (!offered_list.empty())
        check(st.auth.offered == want_offered, "methods offered by the producer",
              bits_text(st.auth.offered) + " (expected " + bits_text(want_offered) + ")");
    if (accepted) {
        check(st.have_hello, "Hello received");
        check(st.history_done, "history complete");
        if (until == "goodbye") {
            check(st.goodbye, "producer said Goodbye (complete capture)");
            check(st.state == R::ConnState::Closed, "connection closed normally", R::conn_state_name(st.state));
        }
        check(m.streams().size() == 1, "stream count", std::to_string(m.streams().size()) + " (expected 1)");
        for (const auto& sp : m.streams()) {
            const R::Stream& s = *sp;
            check(s.have_hello && s.history_complete, "stream has Hello and complete history", s.info.process_name);
            check(s.malformed_count() == 0, "no malformed messages", s.info.process_name);
            check(process.empty() || s.info.process_name == process, "process name",
                  s.info.process_name + " (expected " + process + ")");
            check(static_cast<long long>(s.zone_count()) >= min_zones, "stream has enough zones",
                  std::to_string(s.zone_count()) + " >= " + std::to_string(min_zones));
        }
    } else {
        // Refused / no credentials / unavailable: nothing of the trace may have arrived.
        check(!st.have_hello, "no Hello");
        check(st.state == R::ConnState::Failed, "connection failed", R::conn_state_name(st.state));
        check(m.total_zones() == 0 && m.total_events() == 0, "no trace data",
              std::to_string(m.total_zones()) + " zones, " + std::to_string(m.total_events()) + " events");
        bool any_hello = false;
        for (const auto& sp : m.streams()) any_hello |= sp->have_hello;
        check(!any_hello, "no stream with a Hello in the model");
        if (expect == "refused")
            check(st.error.find("authentication failed") != std::string::npos, "error names the refusal", st.error);
    }
    std::printf("%s (%d failed check(s))\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(
            stderr,
            "usage: svkt_integration_check summary FILE...\n"
            "       svkt_integration_check expect FILE... [--streams N] [--process NAME]... [--library P]...\n"
            "              [--min-zones N] [--same-domain] [--mutually-aligned] [--overlap-ms MS]\n"
            "              [--cross-flows N] [--causal-tolerance-us US]\n"
            "       svkt_integration_check save-request HOST:PORT [--format native|json] [--tag T]\n"
            "       svkt_integration_check auth HOST:PORT [--auth-user U] [--auth-password P] [--auth-token T]\n"
            "              [--auth-key FILE] [--auth-method M] [--expect OUTCOME] [--expect-used M]\n"
            "              [--expect-tried M,M] [--expect-offered M,M] [--until goodbye|history]\n"
            "              [--process NAME] [--min-zones N] [--timeout S]\n");
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "summary") return cmd_expect(argc - 2, argv + 2, true);
    if (cmd == "expect") return cmd_expect(argc - 2, argv + 2, false);
    if (cmd == "save-request") return cmd_save_request(argc - 2, argv + 2);
    if (cmd == "auth") return cmd_auth(argc - 2, argv + 2);
    std::fprintf(stderr, "unknown command %s\n", cmd.c_str());
    return 2;
}
