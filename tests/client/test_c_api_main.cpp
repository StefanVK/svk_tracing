// Drives the C scenario (test_c_api.c, compiled as C) and decodes the file it saved. The authentication cases of the
// C struct (C API 5) each need a process of their own (init() runs once per process): the test runs this executable
// again as a child per case (CApiAuth.* below, selected by an environment variable).
#include <gtest/gtest.h>

#include "core.hpp"
#include "json_check.hpp"
#include "server.hpp"
#include "svkt_test_consumer.hpp"
#include "test_common.hpp"

#include <svkt/auth.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

extern "C" {
int svkt_c_scenario_init(void);
int svkt_c_scenario(const char* save_path, const char* json_path, uint64_t* out_fiber_track, uint64_t* out_flow);
// (layout as in test_c_api.c)
struct svkt_c_auth_record {
    int calls;
    char user[64];
    char password[64];
};
int svkt_c_scenario_auth_init(int which, svkt_c_auth_record* rec, const char* key_lines);
uint64_t svkt_c_auth_failures(void);
}

using namespace svkt_test;
namespace proto = svkt::proto;

// C API: init, locations, zones with args/flows, events, fibers, save/export
TEST(CApi, InitLocationsZonesWithArgsFlowsEventsFibersSaveExport) {
    ASSERT_EQ(svkt_c_scenario_init(), 1);
    {
        // svkt_c_scenario_init() passed an older, smaller svkt_config with garbage behind it: the fields it
        // declares are taken, the ones appended since get their defaults.
        const svkt::detail::Global* g = svkt::detail::G();
        ASSERT_TRUE(g);
        const svkt::Config d;
        EXPECT_EQ(g->cfg.process_name, "svkt_c_test");
        EXPECT_EQ(g->max_threads, 16);
        EXPECT_EQ(g->max_fibers, 64);
        EXPECT_FALSE(g->cfg.enable_server);
        EXPECT_EQ(g->cfg.metrics_interval_ms, d.metrics_interval_ms);
        EXPECT_EQ(g->cfg.metrics_important_ms, d.metrics_important_ms);
        EXPECT_EQ(g->cfg.discovery_multicast, d.discovery_multicast);
        EXPECT_EQ(g->cfg.max_consumers, d.max_consumers);
        EXPECT_FALSE(svkt::detail::auth_enabled(g->cfg.auth));
        EXPECT_FALSE(g->cfg.auth.required);
    }
    const std::string path = temp_path("c_api.svkt");
    const std::string json_path = temp_path("c_api.json");
    uint64_t fiber_track = 0, flow = 0;
    ASSERT_EQ(svkt_c_scenario(path.c_str(), json_path.c_str(), &fiber_track, &flow), 1);

    File f = load(path);
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_EQ(f.undefined_refs, 0);
    EXPECT_EQ(f.hello.process, "svkt_c_test");
    ASSERT_FALSE(f.system_info.empty());
    EXPECT_EQ(f.system_info.back(), (std::pair<std::string, std::string>("c_version", "1.0")));

    const Zone* z = nullptr;
    size_t inner_thread = 0, inner_fiber = 0;
    const uint64_t main_track = [&] {
        for (const auto& kv : f.tracks)
            if (kv.second.name == "c main") return kv.first;
        return uint64_t(0);
    }();
    ASSERT_NE(main_track, 0);
    for (const auto& x : f.zones) {
        const std::string n = f.name_of(x);
        if (n == "c_zone") z = &x;
        if (n == "c_inner") {
            if (x.track == main_track) ++inner_thread;
            if (x.track == fiber_track) ++inner_fiber;
        }
    }
    ASSERT_TRUE(z);
    EXPECT_EQ(inner_thread, 1);
    EXPECT_EQ(inner_fiber, 1);
    EXPECT_EQ(z->level, 1);
    EXPECT_EQ(z->depth, 0);
    EXPECT_EQ(f.locs.at(z->loc).color, 0x112233);
    ASSERT_TRUE(f.arg(z->args, "i64"));
    EXPECT_EQ(static_cast<int64_t>(f.arg(z->args, "i64")->u), -5);
    EXPECT_EQ(f.arg(z->args, "u64")->u, ~0ull);
    EXPECT_EQ(f.arg(z->args, "f64")->f, 2.5);
    EXPECT_EQ(f.arg(z->args, "flag")->u, 1);
    EXPECT_EQ(f.arg(z->args, "str")->s, "hello");
    EXPECT_EQ(f.arg(z->args, "nts")->s, "full");
    ASSERT_EQ(z->flows.size(), 1);
    EXPECT_EQ(z->flows[0].phase, 1);
    EXPECT_EQ(z->flows[0].id, flow);

    size_t dyn = 0;
    for (const auto& x : f.zones) dyn += f.name_of(x) == "c_dynamic_name";
    EXPECT_EQ(dyn, 1);

    size_t inst = 0, inst_args = 0;
    for (const auto& i : f.instants)
        if (f.name_of(i) == "c_instant") {
            ++inst;
            EXPECT_EQ(i.level, 2);
            if (f.arg(i.args, "count")) {
                ++inst_args;
                EXPECT_EQ(f.arg(i.args, "count")->u, 3);
                ASSERT_EQ(i.flows.size(), 1);
                EXPECT_EQ(i.flows[0].phase, 2);
            }
        }
    EXPECT_EQ(inst, 2);
    EXPECT_EQ(inst_args, 1);

    size_t plots = 0, named = 0;
    for (const auto& c : f.counters) {
        if (f.name_of(c) == "c_plot") {
            ++plots;
            EXPECT_EQ(c.value, 1.25);
        }
        if (f.name_of(c) == "c_plot_named") {
            ++named;
            EXPECT_EQ(c.value, 7.0);
        }
    }
    EXPECT_EQ(plots, 1);
    EXPECT_EQ(named, 1);
    bool msg = false;
    for (const auto& m : f.messages)
        if (m.text == "c message text") {
            msg = true;
            EXPECT_EQ(m.level, 3);
            EXPECT_EQ(m.color, 0xFF0000);
        }
    EXPECT_TRUE(msg);

    // severities
    int warn = 0, err_inst = 0, err_msg = 0, sev_zone = 0;
    for (const auto& i : f.instants) {
        if (f.name_of(i) != "c_warn") continue;
        EXPECT_EQ(i.level, 3);
        if (i.severity == 1) {
            ++warn;
            EXPECT_TRUE(i.args.empty());
        }
        if (i.severity == 2) {
            ++err_inst;
            ASSERT_TRUE(f.arg(i.args, "code"));
            EXPECT_EQ(f.arg(i.args, "code")->u, 4);
        }
    }
    for (const auto& m : f.messages) {
        if (m.text == "c error text") err_msg += m.severity == 2 && m.level == 3;
        if (m.text == "c message text") {
            EXPECT_EQ(m.severity, 0);
        }
    }
    for (const auto& x : f.zones) {
        if (f.name_of(x) == "c_sev_zone") sev_zone += x.severity == 1 && x.level == 1;
        else {
            EXPECT_EQ(x.severity, 0);
        }
    }
    for (const auto& i : f.instants)
        if (f.name_of(i) == "c_instant") {
            EXPECT_EQ(i.severity, 0);
        }
    EXPECT_EQ(warn, 1);
    EXPECT_EQ(err_inst, 1);
    EXPECT_EQ(err_msg, 1);
    EXPECT_EQ(sev_zone, 1);

    size_t frames = 0;
    for (const auto& fr : f.frames) frames += f.loc_name(fr.loc) == "c_camera";
    EXPECT_EQ(frames, 1);
    bool flow_end = false;
    for (const auto& fl : f.flows) flow_end = flow_end || (fl.id == flow && fl.phase == 3 && fl.track == main_track);
    EXPECT_TRUE(flow_end);

    // fiber: own track, explicit fiber zone, slice on the main thread, renamed, ended
    ASSERT_TRUE(f.tracks.count(fiber_track));
    EXPECT_EQ(f.tracks.at(fiber_track).kind, static_cast<uint8_t>(proto::TrackKind::Fiber));
    EXPECT_EQ(f.tracks.at(fiber_track).name, "c fiber renamed");
    size_t fz = 0;
    for (const auto& x : f.zones) fz += (x.track == fiber_track && f.name_of(x) == "c_fiber_zone");
    EXPECT_EQ(fz, 1);
    bool slice = false;
    for (const auto& s : f.slices) slice = slice || (s.fiber == fiber_track && s.track == main_track);
    EXPECT_TRUE(slice);
    EXPECT_EQ(f.track_end.count(fiber_track), 1);

    // Chrome JSON parses
    std::vector<uint8_t> jb = read_file(json_path);
    std::string text(jb.begin(), jb.end());
    json::Value v;
    std::string err;
    EXPECT_TRUE(json::parse(text, v, err)) << err;
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(json_path, ec);
}

// ---------------------------------------------------------------------------------------------------------------
// Authentication through the C struct (C API 5)
// ---------------------------------------------------------------------------------------------------------------
namespace {

constexpr const char* kChildVar = "SVKT_C_API_AUTH_CHILD";

// The case this process runs as a child, "" in the parent.
std::string child_case() {
#if defined(_WIN32)
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, kChildVar) != 0 || !v) return {};
    std::string s(v);
    std::free(v);
    return s;
#else
    const char* v = std::getenv(kChildVar);
    return v ? v : "";
#endif
}

std::string self_path() {
#if defined(_WIN32)
    char buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof buf));
    return std::string(buf, n);
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
#endif
}

void set_env(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// Runs this executable for one CApiAuth test with the child variable set to `which`; returns its exit code.
int run_child(const std::string& test, const std::string& which) {
    const std::string exe = self_path();
    if (exe.empty()) return -1;
    const std::string filter = "--gtest_filter=CApiAuth." + test;
    set_env(kChildVar, which.c_str());
    int rc = -1;
#if defined(_WIN32)
    std::string cmd = "\"" + exe + "\" " + filter;
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) {
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            rc = static_cast<int>(code);
        } else {
            TerminateProcess(pi.hProcess, 99);
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
#else
    const pid_t pid = fork();
    if (pid == 0) {
        execl(exe.c_str(), exe.c_str(), filter.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status)) rc = WEXITSTATUS(status);
#endif
    set_env(kChildVar, "");
    return rc;
}

// In the parent: runs the child for this test and expects it to pass. In the child: true (run the case).
bool as_child(const char* test, const char* which) {
    const std::string c = child_case();
    if (!c.empty()) return c == which;
    EXPECT_EQ(run_child(test, which), 0) << "child case " << which << " failed (its output is above)";
    return false;
}

void login(svkt_test::Consumer& c, uint16_t port) {
    c.ping_before_hello = false;
    ASSERT_TRUE(c.connect(port));
    ASSERT_TRUE(c.expect_auth_request());
}

}  // namespace

// auth_required = 1 with no method, a non-NULL empty auth_token, a key list without a key line, a callback together
// with a fixed pair: svkt_init() succeeds and records, but no server is started.
TEST(CApiAuth, ConfigurationErrorsStartNoServer) {
    for (const char* which : {"1", "2", "5", "6"}) {
        if (!as_child("ConfigurationErrorsStartNoServer", which)) continue;
        svkt_c_auth_record rec{};
        ASSERT_EQ(svkt_c_scenario_auth_init(std::atoi(which), &rec, nullptr), 1);
        EXPECT_TRUE(svkt::is_active());
        EXPECT_EQ(svkt::stats().port, 0);
        // the library's Config holds no credential (C-only errors drop the auth settings; the others are wiped)
        const svkt::detail::Global* g = svkt::detail::G();
        ASSERT_TRUE(g);
        EXPECT_TRUE(g->cfg.auth.username.empty());
        EXPECT_TRUE(g->cfg.auth.password.empty());
        EXPECT_TRUE(g->cfg.auth.token.empty());
        EXPECT_EQ(rec.calls, 0);
    }
}

// A callback set through the C struct is called with user_data and the strings sent; svkt_stats.auth_failures.
TEST(CApiAuth, CallbackGetsUserData) {
    if (!as_child("CallbackGetsUserData", "3")) return;
    svkt_c_auth_record rec{};
    ASSERT_EQ(svkt_c_scenario_auth_init(3, &rec, nullptr), 1);
    const uint16_t port = svkt::stats().port;
    ASSERT_NE(port, 0);
    {
        svkt_test::Consumer c;
        login(c, port);
        ASSERT_EQ(c.f.auth_requests.size(), 1u);
        EXPECT_EQ(c.f.auth_requests[0].methods, std::vector<uint8_t>{1});
        ASSERT_TRUE(c.send_auth_password("c-user", "c-pass"));
        EXPECT_TRUE(c.pump_until([](const File& f) { return f.history_end; }, 15000));
        c.bye();
    }
    EXPECT_EQ(rec.calls, 1);
    EXPECT_STREQ(rec.user, "c-user");
    EXPECT_STREQ(rec.password, "c-pass");
    EXPECT_EQ(svkt_c_auth_failures(), 0u);
    {
        svkt_test::Consumer c;
        login(c, port);
        ASSERT_TRUE(c.send_auth_password("c-user", "wrong"));
        c.pump_for(5000);
        ASSERT_EQ(c.f.error_msgs.size(), 1u);
        EXPECT_EQ(c.f.error_msgs[0].code, static_cast<uint32_t>(proto::ErrorCode::AuthFailed));
        EXPECT_FALSE(c.f.has_hello);
    }
    EXPECT_EQ(rec.calls, 2);
    EXPECT_STREQ(rec.password, "wrong");
    EXPECT_EQ(svkt_c_auth_failures(), 1u);
}

// A caller built against C API 4 (struct_size ends at reserved0, garbage behind it): no authentication.
TEST(CApiAuth, OlderStructSizeHasNoAuthentication) {
    if (!as_child("OlderStructSizeHasNoAuthentication", "4")) return;
    ASSERT_EQ(svkt_c_scenario_auth_init(4, nullptr, nullptr), 1);
    const uint16_t port = svkt::stats().port;
    ASSERT_NE(port, 0);
    EXPECT_FALSE(svkt::detail::auth_enabled(svkt::detail::G()->cfg.auth));
    svkt_test::Consumer c;
    ASSERT_TRUE(c.connect(port));
    EXPECT_TRUE(c.pump_until([](const File& f) { return f.history_end; }, 15000));
    EXPECT_TRUE(c.f.auth_requests.empty());
    EXPECT_EQ(c.f.msg_types.at(0), static_cast<uint8_t>(proto::Msg::Hello));
    c.bye();
}

// A fixed token and key lines separated by '\n' (with '\r' and empty lines).
TEST(CApiAuth, TokenAndKeyLines) {
    if (!as_child("TokenAndKeyLines", "7")) return;
    svkt::auth::Key32 seed_a{}, seed_b{}, pk_a{}, pk_b{};
    for (size_t i = 0; i < 32; ++i) {
        seed_a[i] = static_cast<uint8_t>(i);
        seed_b[i] = static_cast<uint8_t>(100 + i);
    }
    svkt::auth::ed25519_public_key(seed_a, pk_a);
    svkt::auth::ed25519_public_key(seed_b, pk_b);
    const std::string lines =
        svkt::auth::format_public_key_line(pk_a, "a") + "\r\n\n" + svkt::auth::format_public_key_line(pk_b, "b");
    ASSERT_EQ(svkt_c_scenario_auth_init(7, nullptr, lines.c_str()), 1);
    const uint16_t port = svkt::stats().port;
    ASSERT_NE(port, 0);
    for (int m = 0; m < 3; ++m) {
        SCOPED_TRACE(m);
        svkt_test::Consumer c;
        login(c, port);
        ASSERT_EQ(c.f.auth_requests.size(), 1u);
        EXPECT_EQ(c.f.auth_requests[0].methods, (std::vector<uint8_t>{2, 3}));
        ASSERT_TRUE(m == 0 ? c.send_auth_token("c-token") : c.send_auth_key(m == 1 ? seed_a : seed_b));
        EXPECT_TRUE(c.pump_until([](const File& f) { return f.history_end; }, 15000));
        c.bye();
    }
}
