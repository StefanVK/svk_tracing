// SVKT reader: producers on another machine, reached through the system's ssh client.
//
// The trace stream has no authentication and no encryption, so producers listen on loopback (PROTOCOL 3). To reach
// one on another machine, the consumer runs `ssh` as a child process:
//   * a tunnel per connection (`ssh -N -L`), started and stopped by Connection for an "ssh://" endpoint;
//   * a listing of the machine's producers (SshDiscovery): its registry directory (PROTOCOL 7.2) read by a small
//     shell command over the same login, so nothing has to be installed there.
// ssh is run as it is installed: the user's ~/.ssh/config, keys, agent, known hosts and jump hosts apply. It runs
// without a terminal (BatchMode), so it cannot ask for a password, a key's passphrase or an unknown host key:
// authentication must work unattended (a key in ssh-agent, or one without a passphrase).
#pragma once

#include <svkt/reader/discovery.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace svkt::reader {

// Where ssh logs in: "ssh://[user@]host". Anything else about the login (another ssh port, the key, a jump host)
// belongs to that host's entry in ~/.ssh/config, whose Host name can be given here as the host.
struct SshTarget {
    std::string user;  // empty: ssh decides (~/.ssh/config, else the local user name)
    std::string host;  // host name, IPv4 address or a Host of ~/.ssh/config

    std::string destination() const { return user.empty() ? host : user + "@" + host; }  // what ssh is given
    std::string url() const { return "ssh://" + destination(); }
    bool operator==(const SshTarget&) const = default;
};

// True for text starting with "ssh://".
bool is_ssh_endpoint(std::string_view s);
// Parses "ssh://[user@]host[:port]", where port is the producer's port on that machine, as in "host:port" (not the
// ssh port); producer_port is 0 when the text has none. User and host may consist of letters, digits, '.', '_' and
// '-' only and must not start with '-' (they end up on ssh's command line). False and *err on anything else.
bool parse_ssh_endpoint(std::string_view s, SshTarget& target, uint16_t& producer_port, std::string* err = nullptr);

struct SshOptions {
    // The ssh client: the program and arguments that precede ours, e.g. {"ssh", "-F", "my_config"}. Empty: the
    // words of the environment variable SVKT_SSH_COMMAND (separated by spaces; double quotes group), else {"ssh"}.
    std::vector<std::string> command;
    int connect_timeout_s = 10;    // ssh's own ConnectTimeout
    int ready_timeout_ms = 20000;  // tunnel: how long the login may take before the connection fails
    // Listing: one login prints the registry `list_rounds` times, `list_interval_s` apart, then ends and is started
    // again. A listing whose consumer has gone thus ends by itself after at most rounds * interval seconds.
    int list_rounds = 150;
    int list_interval_s = 2;
    // Listing: the registry directory on the other machine. Empty: its default (/tmp/svkt-registry, on Windows
    // %TEMP%\svkt-registry of the login's user). For tests.
    std::string registry_dir;
};

// The command lines (exposed for tests). No shell is involved on this side: each element is one argument.
std::vector<std::string> ssh_command_words(const SshOptions& opt);
// `ssh ... -N -L 127.0.0.1:<local_port>:127.0.0.1:<remote_port> -- <destination>`
std::vector<std::string> ssh_tunnel_argv(const SshTarget& t, const SshOptions& opt, uint16_t local_port,
                                         uint16_t remote_port);
// `ssh ... -- <destination> <command>`: the command prints the registry (see parse below). windows: the command for
// a Windows machine (PowerShell) instead of a POSIX shell.
std::vector<std::string> ssh_list_argv(const SshTarget& t, const SshOptions& opt, bool windows);

// The last line of ssh's stderr that says something ("" if there is none; its "Permanently added" notes do not).
std::string_view ssh_last_message(std::string_view stderr_text);
// What ssh wrote to stderr as one line for the user, with a hint for the usual causes (no key loaded, unknown host
// key, nothing listening). exit_code: ssh's (255: its own failure), or -1.
std::string ssh_error_text(std::string_view stderr_text, int exit_code);

// One listing of a remote registry.
struct RemoteListing {
    std::string system;                   // "Linux", "Windows", or what else `uname -s` said there
    std::vector<Announcement> producers;  // of processes alive there, sorted by process name then pid
};

// Parses the output of the listing command, which arrives in pieces and repeats:
//   SVKT-REGISTRY-1 <system>
//   ANN                       (per registry file, followed by lines of its bytes as hex pairs)
//   PIDS                      (optional; followed by a line of /proc/<pid> entries: only those producers are alive)
//   SVKT-END
// Anything else is skipped, malformed files are left out; input is bounded (never more than kMaxProducers entries
// or kMaxLine bytes of one line are kept).
class RegistryDumpParser {
public:
    static constexpr size_t kMaxProducers = 1024;
    static constexpr size_t kMaxLine = 1u << 20;
    static constexpr size_t kMaxAnnouncementBytes = 4096;

    // Feeds more output. True when at least one listing was completed by it: take it with listing().
    bool feed(std::string_view text);
    // The most recently completed listing.
    const RemoteListing& listing() const { return done_; }
    // A listing header was seen at all (the command ran there).
    bool seen_header() const { return seen_header_; }

private:
    bool line(std::string_view l);  // true: this line completed a listing
    void finish_file();

    std::string partial_;  // the unfinished last line
    bool overlong_ = false;
    bool in_listing_ = false, in_file_ = false, in_pids_ = false, have_pids_ = false;
    bool seen_header_ = false;
    std::string system_;
    std::vector<uint8_t> file_;
    bool file_bad_ = false;
    std::vector<Announcement> anns_;
    std::vector<uint32_t> pids_;
    RemoteListing done_;
};

// Lists the producers of one remote machine for as long as it runs (a thread and, most of the time, one ssh login).
class SshDiscovery {
public:
    enum class State : uint8_t { Connecting, Listing, Failed };
    struct Status {
        State state = State::Connecting;
        std::string error;        // why the last attempt failed (State::Failed); retried with a growing pause
        std::string system;       // of the last listing
        uint64_t updated_ns = 0;  // consumer monotonic time of the last listing (0: none yet)
        uint64_t listings = 0;
    };

    explicit SshDiscovery(SshTarget target, SshOptions opt = {});
    ~SshDiscovery();
    SshDiscovery(const SshDiscovery&) = delete;
    SshDiscovery& operator=(const SshDiscovery&) = delete;

    void start();
    void stop();
    const SshTarget& target() const { return target_; }
    Status status() const;
    // The producers of the last listing (empty while failed).
    std::vector<Announcement> producers() const;
    // The endpoint of one of them: "ssh://[user@]host:<its port>".
    std::string endpoint(const Announcement& a) const;

    // One listing, synchronously (the CLI): false and *err if none arrived within timeout_ms.
    static bool list_once(const SshTarget& target, SshOptions opt, RemoteListing& out, std::string* err,
                          int timeout_ms = 30000);

private:
    void run();

    SshTarget target_;
    SshOptions opt_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    Status status_;
    std::vector<Announcement> producers_;
};

}  // namespace svkt::reader
