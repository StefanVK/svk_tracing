// Producers on another machine through ssh (ssh.hpp): endpoint parsing, the ssh command lines, the registry
// listing (parser, and the real listing commands run by this machine's shell through the stand-in ssh).
#include "scoped_env.hpp"
#include "temp_path.hpp"
#include "process.hpp"

#include <doctest/doctest.h>
#include <svkt/reader/connection.hpp>
#include <svkt/reader/platform.hpp>
#include <svkt/reader/ssh.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace svkt::reader;
namespace fs = std::filesystem;

namespace {

Announcement ann(uint64_t instance, uint32_t pid, uint16_t port, const char* name) {
    Announcement a;
    a.protocol_version = 1;
    a.tcp_port = port;
    a.pid = pid;
    a.instance_id = instance;
    a.process_name = name;
    a.host_name = "far";
    a.clock_domain_id = "d";
    return a;
}

// A registry file's bytes as the listing commands print them: 16 per line (od), or one line with dashes.
std::string hex_lines(const std::vector<uint8_t>& bytes, bool dashes = false) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (dashes) out += i ? "-" : "";
        else out += i % 16 == 0 && i ? "\n " : " ";
        out += kHex[bytes[i] >> 4];
        out += kHex[bytes[i] & 15];
    }
    return out + "\n";
}

using svkt::test::ScopedEnv;

template <class Pred>
bool wait_for(Pred p, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return p();
}

}  // namespace

TEST_CASE("ssh: endpoint parsing") {
    SshTarget t;
    uint16_t port = 7;
    REQUIRE(parse_ssh_endpoint("ssh://line3", t, port));
    CHECK(t.user.empty());
    CHECK(t.host == "line3");
    CHECK(port == 0);
    CHECK(t.destination() == "line3");
    CHECK(t.url() == "ssh://line3");

    // The port after the host is the producer's on that machine, as in "host:port" (the ssh port is ssh's business).
    REQUIRE(parse_ssh_endpoint("  ssh://op_1@cell-7.example.org:47476 ", t, port));
    CHECK(t.user == "op_1");
    CHECK(t.host == "cell-7.example.org");
    CHECK(port == 47476);
    CHECK(t.destination() == "op_1@cell-7.example.org");
    CHECK(t.url() == "ssh://op_1@cell-7.example.org");
    REQUIRE(parse_ssh_endpoint("ssh://10.0.0.5", t, port));
    CHECK(port == 0);

    CHECK(is_ssh_endpoint("ssh://x"));
    CHECK_FALSE(is_ssh_endpoint("x:22"));
    std::string err;
    // Nothing that ssh would read as an option or that a shell could act on gets through: user and host end up on
    // ssh's command line.
    for (const char* bad : {"ssh://",
                            "ssh://-oProxyCommand=calc",
                            "ssh://-v@host",
                            "ssh://user@-host",
                            "ssh://ho st",
                            "ssh://host;id",
                            "ssh://host$(id)",
                            "ssh://a@b@c",
                            "ssh://host:0",
                            "ssh://host:70000",
                            "ssh://host:22x",
                            "ssh://host/47474",
                            "ssh://host:22/47474",
                            "ssh://host/",
                            "ssh://host:1:2",
                            "ssh://user@",
                            "ssh://[::1]",
                            "ssh://h\"x",
                            "host:22",
                            "ssh:/host"}) {
        INFO(bad);
        const SshTarget before = t;
        err.clear();
        CHECK_FALSE(parse_ssh_endpoint(bad, t, port, &err));
        CHECK_FALSE(err.empty());
        CHECK(t == before);  // untouched on failure
    }

    ConnectionOptions o;
    REQUIRE(parse_endpoint("ssh://op@line3", o));
    CHECK(o.via_ssh);
    CHECK(o.ssh.destination() == "op@line3");
    CHECK(o.port == svkt::proto::kDefaultPort);  // the producer's default port on that machine
    REQUIRE(parse_endpoint("ssh://line3:47480", o));
    CHECK(o.port == 47480);
    CHECK(o.ssh.destination() == "line3");
    CHECK(Connection(o).endpoint() == "ssh://line3:47480");
    REQUIRE(parse_endpoint("10.1.2.3:5000", o));
    CHECK_FALSE(o.via_ssh);
    CHECK(o.host == "10.1.2.3");
    CHECK(o.port == 5000);
    CHECK(Connection(o).endpoint() == "10.1.2.3:5000");
    CHECK_FALSE(parse_endpoint("ssh://bad host", o, &err));
    CHECK_FALSE(parse_endpoint("", o, &err));
}

TEST_CASE("ssh: command lines") {
    SshTarget t;
    uint16_t port = 0;
    REQUIRE(parse_ssh_endpoint("ssh://op@line3:47474", t, port));
    SshOptions opt;
    opt.command = {"my ssh", "-F", "cfg file"};
    opt.connect_timeout_s = 7;
    const std::vector<std::string> a = ssh_tunnel_argv(t, opt, 50123, 47474);
    REQUIRE(a.size() > 6);
    CHECK(a[0] == "my ssh");
    CHECK(a[1] == "-F");
    CHECK(a[2] == "cfg file");
    auto has = [](const std::vector<std::string>& v, const char* s) {
        return std::find(v.begin(), v.end(), s) != v.end();
    };
    CHECK(has(a, "BatchMode=yes"));  // never asks: there is no terminal to ask on
    CHECK(has(a, "ConnectTimeout=7"));
    CHECK(has(a, "ExitOnForwardFailure=yes"));
    CHECK(has(a, "-N"));
    CHECK(has(a, "127.0.0.1:50123:127.0.0.1:47474"));  // both ends on loopback
    CHECK(has(a, "ControlPath=none"));                 // its own login: the forwarding ends with this process
    CHECK_FALSE(has(a, "-p"));                         // the ssh port is ~/.ssh/config's
    // The destination is the last argument, after "--".
    CHECK(a[a.size() - 2] == "--");
    CHECK(a.back() == "op@line3");

    opt.list_rounds = 3;
    opt.list_interval_s = 4;
    const std::vector<std::string> l = ssh_list_argv(t, opt, false);
    REQUIRE(l.size() > 3);
    CHECK(l[l.size() - 3] == "--");
    CHECK(l[l.size() - 2] == "op@line3");
    const std::string& posix = l.back();
    CHECK(posix.starts_with("sh -c '"));
    CHECK(posix.find("/tmp/svkt-registry") != std::string::npos);
    CHECK(posix.find("-lt 3") != std::string::npos);
    CHECK(posix.find("sleep 4") != std::string::npos);
    // A Windows machine's cmd.exe gets this command too while its system is unknown: nothing in it may mean
    // something to cmd (a redirection would create a file there).
    CHECK(posix.find_first_of("&|<>^%") == std::string::npos);
    CHECK_FALSE(has(l, "-N"));
    const std::string win = ssh_list_argv(t, opt, true).back();
    CHECK(win.starts_with("powershell -NoProfile -NonInteractive -EncodedCommand "));
    CHECK(win.find_first_of("&|<>^%'\"$") == std::string::npos);  // base64 only: the same for cmd.exe and PowerShell

    // A registry directory with characters the shell gives a meaning to stays one word.
    opt.registry_dir = "/tmp/it's $HOME \"here\"";
    const std::string odd = ssh_list_argv(t, opt, false).back();
    CHECK(odd.find("it'\\''s \\$HOME \\\"here\\\"") != std::string::npos);

    // Without SshOptions::command: SVKT_SSH_COMMAND, else plain "ssh".
    {
        ScopedEnv env("SVKT_SSH_COMMAND", "\"C:\\Program Files\\x\\ssh.exe\" -i  key");
        const std::vector<std::string> w = ssh_command_words(SshOptions{});
        REQUIRE(w.size() == 3);
        CHECK(w[0] == "C:\\Program Files\\x\\ssh.exe");
        CHECK(w[1] == "-i");
        CHECK(w[2] == "key");
    }
    CHECK(ssh_command_words(SshOptions{}) == std::vector<std::string>{"ssh"});
}

TEST_CASE("ssh: arguments quoted for a Windows command line") {
    using svkt::reader::detail::windows_quote_arg;
    CHECK(windows_quote_arg("plain") == "plain");
    CHECK(windows_quote_arg("") == "\"\"");
    CHECK(windows_quote_arg("two words") == "\"two words\"");
    CHECK(windows_quote_arg("C:\\dir\\file") == "C:\\dir\\file");
    CHECK(windows_quote_arg("C:\\my dir\\") == "\"C:\\my dir\\\\\"");  // backslashes before the closing quote
    CHECK(windows_quote_arg("say \"hi\"") == "\"say \\\"hi\\\"\"");    // quotes
    CHECK(windows_quote_arg("a\\\"b") == "\"a\\\\\\\"b\"");            // a backslash before a quote
}

TEST_CASE("ssh: what a failed login says, with a hint") {
    const std::string denied = ssh_error_text(
        "Warning: Permanently added 'h' (ED25519) to the list of known hosts.\r\nop@h: Permission denied "
        "(publickey).\r\n",
        255);
    CHECK(denied.find("Permission denied (publickey)") != std::string::npos);
    CHECK(denied.find("ssh-agent") != std::string::npos);
    CHECK(denied.find("Permanently added") == std::string::npos);
    CHECK(ssh_error_text("Host key verification failed.\n", 255).find("accept its key") != std::string::npos);
    CHECK(ssh_error_text("channel 2: open failed: connect failed: Connection refused\n", -1)
              .find("nothing is listening") != std::string::npos);
    CHECK(ssh_error_text("ssh: Could not resolve hostname nowhere: Name or service not known\n", 255) ==
          "ssh: Could not resolve hostname nowhere: Name or service not known");
    CHECK(ssh_error_text("Connection timed out during banner exchange\n", 255) ==
          "ssh: Connection timed out during banner exchange");
    CHECK(ssh_error_text("", 255) == "ssh failed without a message");
    CHECK(ssh_error_text("\n\n", 3).find("exit code 3") != std::string::npos);
    CHECK(ssh_last_message("Warning: Permanently added 'h' (ED25519) to the list of known hosts.\n").empty());
    CHECK(ssh_error_text(std::string(5000, 'x'), 255).size() < 400);  // bounded
    // ssh's notes are not the cause, wherever they stand: the known-hosts note, the post-quantum warning.
    const std::string pq =
        "** WARNING: connection is not using a post-quantum key exchange algorithm.\n"
        "** This session may be vulnerable to \"store now, decrypt later\" attacks.\n"
        "** The server may need to be upgraded. See https://openssh.com/pq.html\n";
    CHECK(ssh_last_message(pq).empty());
    CHECK(ssh_last_message("Warning: remote port forwarding failed for listen port 1\n" + pq).empty());
    CHECK(ssh_error_text("kex_exchange_identification: read: Connection reset\n" + pq, 255) ==
          "ssh: kex_exchange_identification: read: Connection reset");
    // The hint follows the line reported, not other text (a server's banner may say anything).
    const std::string banner = ssh_error_text(
        "Unauthorised use is forbidden. Permission denied to all others.\nConnection closed by 10.0.0.9 port 22\n",
        255);
    CHECK(banner == "ssh: Connection closed by 10.0.0.9 port 22");
    CHECK(ssh_error_text("channel 2: open failed: connect failed: Connection refused\nConnection reset by peer\n", 255)
              .find("nothing is listening") == std::string::npos);
}

TEST_CASE("ssh: registry listing parser") {
    const std::vector<uint8_t> a1 = encode_announcement(ann(0xA1, 100, 47474, "zeta"));
    const std::vector<uint8_t> a2 = encode_announcement(ann(0xA2, 200, 47475, "alpha"));
    const std::vector<uint8_t> a3 = encode_announcement(ann(0xA3, 300, 47476, "gone"));
    const std::string dump = "motd: welcome\nSVKT-REGISTRY-1 Linux\nANN\n" + hex_lines(a1) + "ANN\n" + hex_lines(a2) +
                             "ANN\n" + hex_lines(a3) + "PIDS\n/proc/1 /proc/100 /proc/200 /proc/x /proc/[0-9]*\n" +
                             "SVKT-END\n";
    {
        RegistryDumpParser p;
        CHECK_FALSE(p.seen_header());
        REQUIRE(p.feed(dump));
        CHECK(p.seen_header());
        const RemoteListing& l = p.listing();
        CHECK(l.system == "Linux");
        REQUIRE(l.producers.size() == 2);               // pid 300 is not alive there
        CHECK(l.producers[0].process_name == "alpha");  // sorted by name
        CHECK(l.producers[0].tcp_port == 47475);
        CHECK(l.producers[1].process_name == "zeta");
        CHECK(l.producers[1].instance_id == 0xA1);
        CHECK(l.producers[1].host_name == "far");
    }
    {
        // In pieces of every size, with Windows line ends: the same result; and it repeats.
        std::string crlf;
        for (const char c : dump) crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
        for (size_t step : {size_t(1), size_t(2), size_t(7), size_t(64)}) {
            RegistryDumpParser p;
            size_t listings = 0;
            const std::string twice = crlf + crlf;
            for (size_t i = 0; i < twice.size(); i += step)
                if (p.feed(std::string_view(twice).substr(i, step))) ++listings;
            CHECK(listings == 2);
            CHECK(p.listing().producers.size() == 2);
        }
    }
    {
        // The Windows form: one line of bytes with dashes, no PIDS part (dead processes are left out there).
        RegistryDumpParser p;
        REQUIRE(p.feed("SVKT-REGISTRY-1 Windows\r\nANN\r\n" + hex_lines(a3, true) + "SVKT-END\r\n"));
        CHECK(p.listing().system == "Windows");
        REQUIRE(p.listing().producers.size() == 1);
        CHECK(p.listing().producers[0].pid == 300);
    }
    {
        // An empty registry, and one whose machine has no /proc: a PIDS part without pids means none is alive.
        RegistryDumpParser p;
        REQUIRE(p.feed("SVKT-REGISTRY-1 Linux\nPIDS\n/proc/1\nSVKT-END\n"));
        CHECK(p.listing().producers.empty());
        REQUIRE(p.feed("SVKT-REGISTRY-1 Other\nANN\n" + hex_lines(a1) + "PIDS\n/proc/[0-9]*\nSVKT-END\n"));
        CHECK(p.listing().system == "Other");
        CHECK(p.listing().producers.empty());
    }
    {
        // Malformed input never gets in: bad hex, a truncated file, a huge file, text outside a listing, an
        // unfinished listing replaced by the next header.
        RegistryDumpParser p;
        std::string big = "ANN\n";
        for (int i = 0; i < 600; ++i) big += " 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n";  // 9600 bytes
        const std::vector<uint8_t> half(a1.begin(), a1.begin() + 14);
        const std::string bad = "ANN\n 53 56 4b\nSVKT-END\nSVKT-REGISTRY-1 Linux\nANN\n" + hex_lines(a2) +
                                "SVKT-REGISTRY-1 Linux\nnoise here\nANN\n zz 00\nANN\n 5 6\nANN\n 53564b54\nANN\n" +
                                hex_lines(half) + big + "ANN\n" + hex_lines(a1) + "SVKT-END\n";
        REQUIRE(p.feed(bad));
        REQUIRE(p.listing().producers.size() == 1);  // only the intact one, of the second listing
        CHECK(p.listing().producers[0].process_name == "zeta");
        // A line longer than the parser keeps: dropped, and the parser goes on.
        CHECK_FALSE(p.feed("SVKT-REGISTRY-1 Linux\nPIDS\n" + std::string(RegistryDumpParser::kMaxLine + 10, '7')));
        REQUIRE(p.feed("\nANN\n" + hex_lines(a2) + "SVKT-END\n"));
        CHECK(p.listing().producers.size() == 1);  // the pid list was unusable: not filtered by it
        // Never more than kMaxProducers entries.
        std::string many = "SVKT-REGISTRY-1 Linux\n";
        for (size_t i = 0; i < RegistryDumpParser::kMaxProducers + 50; ++i) many += "ANN\n" + hex_lines(a1);
        REQUIRE(p.feed(many + "SVKT-END\n"));
        CHECK(p.listing().producers.size() == RegistryDumpParser::kMaxProducers);
    }
}

TEST_CASE("ssh: a program that does not exist reports why") {
    svkt::reader::detail::ChildProcess c;
    std::string err;
    CHECK_FALSE(c.start({"svkt-no-such-program-xyz", "-v"}, &err));
    CHECK(err.find("svkt-no-such-program-xyz") != std::string::npos);
    CHECK_FALSE(c.running());
    RemoteListing l;
    SshOptions opt;
    opt.command = {"svkt-no-such-program-xyz"};
    SshTarget t;
    t.host = "line3";
    err.clear();
    CHECK_FALSE(SshDiscovery::list_once(t, opt, l, &err, 5000));
    CHECK(err.find("svkt-no-such-program-xyz") != std::string::npos);
}

#ifdef SVKT_FAKE_SSH_PATH
namespace {

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

}  // namespace

// The stand-in ssh runs the listing command with this machine's shell, as sshd would on the other machine: on
// Linux that is the POSIX command; on Windows the POSIX command first fails (no "sh") or runs in a POSIX layer
// (Git's sh on PATH), and the PowerShell command follows.
TEST_CASE("ssh: listing a registry with the real commands, through a stand-in ssh") {
    const svkt::test::TempPath dir("test_ssh_registry");
    fs::create_directories(dir.path());
    write_file(dir.path() / "00000000000000b1.ann", encode_announcement(ann(0xB1, current_pid(), 47474, "mine")));
    write_file(dir.path() / "00000000000000b2.ann", encode_announcement(ann(0xB2, 0x7ffffff0u, 47475, "dead")));
    write_file(dir.path() / "00000000000000b3.ann", {'j', 'u', 'n', 'k'});
    // (The directory is writable by every user of that machine: a huge file must not be sent whole, nor stall it.)
    write_file(dir.path() / "00000000000000b6.ann", std::vector<uint8_t>(size_t(1) << 20, uint8_t('x')));
    write_file(dir.path() / "notes.txt", encode_announcement(ann(0xB4, current_pid(), 47476, "not an .ann file")));
    SshTarget t;
    t.user = "op";
    t.host = "line3";
    SshOptions opt;
    opt.command = {SVKT_FAKE_SSH_PATH};
    opt.registry_dir = dir.str();
#ifdef _WIN32
    const std::string expect_system = "Windows";
#else
    const std::string expect_system = "Linux";
#endif

    SUBCASE("once") {
        RemoteListing l;
        std::string err;
        const bool ok = SshDiscovery::list_once(t, opt, l, &err, 60000);
        INFO(err);
        REQUIRE(ok);
        CHECK(l.system == expect_system);
        REQUIRE(l.producers.size() == 1);  // the dead process and the junk are left out
        CHECK(l.producers[0].process_name == "mine");
        CHECK(l.producers[0].pid == current_pid());
        CHECK(l.producers[0].instance_id == 0xB1);
        CHECK(l.producers[0].tcp_port == 47474);
    }
    SUBCASE("a listing far larger than one read of the pipe arrives whole") {
        const std::string long_name(200, 'n');
        for (uint32_t i = 0; i < 200; ++i) {
            char file[40];
            std::snprintf(file, sizeof file, "%016x.ann", 0xC000u + i);
            write_file(dir.path() / file,
                       encode_announcement(ann(0xC000u + i, current_pid(), uint16_t(48000 + i), long_name.c_str())));
        }
        RemoteListing l;
        std::string err;
        const bool ok = SshDiscovery::list_once(t, opt, l, &err, 120000);
        INFO(err);
        REQUIRE(ok);
        REQUIRE(l.producers.size() == 201);  // about 150 KiB of listing; none lost, none cut
        size_t with_long_name = 0;
        for (const Announcement& a : l.producers)
            if (a.process_name == long_name && a.tcp_port >= 48000 && a.tcp_port < 48200) ++with_long_name;
        CHECK(with_long_name == 200);
    }
    SUBCASE("kept up to date, over several logins") {
        opt.list_rounds = 2;  // two listings per login, 1 s apart
        opt.list_interval_s = 1;
        SshDiscovery d(t, opt);
        CHECK(d.status().state == SshDiscovery::State::Connecting);
        d.start();
        REQUIRE(wait_for([&] { return d.status().listings >= 1; }, 60000));
        CHECK(d.status().state == SshDiscovery::State::Listing);
        CHECK(d.status().system == expect_system);
        REQUIRE(d.producers().size() == 1);
        CHECK(d.endpoint(d.producers()[0]) == "ssh://op@line3:47474");
        // A producer that starts there appears, within the next listings (the third is from a second login).
        write_file(dir.path() / "00000000000000b5.ann", encode_announcement(ann(0xB5, current_pid(), 47477, "later")));
        REQUIRE(wait_for([&] { return d.producers().size() == 2; }, 60000));
        REQUIRE(wait_for([&] { return d.status().listings >= 3; }, 60000));
        CHECK(d.status().error.empty());
        d.stop();
    }
    SUBCASE("a login that fails is reported and retried") {
        ScopedEnv env("SVKT_FAKE_SSH", "denied");
        SshDiscovery d(t, opt);
        d.start();
        REQUIRE(wait_for([&] { return d.status().state == SshDiscovery::State::Failed; }, 30000));
        CHECK(d.status().error.find("Permission denied") != std::string::npos);
        CHECK(d.producers().empty());
        const auto t0 = std::chrono::steady_clock::now();
        d.stop();  // also while it waits to retry
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    }
    std::error_code ec;
    fs::remove_all(dir.path(), ec);
}

// A listing command that hangs on the other machine after a first listing (a FIFO planted in its registry blocks
// `od`) must not leave that listing standing as current: the login is ended and retried.
TEST_CASE("ssh: a listing that falls silent is ended and reported") {
    ScopedEnv env("SVKT_FAKE_SSH", "stall");
    SshTarget t;
    t.host = "line3";
    SshOptions opt;
    opt.command = {SVKT_FAKE_SSH_PATH};
    opt.list_interval_s = 1;  // silence limit: max(15 s, 3 intervals)
    SshDiscovery d(t, opt);
    d.start();
    REQUIRE(wait_for([&] { return d.status().listings >= 1; }, 30000));
    CHECK(d.status().state == SshDiscovery::State::Listing);
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(wait_for([&] { return d.status().state == SshDiscovery::State::Failed; }, 40000));
    const auto waited = std::chrono::steady_clock::now() - t0;
    CHECK(waited > std::chrono::seconds(10));  // (not before the limit)
    CHECK(d.status().error.find("stopped answering") != std::string::npos);
    const auto t1 = std::chrono::steady_clock::now();
    d.stop();
    CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::seconds(5));
}
#endif
