// svkt - command line tool (DESIGN section 3).
//
//   svkt discover [--seconds N] [--no-multicast] [--registry-dir DIR] [--ssh [USER@]HOST]...
//   svkt capture ENDPOINT... -o out.svkt [--seconds N] [--queue-mb M] [--auth-* ...]
//       ENDPOINT: HOST[:PORT], or through an ssh tunnel ssh://[USER@]HOST[:PORT]
//   svkt convert in.svkt -o out.json|out.svkt
//   svkt info in.svkt [--tracks] [--bench] [--budget-mb M] [--severity warning|error [--limit N]]
//   svkt gen -o big.svkt [--zones N] [--streams S] [--threads T] [--fibers F] [--seed X] [--same-domain]
//   svkt --version
#include "capture_drain.hpp"
#include "gen.hpp"

#include <svkt/reader/connection.hpp>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>
#include <svkt/reader/ssh.hpp>
#include <svkt/reader/wall_clock.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

// The library's version header (include/svkt), not on this target's include path (it links svkt::reader only).
#include "../../include/svkt/version.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>  // _isatty
#else
#include <signal.h>  // sigaction
#include <unistd.h>  // isatty
#endif

using namespace svkt::reader;
namespace P = svkt::proto;

namespace {

// Stop requests: Ctrl+C, SIGTERM, SIGHUP (POSIX), Ctrl+Break and closing the console window (Windows). The first ends
// a capture in order (the queued data, the StreamAlignment records, the file closed), a second skips writing what is
// still queued, after that a signal has its default effect (ends the process), in case the orderly path hangs.
// A lock-free atomic may be used in a signal handler (and on Windows the handler runs on another thread).
std::atomic<int> g_interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free);
extern "C" void on_stop_signal(int sig) {
    const int n = g_interrupted.fetch_add(1) + 1;
    // The Windows CRT resets a handler before it calls it (glibc keeps it): set again, or to the default.
    std::signal(sig, n >= 2 ? SIG_DFL : on_stop_signal);
}

#ifdef _WIN32
std::atomic<bool> g_capture_done{false};
// Closing the console window, logoff, shutdown: Windows ends the process when this returns, or about 5 s after the
// event at the latest. Wait for the capture's orderly end meanwhile: about 3 s with the queued data, then without.
// Ctrl+C and Ctrl+Break go on to the CRT's handler (SIGINT, SIGBREAK).
BOOL WINAPI on_console_close(DWORD type) {
    if (type != CTRL_CLOSE_EVENT && type != CTRL_LOGOFF_EVENT && type != CTRL_SHUTDOWN_EVENT) return FALSE;
    if (g_interrupted.load() < 1) g_interrupted.store(1);
    for (int i = 0; i < 450 && !g_capture_done.load(); ++i) {
        if (i == 300 && g_interrupted.load() < 2) g_interrupted.store(2);
        Sleep(10);
    }
    return TRUE;
}
#endif

void install_stop_handlers() {
#ifdef _WIN32
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
    std::signal(SIGBREAK, on_stop_signal);
    SetConsoleCtrlHandler(on_console_close, TRUE);
#else
    // A signal this process was started with ignored (nohup, a background job of a script) stays ignored.
    for (int s : {SIGINT, SIGTERM, SIGHUP}) {
        struct sigaction old{};
        if (sigaction(s, nullptr, &old) == 0 && old.sa_handler == SIG_IGN) continue;
        std::signal(s, on_stop_signal);
    }
#endif
}

// Prints the usage to `f` (stdout for an explicit --help) and returns the exit code of a usage error.
int usage(std::FILE* f = stderr) {
    std::fprintf(
        f,
        "usage:\n"
        "  svkt discover [--seconds N] [--no-multicast] [--registry-dir DIR]\n"
        "                [--ssh [USER@]HOST]...   (the producers of those machines instead, over ssh)\n"
        "  svkt capture ENDPOINT... -o out.svkt [--seconds N] [--queue-mb M]\n"
        "                ENDPOINT: HOST[:PORT], or through an ssh tunnel ssh://[USER@]HOST[:PORT]\n"
        "                          (PORT: the producer's port on that machine, default 47474)\n"
        "                authentication, for producers that require it (applies to every ENDPOINT):\n"
        "                --auth-user NAME        user name of the password method (else $SVKT_AUTH_USER)\n"
        "                --auth-password-stdin   the password from the first line of stdin\n"
        "                                        (else $SVKT_AUTH_PASSWORD)\n"
        "                --auth-token-stdin      the token from the first line of stdin (else $SVKT_AUTH_TOKEN)\n"
        "                --auth-key FILE         private key file (else $SVKT_AUTH_KEY, else the default key\n"
        "                                        file id_ed25519 in svkt's configuration directory)\n"
        "                --auth-method NAME      password | token | key: only this method (default: automatic)\n"
        "                --auth-allow-cleartext  send a password / token to an address that is not loopback\n"
        "                                        (not tunnelled: it travels unencrypted)\n"
        "  svkt convert in.svkt -o out.json|out.svkt\n"
        "  svkt info in.svkt [--tracks] [--bench] [--budget-mb M] [--severity warning|error [--limit N]]\n"
        "  svkt gen -o big.svkt [--zones N] [--streams S] [--threads T] [--fibers F] [--seed X]\n"
        "                       [--same-domain] [--quiet]\n"
        "  svkt --version\n");
    return 2;
}

bool is_help(const std::string& a) { return a == "-h" || a == "--help"; }

// A whole number ("1000", "1e7"). NaN, infinities, negative and fractional values are rejected: casting NaN to
// uint64_t is undefined, and a fraction would be truncated without notice.
bool parse_u64(const char* s, uint64_t& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const double d = std::strtod(s, &end);  // accepts 1e7
    if (!end || *end || !(d >= 0) || d >= 18446744073709551616.0 || d != std::floor(d)) return false;
    out = static_cast<uint64_t>(d);
    return true;
}

// File name suffix test ignoring ASCII case (".svkt" also matches "OUT.SVKT").
bool has_suffix_ci(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = s[s.size() - n + i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != suffix[i]) return false;
    }
    return true;
}

// A memory budget in MiB ("--budget-mb 512", "0.5", "1e3"); 0 means none. Fractional values are kept (a non-zero
// budget below one byte is rejected). Values whose byte count does not fit size_t are rejected: shifted into bytes
// they would wrap to a tiny budget that evicts everything.
bool parse_budget_mib(const char* s, double& mib, uint64_t& bytes) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const double d = std::strtod(s, &end);
    constexpr double kMaxMiB = double(SIZE_MAX >> 20);
    if (!end || *end || !(d >= 0) || d > kMaxMiB) return false;  // also rejects NaN and inf
    const double b = d * 1048576.0;
    if (d > 0 && b < 1.0) return false;
    mib = d;
    // b <= (SIZE_MAX >> 20) * 2^20 <= 2^64 - 2^20, exactly representable: the conversion is in range.
    bytes = static_cast<uint64_t>(b);
    return true;
}

// Durations in seconds may be fractional ("--seconds 0.5"); 0 means no limit where the option allows it.
bool parse_seconds(const char* s, double& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    double d = std::strtod(s, &end);
    if (!end || *end || !(d >= 0) || d > 1e9) return false;  // also rejects NaN
    out = d;
    return true;
}

std::string fmt_ns(int64_t ns) {
    char buf[64];
    // The magnitude in unsigned arithmetic: -ns overflows for INT64_MIN (an offset from a file can be anything).
    const double a = double(ns < 0 ? uint64_t(0) - uint64_t(ns) : uint64_t(ns));
    const char* sign = ns < 0 ? "-" : "";
    if (a >= 1e9) std::snprintf(buf, sizeof(buf), "%s%.3f s", sign, a / 1e9);
    else if (a >= 1e6) std::snprintf(buf, sizeof(buf), "%s%.3f ms", sign, a / 1e6);
    else if (a >= 1e3) std::snprintf(buf, sizeof(buf), "%s%.3f us", sign, a / 1e3);
    else std::snprintf(buf, sizeof(buf), "%s%.0f ns", sign, a);
    return buf;
}

double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Producer-supplied text for the terminal: process, host, thread and zone names, Hello / SystemInfo strings and error
// messages come from the network (multicast announcements, a producer's stream), the world-writable registry
// directory, an ssh listing or a file, and a control sequence in them would reach the user's terminal (move the
// cursor, retitle the window, rewrite earlier lines). Tab, CR and LF become a space (every field is printed on one
// line), the other C0 bytes, DEL and UTF-8 encoded C1 controls (U+0080..U+009F) a '?'; everything else, invalid UTF-8
// included, passes unchanged. Not for JSON / Chrome export output, which escapes on its own.
std::string tty(std::string_view s) {
    std::string r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '\t' || c == '\n' || c == '\r') r += ' ';
        else if (c < 0x20 || c == 0x7f) r += '?';
        else if (c == 0xc2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x80 &&
                 static_cast<unsigned char>(s[i + 1]) <= 0x9f) {
            r += '?';
            ++i;
        } else r += s[i];
    }
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// `svkt discover --ssh ...`: the producers registered on other machines, read over ssh (one login each).
int discover_ssh(const std::vector<SshTarget>& targets, const std::string& registry_dir) {
    int rc = 0;
    bool header = false;
    for (const SshTarget& t : targets) {
        SshOptions so;
        so.registry_dir = registry_dir;
        RemoteListing l;
        std::string err;
        if (!SshDiscovery::list_once(t, so, l, &err)) {
            std::fprintf(stderr, "%s: %s\n", t.url().c_str(), tty(err).c_str());
            rc = 1;
            continue;
        }
        if (l.producers.empty()) {
            std::printf("%s: no producers found\n", t.url().c_str());
            continue;
        }
        if (!header)
            std::printf("%-24s %-8s %-34s %-5s %-16s %s\n", "process", "pid", "endpoint", "busy", "instance", "host");
        header = true;
        for (const Announcement& a : l.producers) {
            char iid[24];
            std::snprintf(iid, sizeof(iid), "%016llx", static_cast<unsigned long long>(a.instance_id));
            const std::string ep = t.url() + ":" + std::to_string(a.tcp_port);
            std::printf("%-24s %-8u %-34s %-5s %-16s %s\n", tty(a.process_name).c_str(), a.pid, ep.c_str(),
                        a.busy ? "yes" : "no", iid, tty(a.host_name).c_str());
        }
    }
    return rc;
}

int cmd_discover(int argc, char** argv) {
    DiscoveryOptions o;
    double seconds = 2;
    std::vector<SshTarget> ssh;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc && parse_seconds(argv[i + 1], seconds)) ++i;
        else if (a == "--no-multicast") o.multicast = false;
        else if (a == "--registry-dir" && i + 1 < argc) o.registry_dir = argv[++i];
        else if (a == "--ssh" && i + 1 < argc) {
            const std::string v = argv[++i];
            SshTarget t;
            uint16_t port = 0;
            std::string err;
            if (!parse_ssh_endpoint(is_ssh_endpoint(v) ? v : "ssh://" + v, t, port, &err) || port) {
                std::fprintf(stderr, "error: bad --ssh '%s': %s\n", v.c_str(),
                             port ? "expected [user@]host (a machine, without a producer's port)" : err.c_str());
                return 2;
            }
            ssh.push_back(std::move(t));
        } else return usage();
    }
    // With --ssh: those machines' registries (--registry-dir is then a directory there) instead of this one's.
    if (!ssh.empty()) return discover_ssh(ssh, o.registry_dir);
    Discovery d(o);
    if (!d.start()) std::fprintf(stderr, "warning: multicast listener unavailable: %s\n", d.multicast_error().c_str());
    std::signal(SIGINT, on_stop_signal);
    double end = now_s() + seconds;
    while (now_s() < end && g_interrupted.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    d.stop();
    auto list = d.producers();
    if (list.empty()) {
        std::printf("no producers found\n");
        return 0;
    }
    std::printf("%-24s %-8s %-22s %-5s %-16s %-10s %s\n", "process", "pid", "endpoint", "busy", "instance", "via",
                "host");
    for (const ProducerInfo& p : list) {
        char iid[24];
        std::snprintf(iid, sizeof(iid), "%016llx", static_cast<unsigned long long>(p.ann.instance_id));
        std::string via = std::string(p.via_multicast ? "mcast" : "") + (p.via_multicast && p.via_registry ? "+" : "") +
                          (p.via_registry ? "registry" : "");
        std::printf("%-24s %-8u %-22s %-5s %-16s %-10s %s\n", tty(p.ann.process_name).c_str(), p.ann.pid,
                    p.endpoint().c_str(), p.ann.busy ? "yes" : "no", iid, via.c_str(), tty(p.ann.host_name).c_str());
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------------------------
bool stdin_is_terminal() {
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

// The first line of stdin without its line end (a secret piped in: --auth-password-stdin / --auth-token-stdin).
// False when nothing could be read. Reads at most a little more than the largest credential the protocol allows.
bool read_stdin_line(std::string& out) {
    out.clear();
    constexpr size_t kMax = P::kMaxAuthTokenBytes + 2;
    for (int c = std::fgetc(stdin); c != EOF && c != '\n'; c = std::fgetc(stdin)) {
        if (out.size() > kMax) continue;  // (too long: refused later as longer than the limit)
        out += static_cast<char>(c);
    }
    if (!out.empty() && out.back() == '\r') out.pop_back();
    return !std::ferror(stdin);
}

// What to set when a producer asked for credentials and none fit (NoCredentials), or refused the default key.
std::string auth_hint(const AuthStatus& a) {
    std::string h;
    const auto add = [&](const char* s) { h += h.empty() ? std::string("; set ") + s : std::string(", or ") + s; };
    if (a.offered & (1u << uint8_t(P::AuthMethod::Ed25519))) add("--auth-key FILE / $SVKT_AUTH_KEY");
    if (a.offered & (1u << uint8_t(P::AuthMethod::Token))) add("$SVKT_AUTH_TOKEN / --auth-token-stdin");
    if (a.offered & (1u << uint8_t(P::AuthMethod::Password)))
        add("--auth-user NAME / $SVKT_AUTH_USER with $SVKT_AUTH_PASSWORD / --auth-password-stdin");
    if (a.cleartext_blocked) h += "; --auth-allow-cleartext to send a password / token unencrypted";
    return h;
}

int cmd_capture(int argc, char** argv) {
    std::vector<std::string> endpoints;
    std::string out;
    double seconds = 0;  // 0 = until Ctrl+C
    uint64_t queue_mb = 256;
    AuthOptions auth;
    auth.use_default_keys = true;
    bool password_stdin = false, token_stdin = false;
    // (Secrets are wiped when the capture ends, whichever way.)
    struct WipeAuth {
        AuthOptions& a;
        ~WipeAuth() {
            svkt::auth::wipe(a.password);
            svkt::auth::wipe(a.token);
        }
    } wipe_auth{auth};
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (a == "--seconds" && i + 1 < argc && parse_seconds(argv[i + 1], seconds)) ++i;
        else if (a == "--queue-mb" && i + 1 < argc && parse_u64(argv[i + 1], queue_mb)) ++i;
        else if (a == "--auth-user" && i + 1 < argc) auth.username = argv[++i];
        else if (a == "--auth-key" && i + 1 < argc) auth.key_file = argv[++i];
        else if (a == "--auth-password-stdin") password_stdin = true;
        else if (a == "--auth-token-stdin") token_stdin = true;
        else if (a == "--auth-allow-cleartext") auth.allow_cleartext_network = true;
        else if (a == "--auth-method" && i + 1 < argc) {
            const std::string m = argv[++i];
            if (m == "password") auth.method = uint8_t(P::AuthMethod::Password);
            else if (m == "token") auth.method = uint8_t(P::AuthMethod::Token);
            else if (m == "key") auth.method = uint8_t(P::AuthMethod::Ed25519);
            else {
                std::fprintf(stderr, "error: --auth-method takes password, token or key\n");
                return 2;
            }
        } else if (!a.empty() && a[0] == '-') return usage();
        else endpoints.push_back(a);
    }
    if (endpoints.empty() || out.empty()) return usage();
    if (queue_mb > (SIZE_MAX >> 20)) return usage();  // shifted into bytes it would wrap
    if (password_stdin && token_stdin) {
        std::fprintf(stderr, "error: --auth-password-stdin and --auth-token-stdin exclude each other\n");
        return 2;
    }
    if (password_stdin || token_stdin) {
        // No prompt without echo in this version: a secret typed at a terminal would be shown.
        if (stdin_is_terminal()) {
            std::fprintf(stderr,
                         "error: %s reads stdin: pipe the secret or set $SVKT_AUTH_PASSWORD / $SVKT_AUTH_TOKEN\n",
                         password_stdin ? "--auth-password-stdin" : "--auth-token-stdin");
            return 2;
        }
        std::string& field = password_stdin ? auth.password : auth.token;
        if (!read_stdin_line(field) || field.empty()) {
            std::fprintf(stderr, "error: no %s on stdin\n", password_stdin ? "password" : "token");
            return 2;
        }
    }
    auth_from_environment(auth);  // (what the options set is kept)
    // Everything is validated before the output file is touched.
    std::vector<ConnectionOptions> opts;
    for (const std::string& ep : endpoints) {
        ConnectionOptions co;
        std::string perr;
        if (!parse_endpoint(ep, co, &perr)) {
            std::fprintf(stderr, "error: bad endpoint '%s': %s\n", ep.c_str(), perr.c_str());
            return 2;
        }
        co.max_queue_bytes = static_cast<size_t>(std::max<uint64_t>(queue_mb, 4)) << 20;
        co.auth = auth;  // (every endpoint is named on the command line)
        opts.push_back(std::move(co));
    }
    // The output is created (truncated) when the first data arrives, so a capture that receives nothing (no
    // producer answers, Ctrl+C before any data) leaves an existing file of that name as it was. An unwritable path
    // still fails at once: "ab" creates a missing file but never truncates an existing one.
    bool existed = false;
    if (std::FILE* f = open_file_utf8(out, "rb")) {
        existed = true;
        std::fclose(f);
    }
    if (std::FILE* f = open_file_utf8(out, "ab")) {
        std::fclose(f);
    } else {
        std::fprintf(stderr, "error: cannot create '%s': %s\n", out.c_str(), std::strerror(errno));
        return 1;
    }
#ifdef _WIN32
    // Set when everything below has been destroyed (file closed, connections joined): the console-close handler
    // waits for it.
    struct DoneFlag {
        ~DoneFlag() { g_capture_done.store(true); }
    } done_flag;
#endif
    FileWriter fw;
    bool opened = false, open_failed = false;
    auto ensure_open = [&]() {
        if (!opened && !open_failed) {
            opened = fw.open(out);
            open_failed = !opened;
            if (open_failed) std::fprintf(stderr, "error: %s\n", fw.error().c_str());
        }
        return opened;
    };
    std::vector<std::shared_ptr<Connection>> conns;
    for (ConnectionOptions& co : opts) {
        auto c = std::make_shared<Connection>(co);
        svkt::auth::wipe(co.auth.password);  // (the connection has its own copy)
        svkt::auth::wipe(co.auth.token);
        c->start();
        conns.push_back(std::move(c));
    }
    install_stop_handlers();
    std::fprintf(stderr, "capturing from %zu producer(s) to %s%s\n", conns.size(), out.c_str(),
                 seconds > 0 ? "" : " (Ctrl+C to stop)");
    const double t_end = seconds > 0 ? now_s() + seconds : 1e300;
    double next_status = now_s() + 1.0;
    std::vector<uint64_t> bytes(conns.size(), 0);
    // Each pass gives every connection a bounded share (a merged batch can be 4 MiB, one message up to 16 MiB), so
    // the checks below run even while a producer keeps its queue full (svkt::cli::drain_pass).
    constexpr size_t kShareBytes = size_t(8) << 20;
    constexpr auto kShareTime = std::chrono::milliseconds(50);
    auto pop = [&](size_t i, Batch& b) { return conns[i]->pop(b); };
    // Batches before a stream's Hello (an Error of a busy or refusing producer) are dropped, so a producer that never
    // streams does not truncate an existing output (a new path still gets an empty capture at the end, as when no
    // producer answers). The connection sets have_hello before it queues the batch that holds the Hello.
    std::vector<char> streaming(conns.size(), 0);
    auto write = [&](size_t i, const Batch& b) {
        if (!streaming[i]) {
            streaming[i] = conns[i]->status().have_hello ? 1 : 0;
            if (!streaming[i]) return true;
        }
        if (!ensure_open()) return false;
        fw.write_framed_sequence(static_cast<uint32_t>(i), b.data);
        bytes[i] += b.data.size();
        return fw.ok();
    };
    auto drain_once = [&] { return svkt::cli::drain_pass<Batch>(conns.size(), kShareBytes, kShareTime, pop, write); };
    while (g_interrupted.load() == 0 && now_s() < t_end) {
        // Sleep only when every queue was empty: a pass that ended at its share goes on at once.
        if (!drain_once().any) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        bool all_done = true;
        for (auto& c : conns)
            if (!c->finished()) all_done = false;
        if (all_done) break;
        if (now_s() >= next_status) {
            next_status = now_s() + 1.0;  // (not += 1: after a long write stall, no burst of catch-up lines)
            for (size_t i = 0; i < conns.size(); ++i) {
                ConnectionStatus st = conns[i]->status();
                std::fprintf(stderr, "  %-22s %-10s %8.1f MiB  queue %5.1f MiB\n", conns[i]->endpoint().c_str(),
                             conn_state_name(st.state), double(bytes[i]) / 1048576.0,
                             double(st.queue_bytes) / 1048576.0);
            }
        }
        if (open_failed || (opened && !fw.ok())) break;
    }
    // Snapshot alignment info before disconnecting, then stop (Bye) and drain what is left.
    std::vector<ConnectionStatus> status;
    uint64_t queued = 0;
    for (auto& c : conns) {
        status.push_back(c->status());
        queued += status.back().queue_bytes;
    }
    if (g_interrupted.load() == 1 && queued >= (uint64_t(64) << 20))
        std::fprintf(stderr, "writing the %.0f MiB still queued (stop again to skip it)\n", double(queued) / 1048576.0);
    for (auto& c : conns) c->stop(true);
    // The connection threads have ended, so what is left is finite: drain it all, unless a second stop request
    // comes (then the StreamAlignment records are written and the file closed without the rest).
    while (g_interrupted.load() < 2) {
        const svkt::cli::DrainResult r = drain_once();
        if (!r.any || r.stopped) break;
    }
    // The connection threads have ended: an attempt that failed after the snapshot reports its error now.
    for (size_t i = 0; i < conns.size(); ++i)
        if (!status[i].have_hello && status[i].error.empty()) status[i].error = conns[i]->status().error;
    // Nothing received: an existing file stays as it was; a new one gets the header (an empty capture), as before.
    const bool keep_existing = !opened && !open_failed && existed;
    if (!keep_existing) ensure_open();
    int rc = 0;
    for (size_t i = 0; i < conns.size(); ++i) {
        const ConnectionStatus& st = status[i];
        if (st.have_hello && opened) {
            // StreamAlignment maps each stream onto this consumer's monotonic clock (the file's reference).
            Alignment a = compute_live_alignment(st);
            std::vector<uint8_t> m;
            P::Writer w(m);
            w.u8(static_cast<uint8_t>(a.method));
            w.i64(a.offset_ns);
            w.u64(a.rtt_ns);
            fw.write_message(static_cast<uint32_t>(i), P::Msg::StreamAlignment, m);
            std::fprintf(stderr, "stream %zu: %s (pid %u) %.1f MiB, alignment %s offset %s%s\n", i,
                         tty(st.hello.process_name).c_str(), st.hello.pid, double(bytes[i]) / 1048576.0,
                         align_method_name(a.method), fmt_ns(a.offset_ns).c_str(), a.approximate ? " (approx)" : "");
        } else {
            // (st.error may quote the producer's Error message or ssh's output)
            std::string why = !st.error.empty()                   ? tty(st.error)
                              : st.state == ConnState::Connecting ? "still connecting when the capture ended"
                              : st.state == ConnState::Handshake  ? "connected, but no Hello before the capture ended"
                                                                  : conn_state_name(st.state);
            // Which options / variables would answer the producer's request for credentials.
            const ConnectionStatus fin = conns[i]->status();
            if (fin.auth.outcome == AuthOutcome::NoCredentials ||
                (fin.auth.outcome == AuthOutcome::Refused && fin.auth.automatic))
                why += auth_hint(fin.auth);
            std::fprintf(stderr, "stream %zu: %s: no data (%s)\n", i, conns[i]->endpoint().c_str(), why.c_str());
            rc = 1;
        }
    }
    if (keep_existing) {
        std::fprintf(stderr, "no data received: %s left unchanged\n", out.c_str());
        return 1;
    }
    if (!opened) return 1;  // the output could not be created (reported above)
    if (!fw.close()) {
        std::fprintf(stderr, "error: %s\n", fw.error().c_str());
        return 1;
    }
    std::fprintf(stderr, "wrote %s (%.1f MiB)\n", out.c_str(), double(fw.bytes_written()) / 1048576.0);
    return rc;
}

// ---------------------------------------------------------------------------------------------------------------
bool load_model(TraceModel& m, const std::string& path, double* seconds, bool progress) {
    std::string err;
    SourceId id = m.add_file(path, &err);
    if (id == kNone) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return false;
    }
    double t0 = now_s();
    double next = t0 + 2.0;
    while (!m.sources()[id].done) {
        m.ingest(IngestBudget{200.0, ~0ull});
        if (progress && now_s() > next) {
            next += 2.0;
            const SourceInfo& si = m.sources()[id];
            std::fprintf(stderr, "  loading %.0f%%\n",
                         si.total_bytes ? 100.0 * double(si.bytes) / double(si.total_bytes) : 0.0);
        }
    }
    m.ingest_all();
    if (seconds) *seconds = now_s() - t0;
    const SourceInfo& si = m.sources()[id];
    if (!si.error.empty()) std::fprintf(stderr, "warning: %s\n", si.error.c_str());
    return true;
}

std::filesystem::path path_from_utf8(const std::string& s) {
#ifdef _WIN32
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
#else
    return std::filesystem::path(s);
#endif
}

// The output of `convert`. An existing regular file is replaced only once the new one is complete: it is written
// next to it and renamed over it, so a failed write (disk full, a quota) leaves it as it was, also when it is the
// input itself (`convert x.svkt -o x.svkt`). A new file is removed again on failure. Anything else (a symlink, a
// device, a FIFO), and a directory that takes no new file, is written in place. write(path) returns false on error.
template <class Write>
bool write_output(const std::string& out, Write&& write, std::string& err) {
    namespace fs = std::filesystem;
    const fs::path target = path_from_utf8(out);
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(target, ec);
    if (!ec && fs::is_regular_file(st)) {
        // A name nobody uses, in the same directory (a rename does not cross volumes).
        std::string tmp;
        for (int n = 0; n < 100 && tmp.empty(); ++n) {
            std::string c = out + "." + std::to_string(current_pid()) + "-" + std::to_string(n) + ".tmp";
            std::error_code e2;
            if (fs::symlink_status(path_from_utf8(c), e2).type() == fs::file_type::not_found) tmp = std::move(c);
        }
        if (std::FILE* f = tmp.empty() ? nullptr : open_file_utf8(tmp, "wb")) {
            std::fclose(f);
            const fs::path tmp_path = path_from_utf8(tmp);
            if (!write(tmp)) {
                fs::remove(tmp_path, ec);
                return false;
            }
#ifndef _WIN32
            fs::permissions(tmp_path, st.permissions(), ec);  // the mode bits, best effort (not owner, ACLs)
#endif
            fs::rename(tmp_path, target, ec);
            if (ec) {
                err = "cannot replace '" + out + "': " + ec.message();
                fs::remove(tmp_path, ec);
                return false;
            }
            return true;
        }
    }
    const bool existed = st.type() != fs::file_type::not_found;  // (file_type::none, status unknown: keep it)
    if (write(out)) return true;
    if (!existed) fs::remove(target, ec);
    return false;
}

int cmd_convert(int argc, char** argv) {
    std::string in, out;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (!a.empty() && a[0] == '-') return usage();
        else if (in.empty()) in = a;
        else return usage();
    }
    if (in.empty() || out.empty()) return usage();
    TraceModel m;
    if (!load_model(m, in, nullptr, true)) return 1;
    std::string err;
    const bool native = has_suffix_ci(out, ".svkt");  // (from `out`: the file may be written under another name)
    if (native) {
        if (!write_output(out, [&](const std::string& path) { return save_svkt(m, path, &err); }, err)) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        std::fprintf(stderr, "wrote %s (%zu streams)\n", out.c_str(), m.streams().size());
        return 0;
    }
    ChromeJsonExporter ex(m);
    if (!write_output(out, [&](const std::string& path) { return ex.write(path, {}, &err); }, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    std::fprintf(stderr, "wrote %s (%llu trace events)\n", out.c_str(),
                 static_cast<unsigned long long>(ex.events_written()));
    return 0;
}

// LOD sweep benchmark: simulates rendering a 1920 px wide timeline at several zoom levels.
void lod_bench(const TraceModel& m) {
    const int64_t first = m.timeline_first(), last = m.timeline_last();
    if (first > last) return;
    const double width_px = 1920.0;
    // Saturating: times from a file can lie anywhere in the int64 range (a span past INT64_MAX is clamped).
    const int64_t span = sat_sub(last, first);
    std::printf("\nLOD sweep (1920 px, all lanes of all tracks, merged runs < 1 px):\n");
    for (int64_t div : {1ll, 10ll, 100ll, 1000ll, 10000ll, 100000ll}) {
        const int64_t win = std::max<int64_t>(span / div, 1000);
        const int frames = 20;
        const int64_t room = std::max<int64_t>(span - win, 0), steps = frames - 1;
        uint64_t items = 0, zones = 0;
        double t0 = now_s();
        for (int f = 0; f < frames; ++f) {
            // room * f / steps without the product (it overflows once the span exceeds about 15 years).
            int64_t a = sat_add(first, room / steps * f + room % steps * f / steps);
            if (div == 1) a = first;
            const int64_t b = sat_add(a, win);
            const int64_t ns_per_px = std::max<int64_t>(1, static_cast<int64_t>(double(win) / width_px));
            for (const auto& tp : m.tracks()) {
                int64_t la = 0, lb = 0;
                if (!m.stream(tp->stream).local_range(a, b, la, lb)) continue;
                auto visit = [&](const ZoneLane& lane) {
                    lane.for_each_lod(la, lb, ns_per_px, [&](const LodItem& it) {
                        ++items;
                        zones += it.count;
                    });
                };
                for (const ZoneLane& l : tp->lanes()) visit(l);
                for (const ZoneLane& l : tp->overflow_lanes()) visit(l);
            }
        }
        double ms = (now_s() - t0) * 1000.0 / frames;
        std::printf("  window %-12s %8.3f ms/frame  %9.0f items/frame  %12.0f zones covered/frame\n",
                    fmt_ns(win).c_str(), ms, double(items) / frames, double(zones) / frames);
    }
    double t0 = now_s();
    auto stats = m.range_statistics(first, last);
    std::printf("range statistics over the full range: %.1f ms (%zu names)\n", (now_s() - t0) * 1000.0, stats.size());
    t0 = now_s();
    const int64_t mid = sat_add(first, span / 2);
    stats = m.range_statistics(mid, sat_add(mid, span / 100));
    std::printf("range statistics over 1%% of the range: %.2f ms (%zu names)\n", (now_s() - t0) * 1000.0, stats.size());
}

// "warning" / "error" (minimum severity of a listing).
bool parse_severity(const char* s, P::Severity& out) {
    const std::string v = s ? s : "";
    if (v == "warning") out = P::Severity::Warning;
    else if (v == "error") out = P::Severity::Error;
    else return false;
    return true;
}

// Short severity marker of list output: only warnings and errors get one.
const char* severity_marker(P::Severity s) {
    return s == P::Severity::Error ? "E" : s == P::Severity::Warning ? "W" : " ";
}

// Lists the warnings / errors (severity >= min) of the model in time order, at most `limit`.
void list_severity_items(const TraceModel& m, P::Severity min, uint64_t limit) {
    const int64_t first = m.timeline_first();
    const std::vector<SeverityItem> items =
        m.severity_items(kTimeMin, kTimeMax, min, kNone, static_cast<size_t>(std::min<uint64_t>(limit, SIZE_MAX)));
    const uint64_t total = min == P::Severity::Error ? m.total_errors() : m.total_warnings() + m.total_errors();
    std::printf("\n%s (severity >= %s): %llu%s\n", min == P::Severity::Error ? "errors" : "warnings and errors",
                severity_name(min), static_cast<unsigned long long>(total),
                total > items.size() ? (" (first " + std::to_string(items.size()) + " listed)").c_str() : "");
    for (const SeverityItem& it : items) {
        const Track& t = m.track(it.track);
        std::string what;
        switch (it.kind) {
            case ItemKind::Zone:
                if (const Zone* z = m.zone_of(it))
                    what = std::string(m.zone_name(*z)) + " (" + fmt_ns(z->duration()) + ")";
                break;
            case ItemKind::Instant: {
                const Instant& e = t.instants()[it.index];
                what = std::string(e.name ? m.str(e.name) : m.str(m.loc(e.loc).name));
                break;
            }
            case ItemKind::Flow: {
                const FlowPointData* fp = m.flow_point(it.flow_point);
                if (!fp) break;
                const FlowPointData& f = *fp;
                char id[24];
                std::snprintf(id, sizeof(id), "0x%016llx", static_cast<unsigned long long>(f.flow_id));
                what = std::string(id) + (f.name ? " " + std::string(m.str(f.name)) : std::string());
                break;
            }
            case ItemKind::Message: {
                const Stream& s = m.stream(it.stream);
                const std::string_view text = m.message_text(it.stream, s.messages()[it.index]);
                what = std::string(text.substr(0, P::Writer::utf8_truncate_len(text, 80)));
                break;
            }
            case ItemKind::Counter: {
                const CounterSeries& c = m.stream(it.stream).counters()[it.series];
                char v[40];
                std::snprintf(v, sizeof(v), " = %.17g", c.samples()[it.index].v);
                what = std::string(m.str(c.name)) + v;
                break;
            }
            case ItemKind::Frame: what = std::string(m.str(m.stream(it.stream).frame_sets()[it.series].name)); break;
        }
        std::printf("  %s %14s  stream %u  %-20s %-8s %s\n", severity_marker(it.severity),
                    ("+" + fmt_ns(sat_sub(it.t_timeline, first))).c_str(), it.stream, tty(t.name).c_str(),
                    item_kind_name(it.kind), tty(what).c_str());
    }
}

int cmd_info(int argc, char** argv) {
    std::string in;
    bool tracks = false, bench = false, list_severity = false;
    double budget_mb = 0;
    uint64_t budget_bytes = 0, limit = 100;
    P::Severity min_severity = P::Severity::Warning;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--tracks") tracks = true;
        else if (a == "--bench") bench = true;
        else if (a == "--budget-mb" && i + 1 < argc && parse_budget_mib(argv[i + 1], budget_mb, budget_bytes)) ++i;
        else if (a == "--severity" && i + 1 < argc && parse_severity(argv[i + 1], min_severity)) {
            list_severity = true;
            ++i;
        } else if (a == "--limit" && i + 1 < argc && parse_u64(argv[i + 1], limit)) ++i;
        else if (!a.empty() && a[0] == '-') return usage();
        else if (in.empty()) in = a;
        else return usage();
    }
    if (in.empty()) return usage();
    ModelOptions mo;
    mo.memory_budget_bytes = budget_bytes;
    TraceModel m(mo);
    double secs = 0;
    if (!load_model(m, in, &secs, true)) return 1;
    const SourceInfo& si = m.sources()[0];
    uint64_t events = m.total_events(), zones = m.total_zones();
    size_t mem = m.memory_usage();
    std::printf("file: %s (%.1f MiB)\n", in.c_str(), double(si.total_bytes) / 1048576.0);
    std::printf("loaded in %.3f s: %llu events (%.2f M events/s, %.1f MiB/s), %llu zones\n", secs,
                static_cast<unsigned long long>(events), secs > 0 ? double(events) / secs / 1e6 : 0.0,
                secs > 0 ? double(si.total_bytes) / secs / 1048576.0 : 0.0, static_cast<unsigned long long>(zones));
    std::printf("model memory: %.1f MiB (%.1f bytes/zone, %.1f bytes/event)\n", double(mem) / 1048576.0,
                zones ? double(mem) / double(zones) : 0.0, events ? double(mem) / double(events) : 0.0);
    if (budget_bytes != 0) {
        // The model enforces its budget only while live sources are attached (a file is read once): apply it now,
        // as a viewer with this budget would while capturing.
        m.evict_to(static_cast<size_t>(mo.memory_budget_bytes));
        const size_t after = m.memory_usage();
        std::printf("model memory after eviction to the %.6g MiB budget: %.1f MiB (%zu tracks, %.1f bytes/track)\n",
                    budget_mb, double(after) / 1048576.0, m.tracks().size(),
                    m.tracks().empty() ? 0.0 : double(after) / double(m.tracks().size()));
    }
    int64_t tf = m.timeline_first(), tl = m.timeline_last();
    if (tf <= tl) {
        std::printf("timeline span: %s\n", fmt_ns(sat_sub(tl, tf)).c_str());  // (offsets from a file: saturate)
        std::printf("wall clock (approx.): %s .. %s\n", format_wall_clock(m.timeline_wall_clock_ns(tf), 0, 3).c_str(),
                    format_wall_clock(m.timeline_wall_clock_ns(tl), 0, 3).c_str());
    }
    for (const auto& sp : m.streams()) {
        const Stream& s = *sp;
        std::printf("\nstream %u: %s\n", s.index, tty(s.display_name()).c_str());
        std::printf("  instance 0x%016llx, host '%s', library '%s', protocol %u.%u\n",
                    static_cast<unsigned long long>(s.info.instance_id), tty(s.info.host_name).c_str(),
                    tty(s.info.client_library).c_str(), s.info.protocol_version, s.info.minor_revision);
        if (!s.info.system.empty()) {  // SystemInfo (PROTOCOL 4), one line per key
            std::printf("  system:\n");
            for (const auto& [k, v] : s.info.system) std::printf("    %s: %s\n", tty(k).c_str(), tty(v).c_str());
        }
        std::printf("  clock domain '%s', ns/tick %.6g, %zu clock samples%s\n", tty(s.info.clock_domain_id).c_str(),
                    s.info.ns_per_tick, s.clock.size(), s.synchronized() ? "" : " (unsynchronised)");
        std::printf("  alignment: %s, offset %s%s%s, user offset %s\n", align_method_name(s.alignment.method),
                    fmt_ns(s.alignment.offset_ns).c_str(), s.alignment.approximate ? " (approximate)" : "",
                    s.alignment.from_file ? " (from file)" : "", fmt_ns(s.user_offset_ns).c_str());
        if (s.first_ns() <= s.last_ns())
            std::printf("  time span: %s (local %lld .. %lld ns)\n", fmt_ns(sat_sub(s.last_ns(), s.first_ns())).c_str(),
                        static_cast<long long>(s.first_ns()), static_cast<long long>(s.last_ns()));
        if (int64_t w0 = 0, w1 = 0;
            s.first_ns() <= s.last_ns() && s.wall_clock_ns(s.first_ns(), w0) && s.wall_clock_ns(s.last_ns(), w1))
            std::printf("  wall clock (producer's clock, approx.): %s .. %s\n", format_wall_clock(w0, 0, 3).c_str(),
                        format_wall_clock(w1, 0, 3).c_str());
        uint64_t open = 0, inst = 0, fibers = 0;
        for (uint32_t ti : s.tracks()) {
            open += m.track(ti).open_zones().size();
            inst += m.track(ti).instants().size();
            fibers += m.track(ti).is_fiber() ? 1 : 0;
        }
        uint64_t frames = 0, samples = 0;
        for (const auto& f : s.frame_sets()) frames += f.marks.size();
        for (const auto& c : s.counters()) samples += c.samples().size();
        std::printf("  tracks %zu (%llu fibers), zones %llu, overflow %llu, open %llu, instants %llu, messages %zu\n",
                    s.tracks().size(), static_cast<unsigned long long>(fibers),
                    static_cast<unsigned long long>(s.zone_count()),
                    static_cast<unsigned long long>(s.overflow_count()), static_cast<unsigned long long>(open),
                    static_cast<unsigned long long>(inst), s.messages().size());
        std::printf(
            "  frame sets %zu (%llu marks), counters %zu (%llu samples), dropped %llu, duplicates %llu, "
            "malformed %llu\n",
            s.frame_sets().size(), static_cast<unsigned long long>(frames), s.counters().size(),
            static_cast<unsigned long long>(samples), static_cast<unsigned long long>(s.dropped_count()),
            static_cast<unsigned long long>(s.duplicates_dropped()),
            static_cast<unsigned long long>(s.malformed_count()));
        // Severity counts: only printed when the stream has warnings or errors (Info-only output is unchanged).
        uint64_t warnings = 0, errors = 0;
        for (uint32_t ti : s.tracks()) {
            warnings += m.track(ti).warning_count();
            errors += m.track(ti).error_count();
        }
        if (warnings || errors)
            std::printf("  severity: %llu warnings, %llu errors\n", static_cast<unsigned long long>(warnings),
                        static_cast<unsigned long long>(errors));
        if (tracks) {
            for (uint32_t ti : s.tracks()) {
                const Track& t = m.track(ti);
                const char* kind = t.kind == P::TrackKind::Thread  ? "thread"
                                   : t.kind == P::TrackKind::Fiber ? "fiber"
                                   : t.kind == P::TrackKind::Async ? "async"
                                                                   : "custom";
                char sev[64] = "";
                if (t.warning_count() || t.error_count())
                    std::snprintf(sev, sizeof(sev), " warnings %llu errors %llu",
                                  static_cast<unsigned long long>(t.warning_count()),
                                  static_cast<unsigned long long>(t.error_count()));
                std::printf("    %-6s 0x%-12llx %-20s zones %-9llu depth %-3zu overflow rows %-2zu open %zu%s%s\n",
                            kind, static_cast<unsigned long long>(t.id), tty(t.name).c_str(),
                            static_cast<unsigned long long>(t.zone_count()), t.depth_count(), t.overflow_lanes().size(),
                            t.open_zones().size(), t.t_end != kTimeMax ? " (ended)" : "", sev);
            }
        }
    }
    std::printf("\nflow points: %zu\n", m.flow_point_count());
    if (list_severity) list_severity_items(m, min_severity, limit);
    if (bench) lod_bench(m);
    return 0;
}

int cmd_gen(int argc, char** argv) {
    svkt::cli::GenOptions o;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        uint64_t v = 0;
        auto num = [&](uint64_t& dst) {
            if (i + 1 < argc && parse_u64(argv[i + 1], v)) {
                dst = v;
                ++i;
                return true;
            }
            return false;
        };
        uint64_t tmp = 0;
        if (a == "-o" && i + 1 < argc) o.output = argv[++i];
        else if (a == "--zones") {
            if (!num(o.zones)) return usage();
        } else if (a == "--streams") {
            if (!num(tmp) || tmp == 0 || tmp > 64) return usage();
            o.streams = uint32_t(tmp);
        } else if (a == "--threads") {
            if (!num(tmp) || tmp == 0 || tmp > 1024) return usage();
            o.threads = uint32_t(tmp);
        } else if (a == "--fibers") {
            if (!num(tmp) || tmp > 4096) return usage();
            o.fibers = uint32_t(tmp);
        } else if (a == "--seed") {
            if (!num(o.seed)) return usage();
        } else if (a == "--same-domain") o.foreign_domain = false;
        else if (a == "--quiet") o.quiet = true;
        else return usage();
    }
    if (o.output.empty()) return usage();
    svkt::cli::GenResult r = svkt::cli::generate(o);
    if (!r.error.empty()) {
        std::fprintf(stderr, "error: %s\n", r.error.c_str());
        return 1;
    }
    std::fprintf(stderr, "wrote %s: %llu zones, %llu events, %.1f MiB in %.2f s (%.1f M zones/s)\n", o.output.c_str(),
                 static_cast<unsigned long long>(r.zones), static_cast<unsigned long long>(r.events),
                 double(r.bytes) / 1048576.0, r.seconds, r.seconds > 0 ? double(r.zones) / r.seconds / 1e6 : 0.0);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // UTF-8 arguments (Windows: re-read from the wide command line; paths go to open_file_utf8).
    std::vector<std::string> args = svkt::reader::utf8_args(argc, argv);
    std::vector<char*> argp;
    for (std::string& a : args) argp.push_back(a.data());
    argp.push_back(nullptr);
    argv = argp.data();
    if (argc < 2) return usage();
    std::string cmd = argv[1];
    if (cmd == "--version" || cmd == "version") {
        std::printf("svkt %s\n", SVKT_VERSION_STRING);
        return 0;
    }
    // "svkt --help", "svkt help" and "svkt <command> ... --help" print the usage and succeed.
    bool help = cmd == "help";
    for (int i = 1; i < argc; ++i) help = help || is_help(argv[i]);
    if (help) {
        usage(stdout);
        return 0;
    }
    if (cmd == "discover") return cmd_discover(argc - 2, argv + 2);
    if (cmd == "capture") return cmd_capture(argc - 2, argv + 2);
    if (cmd == "convert") return cmd_convert(argc - 2, argv + 2);
    if (cmd == "info") return cmd_info(argc - 2, argv + 2);
    if (cmd == "gen") return cmd_gen(argc - 2, argv + 2);
    return usage();
}
