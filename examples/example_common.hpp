// Shared helpers of the SVKT examples: command-line options, Ctrl+C handling, library config.
#pragma once

#include <svkt/svkt.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace example {

struct Options {
    double seconds = 10;  // 0 = until Ctrl+C
    int port = 47474;     // svkt server base port (0 = ephemeral)
    std::string bind = "127.0.0.1";
    std::string name;       // process name (default: per example)
    std::string save;       // save a snapshot here at exit (.svkt, or .json for Chrome JSON)
    std::string save_dir;   // directory for consumer-requested saves (SaveRequest); default <temp>/svkt
    bool discovery = true;  // local registry file
    bool multicast = true;  // also announce by multicast
    bool server = true;
    // consumer authentication (any one set: required); for tests and demos: a password or token on the command
    // line is visible to other users of the machine in the process list
    std::string auth_token;     // --auth-token T
    std::string auth_password;  // --auth-password USER:PASS
    std::string auth_keys;      // --auth-keys FILE (authorized_keys style, read at each attempt)
    int cameras = 3, workers = 4, children = 3;
    // multi_process (internal)
    int child_index = -1;
    int parent_port = 0;
};

inline void usage(const char* prog, const char* extra) {
    std::printf(
        "usage: %s [--seconds N] [--port P] [--bind ADDR] [--name NAME] [--save FILE]\n"
        "          [--save-dir DIR] [--no-multicast] [--no-discovery] [--no-server]\n"
        "          [--auth-token T] [--auth-password USER:PASS] [--auth-keys FILE]%s\n"
        "  --seconds N     run time (0 = until Ctrl+C), default 10\n"
        "  --port P        svkt server base port (0 = ephemeral), default 47474\n"
        "  --bind ADDR     svkt server bind address, default 127.0.0.1 (this machine only);\n"
        "                  0.0.0.0 = every interface (not encrypted; not authenticated unless\n"
        "                  an --auth-* option is given)\n"
        "  --no-multicast  local registry file only: no multicast announcements (sent by default\n"
        "                  where the server listens; --no-discovery turns off both)\n"
        "  --save FILE     save the retained trace at exit (.json = Chrome Trace Event JSON)\n"
        "  --save-dir DIR  directory for consumer-requested saves (SaveRequest), default <temp>/svkt\n"
        "  --auth-token T, --auth-password USER:PASS, --auth-keys FILE\n"
        "                  consumers must authenticate with this token, user name and password, or\n"
        "                  an Ed25519 key listed in FILE (\"ssh-ed25519 <base64> [comment]\" lines);\n"
        "                  several may be given. For tests and demos: a token or password on the\n"
        "                  command line is visible to other users of this machine\n",
        prog, extra);
}

inline bool parse(int argc, char** argv, Options& o, const char* extra_usage = "") {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!std::strcmp(a, "--seconds")) o.seconds = std::atof(next(a));
        else if (!std::strcmp(a, "--port")) o.port = std::atoi(next(a));
        else if (!std::strcmp(a, "--bind")) o.bind = next(a);
        else if (!std::strcmp(a, "--name")) o.name = next(a);
        else if (!std::strcmp(a, "--save")) o.save = next(a);
        else if (!std::strcmp(a, "--save-dir")) o.save_dir = next(a);
        else if (!std::strcmp(a, "--no-discovery")) o.discovery = false;
        else if (!std::strcmp(a, "--no-multicast")) o.multicast = false;
        else if (!std::strcmp(a, "--no-server")) o.server = false;
        else if (!std::strcmp(a, "--auth-token")) o.auth_token = next(a);
        else if (!std::strcmp(a, "--auth-password")) {
            o.auth_password = next(a);
            const size_t colon = o.auth_password.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 == o.auth_password.size()) {
                std::fprintf(stderr, "--auth-password wants USER:PASS\n");
                std::exit(2);
            }
        } else if (!std::strcmp(a, "--auth-keys")) o.auth_keys = next(a);
        else if (!std::strcmp(a, "--cameras")) o.cameras = std::atoi(next(a));
        else if (!std::strcmp(a, "--workers")) o.workers = std::atoi(next(a));
        else if (!std::strcmp(a, "--children")) o.children = std::atoi(next(a));
        else if (!std::strcmp(a, "--child")) o.child_index = std::atoi(next(a));
        else if (!std::strcmp(a, "--parent-port")) o.parent_port = std::atoi(next(a));
        else if (!std::strcmp(a, "--help") || !std::strcmp(a, "-h")) {
            usage(argv[0], extra_usage);
            return false;
        } else {
            std::fprintf(stderr, "unknown option %s\n", a);
            usage(argv[0], extra_usage);
            std::exit(2);
        }
    }
    if (o.port < 0 || o.port > 65535) o.port = 47474;
    return true;
}

inline svkt::Config make_config(const Options& o, const std::string& default_name) {
    svkt::Config c;
    c.process_name = o.name.empty() ? default_name : o.name;
    c.enable_server = o.server;
    c.enable_discovery = o.discovery;
    c.discovery_multicast = o.multicast;
    c.port = static_cast<uint16_t>(o.port);
    c.bind_address = o.bind;
    if (!o.save_dir.empty()) c.save_directory = o.save_dir;
    c.auth.token = o.auth_token;
    if (!o.auth_password.empty()) {
        const size_t colon = o.auth_password.find(':');  // (parse() checked the form)
        c.auth.username = o.auth_password.substr(0, colon);
        c.auth.password = o.auth_password.substr(colon + 1);
    }
    c.auth.allowed_keys_file = o.auth_keys;
    c.auth.required = !o.auth_token.empty() || !o.auth_password.empty() || !o.auth_keys.empty();
    return c;
}

inline std::atomic<bool>& stop_flag() {
    static std::atomic<bool> f{false};
    return f;
}
inline void install_ctrl_c() {
    std::signal(SIGINT, [](int) { stop_flag().store(true); });
#ifdef SIGTERM
    std::signal(SIGTERM, [](int) { stop_flag().store(true); });
#endif
}

// Sleeps until the run time is over or Ctrl+C.
inline void run_for(double seconds) {
    const auto t0 = std::chrono::steady_clock::now();
    while (!stop_flag().load()) {
        if (seconds > 0 && std::chrono::steady_clock::now() - t0 >= std::chrono::duration<double>(seconds)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    stop_flag().store(true);
}

inline void print_startup(const char* what) {
    const svkt::Stats s = svkt::stats();
    if (s.port)
        std::printf("%s: svkt server listening on port %u (pid instance %016llx)\n", what, s.port,
                    static_cast<unsigned long long>(svkt::instance_id()));
    else std::printf("%s: svkt server not running\n", what);
    std::fflush(stdout);
}

inline void save_and_report(const std::string& path) {
    if (path.empty()) return;
    const bool json = path.size() >= 5 && path.compare(path.size() - 5, 5, ".json") == 0;
    const bool ok = json ? svkt::export_chrome_json(path.c_str()) : svkt::save(path.c_str());
    std::printf("%s %s\n", ok ? "saved" : "FAILED to save", path.c_str());
}

inline void print_stats() {
    const svkt::Stats s = svkt::stats();
    std::printf("events written %llu, demoted %llu, discarded %llu, streamed %llu, stream-dropped %llu, threads %u\n",
                static_cast<unsigned long long>(s.events_written), static_cast<unsigned long long>(s.events_demoted),
                static_cast<unsigned long long>(s.events_discarded), static_cast<unsigned long long>(s.events_streamed),
                static_cast<unsigned long long>(s.events_dropped_stream), s.threads);
}

}  // namespace example
