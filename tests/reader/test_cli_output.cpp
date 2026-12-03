// svkt CLI: producer-supplied text (announcements in the registry directory, names and strings in a file) reaches the
// terminal without control bytes (DESIGN section 3); capture's bounded drain passes and its orderly stop on other
// signals than Ctrl+C; convert replacing a file only once the new one is complete; info on extreme offsets; capture
// from producers that require authentication.
#include "builder.hpp"
#include "key_files.hpp"
#include "mock_producer.hpp"
#include "temp_path.hpp"
#include "net.hpp"
#include "../../tools/cli/capture_drain.hpp"

#include "svkt_gtest.hpp"
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// cli: a capture drain pass gives each connection a bounded share, also when a queue never runs empty
TEST(CliOutput, CliACaptureDrainPassGivesEachConnectionABoundedShareAlsoWhenAQueueNeverRunsEmpty) {
    using Clock = std::chrono::steady_clock;
    struct B {
        std::vector<uint8_t> data;
    };
    // Connection 0 is refilled as fast as it is popped (a producer as fast as the output); connection 1 holds
    // `left1` batches.
    int left1 = 3;
    std::vector<uint64_t> written(2, 0);
    auto pop = [&](size_t i, B& b) {
        if (i == 0) {
            b.data.assign(size_t(1) << 20, 0);
            return true;
        }
        if (left1 == 0) return false;
        --left1;
        b.data.assign(1000, 1);
        return true;
    };
    auto write = [&](size_t i, const B& b) {
        written[i] += b.data.size();
        return true;
    };
    // Byte share: 8 MiB of connection 0, then connection 1 gets its turn (before: popped until connection 0 ran
    // empty, i.e. never).
    svkt::cli::DrainResult r = svkt::cli::drain_pass<B>(2, size_t(8) << 20, std::chrono::seconds(600), pop, write);
    EXPECT_TRUE(r.any);
    EXPECT_TRUE(r.more);
    EXPECT_FALSE(r.stopped);
    EXPECT_EQ(written[0], (uint64_t(8) << 20));
    EXPECT_EQ(written[1], 3000);
    // Time share alone (no byte limit): the pass still returns.
    const auto t0 = Clock::now();
    r = svkt::cli::drain_pass<B>(1, 0, std::chrono::milliseconds(20), pop, write);
    EXPECT_TRUE(r.more);
    EXPECT_LT(Clock::now() - t0, std::chrono::seconds(30));  // hang guard
    // A share below one batch still takes one batch per connection.
    written.assign(2, 0);
    left1 = 2;
    r = svkt::cli::drain_pass<B>(2, 1, std::chrono::seconds(600), pop, write);
    EXPECT_EQ(written[0], (uint64_t(1) << 20));
    EXPECT_EQ(written[1], 1000);
    // Finite queues (the final drain after the connections ended): passes until none takes anything deliver all.
    int left0 = 20;
    left1 = 7;
    written.assign(2, 0);
    auto pop_finite = [&](size_t i, B& b) {
        int& left = i == 0 ? left0 : left1;
        if (left == 0) return false;
        --left;
        b.data.assign(size_t(1) << 20, 0);
        return true;
    };
    int passes = 0;
    while (passes < 100) {
        ++passes;
        r = svkt::cli::drain_pass<B>(2, size_t(4) << 20, std::chrono::seconds(600), pop_finite, write);
        if (!r.any || r.stopped) break;
    }
    EXPECT_EQ(written[0], (uint64_t(20) << 20));
    EXPECT_EQ(written[1], (uint64_t(7) << 20));
    EXPECT_EQ(passes, 6);  // 5 passes with data (20 / 4), one that finds the queues empty
    // A refused write ends the pass at once.
    left0 = 5;
    r = svkt::cli::drain_pass<B>(2, 0, Clock::duration::zero(), pop_finite, [](size_t, const B&) { return false; });
    EXPECT_TRUE(r.stopped);
    EXPECT_EQ(left0, 4);
}

#ifdef SVKT_CLI_PATH
namespace {

using svkt::test::Builder;
namespace P = svkt::proto;

// Runs the CLI with `args` (UTF-8), stdout+stderr to `out_file`; returns the exit code.
int run_cli(const std::string& args, const svkt::test::TempPath& out_file) {
    std::string cmd = std::string("\"") + SVKT_CLI_PATH + "\" " + args + " > \"" + out_file.str() + "\" 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
    return svkt::test::run_utf8(cmd);
}

// No C0 control byte other than the line ends of the output itself, no DEL, no UTF-8 encoded C1 control.
bool terminal_safe(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '\n' || c == '\r') continue;
        if (c < 0x20 || c == 0x7f) return false;
        if (c == 0xc2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x80 &&
            static_cast<unsigned char>(s[i + 1]) <= 0x9f)
            return false;
    }
    return true;
}

constexpr uint16_t kWarn = P::severity_to_flags(P::Severity::Warning);

using svkt::reader::net::socket_t;

// A producer for one consumer on 127.0.0.1:<ephemeral>: Hello, a clock sample, kZones zones, then Pongs to the
// consumer's Pings until it leaves.
class StandInProducer {
public:
    static constexpr int kZones = 50;

    StandInProducer() {
        svkt::reader::net_init();
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::bind(listen_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0));
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::listen(listen_, 4), 0));
        socklen_t len = sizeof(sa);
        getsockname(listen_, reinterpret_cast<sockaddr*>(&sa), &len);
        port = ntohs(sa.sin_port);
        th_ = std::thread([this] { run(); });
    }
    ~StandInProducer() {
        stop = true;
        if (th_.joinable()) th_.join();
        svkt::reader::net::close_socket(listen_);
    }
    StandInProducer(const StandInProducer&) = delete;
    StandInProducer& operator=(const StandInProducer&) = delete;

    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> pings{0};

private:
    static int recv_some(socket_t c, uint8_t* p, size_t n) {
        return static_cast<int>(::recv(c, reinterpret_cast<char*>(p), static_cast<int>(n), 0));
    }
    void run() {
        namespace net = svkt::reader::net;
        using Clock = std::chrono::steady_clock;
        net::pollfd_t pf{};
        pf.fd = listen_;
        pf.events = POLLIN;
        const auto deadline = Clock::now() + std::chrono::seconds(30);
        while (!stop && Clock::now() < deadline && net::poll_fds(&pf, 1, 20) <= 0) {
        }
        if (stop || Clock::now() >= deadline) return;
        const socket_t c = ::accept(listen_, nullptr, nullptr);
        if (c == net::kInvalid) return;
        uint8_t hdr[8];
        size_t got = 0;
        while (got < 8) {
            const int n = recv_some(c, hdr + got, 8 - got);
            if (n <= 0) break;
            got += size_t(n);
        }
        if (got == 8) {
            std::vector<uint8_t> out;
            P::write_stream_header(out, P::Role::Producer);
            Builder b;
            const uint64_t mono = svkt::reader::monotonic_ns();
            b.hello(0x5157, 1.0, "stand-in-domain", 4343, "stand-in");
            b.clock(mono, mono, svkt::reader::realtime_ns());
            b.str(1, "stand-in zone");
            b.loc(1, 1);
            b.track(1, P::TrackKind::Thread, "stand-in main", 1);
            for (int i = 0; i < kZones; ++i)
                b.zone_msg(1, 0, 1, 0, mono + uint64_t(i) * 1000, mono + uint64_t(i) * 1000 + 500);
            out.insert(out.end(), b.out.begin(), b.out.end());
            net::send_all(c, out.data(), out.size(), 5000);
            svkt::reader::MessageFramer in(false);
            std::vector<uint8_t> rbuf(65536);
            while (!stop) {
                net::pollfd_t p{};
                p.fd = c;
                p.events = POLLIN;
                if (net::poll_fds(&p, 1, 20) <= 0) continue;
                const int n = recv_some(c, rbuf.data(), rbuf.size());
                if (n <= 0) break;  // the consumer closed (after its Bye)
                in.feed(rbuf.data(), size_t(n));
                svkt::reader::FramedMessage m;
                while (in.next(m)) {
                    struct H : svkt::reader::DecodeHandler {
                        StandInProducer& self;
                        socket_t c;
                        H(StandInProducer& s, socket_t cc) : self(s), c(cc) {}
                        void on_ping(const svkt::reader::PingMsg& pm) override {
                            ++self.pings;
                            Builder r;
                            const uint64_t now = svkt::reader::monotonic_ns();
                            r.pong(pm.token, pm.consumer_ns, now, now, svkt::reader::realtime_ns());
                            svkt::reader::net::send_all(c, r.out.data(), r.out.size(), 5000);
                        }
                    } h(*this, c);
                    svkt::reader::decode_message(m.type, m.payload.data(), m.payload.size(), h);
                }
            }
        }
        net::close_socket(c);
    }

    socket_t listen_ = svkt::reader::net::kInvalid;
    std::thread th_;
};

// The CLI as a child process (stdout + stderr to `log`) that can be sent a stop request: on POSIX a signal, on
// Windows Ctrl+Break (the child is its own console process group; Ctrl+C cannot be sent to one group only).
class CliChild {
public:
    bool start(const std::vector<std::string>& args, const svkt::test::TempPath& log) {
#ifdef _WIN32
        std::string cmd = std::string("\"") + SVKT_CLI_PATH + "\"";
        for (const std::string& a : args) cmd += " \"" + a + "\"";
        std::wstring wcmd = svkt::test::u8path(cmd).wstring();
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        log_ = CreateFileW(log.path().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log_ == INVALID_HANDLE_VALUE) return false;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = log_;
        si.hStdError = log_;
        if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE, CREATE_NEW_PROCESS_GROUP, nullptr, nullptr,
                            &si, &pi_))
            return false;
        return true;
#else
        std::vector<std::string> owned{SVKT_CLI_PATH};
        owned.insert(owned.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (std::string& a : owned) argv.push_back(a.data());
        argv.push_back(nullptr);
        const std::string& log_path = log.str();
        pid_ = ::fork();
        if (pid_ == 0) {  // only async-signal-safe calls until exec
            const int fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                ::dup2(fd, 1);
                ::dup2(fd, 2);
            }
            // (the CLI keeps a signal ignored that it was started with, e.g. when this test runs under nohup)
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            std::signal(SIGHUP, SIG_DFL);
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
        return pid_ > 0;
#endif
    }
    // false: the request could not be sent (Windows: this process has no console to send Ctrl+Break through).
    bool request_stop(int posix_signal) {
#ifdef _WIN32
        (void)posix_signal;
        return GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pi_.dwProcessId) != 0;
#else
        return ::kill(pid_, posix_signal) == 0;
#endif
    }
    // The exit code (POSIX: 128 + signal when a signal ended it), or -1 when it did not end within `ms` (then
    // killed).
    int wait(int ms) {
        int rc = -1;
#ifdef _WIN32
        if (WaitForSingleObject(pi_.hProcess, DWORD(ms)) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(pi_.hProcess, &code);
            rc = static_cast<int>(code);
        } else {
            TerminateProcess(pi_.hProcess, 1);
            WaitForSingleObject(pi_.hProcess, INFINITE);
        }
#else
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        int st = 0;
        while (true) {
            const pid_t r = ::waitpid(pid_, &st, WNOHANG);
            if (r == pid_) {
                rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
                break;
            }
            if (r < 0 || std::chrono::steady_clock::now() >= end) {
                ::kill(pid_, SIGKILL);
                ::waitpid(pid_, &st, 0);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#endif
        close();
        return rc;
    }
    ~CliChild() {
#ifdef _WIN32
        if (pi_.hProcess) {
            TerminateProcess(pi_.hProcess, 1);
            WaitForSingleObject(pi_.hProcess, INFINITE);
        }
#else
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int st = 0;
            ::waitpid(pid_, &st, 0);
        }
#endif
        close();
    }

private:
    void close() {
#ifdef _WIN32
        if (pi_.hProcess) CloseHandle(pi_.hProcess);
        if (pi_.hThread) CloseHandle(pi_.hThread);
        pi_ = PROCESS_INFORMATION{};
        if (log_ != INVALID_HANDLE_VALUE) CloseHandle(log_);
        log_ = INVALID_HANDLE_VALUE;
#else
        pid_ = -1;
#endif
    }
#ifdef _WIN32
    PROCESS_INFORMATION pi_{};
    HANDLE log_ = INVALID_HANDLE_VALUE;
#else
    pid_t pid_ = -1;
#endif
};

}  // namespace

// cli: discover prints announcement names without control bytes
TEST(CliOutput, CliDiscoverPrintsAnnouncementNamesWithoutControlBytes) {
    namespace fs = std::filesystem;
    const svkt::test::TempPath tmp_dir("test_cli_ctl_registry"), tmp_log("test_cli_ctl_registry.log");
    fs::create_directories(tmp_dir.path());
    svkt::reader::Announcement a;
    a.protocol_version = 1;
    a.tcp_port = 45680;
    a.pid = svkt::reader::current_pid();
    a.instance_id = 0xC0FFF0;
    a.process_name = "ev\x1b]0;owned\x07il\x7f";  // OSC "set window title", BEL, DEL
    a.host_name =
        "ho\x1b[2J\xc2\x9b"
        "31mst\t\xc3\xa4";  // "clear screen", C1 CSI, tab; a real UTF-8 letter stays
    {
        const auto bytes = svkt::reader::encode_announcement(a);
        std::ofstream f(tmp_dir.path() / "0000000000c0fff0.ann", std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    const int rc = run_cli("discover --seconds 1 --no-multicast --registry-dir \"" + tmp_dir.str() + "\"", tmp_log);
    const std::string text = svkt::test::read_file(tmp_log.path());
    SCOPED_TRACE(text);
    EXPECT_EQ(rc, 0);
    EXPECT_TRUE(terminal_safe(text));
    EXPECT_NE(text.find("ev?]0;owned?il?"), std::string::npos);
    EXPECT_NE(text.find("ho?[2J?31mst \xc3\xa4"), std::string::npos);
    EXPECT_NE(text.find("127.0.0.1:45680"), std::string::npos);
}

// cli: info prints names and strings of a file without control bytes
TEST(CliOutput, CliInfoPrintsNamesAndStringsOfAFileWithoutControlBytes) {
    Builder b;
    b.hello(7, 1.0, "dom\x1b[1m", 4321, "proc\x1b[31m\nname");
    b.system_info({{"cpu\x1b", "fast\r\x1b[Kcpu"}});
    b.clock(1000, 1000, 1700000000000000000ull);
    b.str(1, "zo\x1b[5mne");
    b.loc(1, 1);
    b.track(100, P::TrackKind::Thread, "thr\x1b[0m\x07", 1);
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 10000, 20000, {}, {}, kWarn);
    b.message(15000, "msg\x1b[2J\nline2", 0, 1, kWarn);
    b.end_events();
    const std::vector<uint8_t> image = b.file_image();
    const svkt::test::TempPath tmp_file("test_cli_ctl.svkt"), tmp_log("test_cli_ctl.log");
    {
        std::ofstream f(tmp_file.path(), std::ios::binary);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const int rc = run_cli("info \"" + tmp_file.str() + "\" --tracks --severity warning", tmp_log);
    const std::string text = svkt::test::read_file(tmp_log.path());
    SCOPED_TRACE(text);
    EXPECT_EQ(rc, 0);
    EXPECT_TRUE(terminal_safe(text));
    EXPECT_NE(text.find("proc?[31m name"), std::string::npos);  // process name (stream line)
    EXPECT_NE(text.find("dom?[1m"), std::string::npos);         // clock domain
    EXPECT_NE(text.find("cpu?: fast ?[Kcpu"), std::string::npos);
    EXPECT_NE(text.find("thr?[0m?"), std::string::npos);  // track listing and severity listing
    EXPECT_NE(text.find("zo?[5mne"), std::string::npos);
    EXPECT_NE(text.find("msg?[2J line2"), std::string::npos);
}

// The orderly end of a capture (queued data written, StreamAlignment per stream, file closed, exit code 0) also on
// other stop requests than Ctrl+C: before, SIGTERM (timeout, kill, service managers), SIGHUP (the ssh session or
// terminal closes) and Ctrl+Break ended the process at once and lost the buffered data and every StreamAlignment.
// cli: capture ends in order on SIGTERM / SIGHUP / SIGINT (Windows: Ctrl+Break)
TEST(CliOutput, CliCaptureEndsInOrderOnSIGTERMSIGHUPSIGINTWindowsCtrlBreak) {
#ifdef _WIN32
    const std::vector<std::pair<int, const char*>> requests = {{0, "ctrl-break"}};
#else
    const std::vector<std::pair<int, const char*>> requests = {
        {SIGTERM, "sigterm"}, {SIGHUP, "sighup"}, {SIGINT, "sigint"}};
#endif
    for (const auto& req : requests) {
        const int sig = req.first;
        const char* const name = req.second;  // (no structured binding: CAPTURE captures it in a lambda)
        SCOPED_TRACE(::testing::Message() << "name = " << name);
        StandInProducer producer;
        const svkt::test::TempPath tmp_out(std::string("test_cli_stop_") + name + ".svkt"),
            tmp_log(std::string("test_cli_stop_") + name + ".log");
        CliChild child;
        ASSERT_TRUE(
            child.start({"capture", "127.0.0.1:" + std::to_string(producer.port), "-o", tmp_out.str()}, tmp_log));
        // Streaming: the consumer has the Hello and pings (its first pings come quickly, a few ms apart).
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (producer.pings.load() < 3 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ASSERT_GE(producer.pings.load(), 3);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the zones have long been popped
        if (!child.request_stop(sig)) {
            SVKT_NOTE("no console to send Ctrl+Break through: skipped");
            continue;
        }
        const int rc = child.wait(60000);
        const std::string text = svkt::test::read_file(tmp_log.path());
        SCOPED_TRACE(text);
        EXPECT_EQ(rc, 0);
        EXPECT_NE(text.find("alignment ping"), std::string::npos);
        svkt::reader::TraceModel m;
        std::string err;
        ASSERT_TRUE(m.load_file(tmp_out.str(), &err));
        EXPECT_TRUE(err.empty());
        ASSERT_EQ(m.streams().size(), 1);
        EXPECT_EQ(m.stream(0).zone_count(), StandInProducer::kZones);
        EXPECT_TRUE(m.stream(0).alignment.from_file);
    }
}

// Offsets from a file can be anything: INT64_MIN as a StreamAlignment or TimeOffset (formatting negated it), and
// streams saturated to opposite ends of the timeline (span, severity times and the LOD sweep subtracted them).
// cli: info on streams with extreme offsets prints saturated spans, not wrapped ones
TEST(CliOutput, CliInfoOnStreamsWithExtremeOffsetsPrintsSaturatedSpansNotWrappedOnes) {
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min(), kMax = std::numeric_limits<int64_t>::max();
    Builder b0;
    b0.hello(1, 1.0, "domain-a", 11, "low");
    b0.clock(1000, 1000, 1700000000000000000ull);
    b0.str(1, "zone a");
    b0.loc(1, 1);
    b0.track(100, P::TrackKind::Thread, "a", 1);
    b0.zone_msg(100, 0, 1, 0, 10000, 20000, kWarn);
    b0.stream_alignment(uint8_t(P::AlignMethod::Ping), kMin, 0);  // timeline = local - INT64_MIN: the top end
    Builder b1;
    b1.hello(2, 1.0, "domain-b", 12, "high");
    b1.clock(1000, 1000, 1700000000000000000ull);
    b1.str(1, "zone b");
    b1.loc(1, 1);
    b1.track(200, P::TrackKind::Thread, "b", 1);
    b1.zone_msg(200, 0, 1, 0, 10000, 20000, kWarn);
    b1.stream_alignment(uint8_t(P::AlignMethod::Ping), kMax, 0);  // the bottom end
    b1.time_offset(kMin);
    Builder b2;  // no offset: its warning is listed at +(10000 - INT64_MIN) from the start
    b2.hello(3, 1.0, "domain-c", 13, "mid");
    b2.clock(1000, 1000, 1700000000000000000ull);
    b2.str(1, "zone c");
    b2.loc(1, 1);
    b2.track(300, P::TrackKind::Thread, "c", 1);
    b2.zone_msg(300, 0, 1, 0, 10000, 20000, kWarn);
    b2.stream_alignment(uint8_t(P::AlignMethod::Ping), 0, 0);
    std::vector<uint8_t> image = b0.file_image(0);
    b1.append_to_file(image, 1);
    b2.append_to_file(image, 2);
    const svkt::test::TempPath tmp_file("test_cli_extreme.svkt"), tmp_log("test_cli_extreme.log");
    {
        std::ofstream f(tmp_file.path(), std::ios::binary);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const int rc = run_cli("info \"" + tmp_file.str() + "\" --severity warning --bench", tmp_log);
    const std::string text = svkt::test::read_file(tmp_log.path());
    SCOPED_TRACE(text);
    EXPECT_EQ(rc, 0);
    const size_t span = text.find("timeline span: ");
    ASSERT_NE(span, std::string::npos);
    EXPECT_EQ(text.compare(span, 22, "timeline span: 9223372"), 0);  // INT64_MAX ns (was -1 ns: wrapped)
    EXPECT_NE(text.find("offset -9223372036.855 s"), std::string::npos);
    EXPECT_NE(text.find("user offset -9223372036.855 s"), std::string::npos);
    EXPECT_NE(text.find(" +9223372036.855 s  stream 2"), std::string::npos);  // saturated (was negative: wrapped)
    EXPECT_EQ(text.find("+-"), std::string::npos);
    EXPECT_NE(text.find("LOD sweep"), std::string::npos);
}

namespace {
// The CLI's environment for the authentication tests: no SVKT_AUTH_* variable, and a configuration directory (the
// default key file's) in an empty temporary directory.
struct CliAuthEnv {
    svkt::test::TempPath config{"test_cli_auth_config"};
    svkt::test::EnvOverride user{"SVKT_AUTH_USER", ""}, password{"SVKT_AUTH_PASSWORD", ""},
        token{"SVKT_AUTH_TOKEN", ""}, key{"SVKT_AUTH_KEY", ""};
#ifdef _WIN32
    svkt::test::EnvOverride appdata{"APPDATA", config.str()};
#else
    svkt::test::EnvOverride xdg{"XDG_CONFIG_HOME", config.str()}, home{"HOME", config.str()};
#endif
};

svkt::test::MockProducer::Auth token_auth() {
    svkt::test::MockProducer::Auth a;
    a.require = true;
    a.methods = {uint8_t(P::AuthMethod::Token)};
    a.token = "s3cret";
    return a;
}

std::string capture_args(const svkt::test::MockProducer& mock, const svkt::test::TempPath& out) {
    return "capture 127.0.0.1:" + std::to_string(mock.port) + " -o \"" + out.str() + "\" --seconds 1.5";
}

size_t zones_in(const svkt::test::TempPath& file) {
    svkt::reader::TraceModel m;
    std::string err;
    if (!m.load_file(file.str(), &err) || m.streams().size() != 1) return 0;
    return m.stream(0).zone_count();
}
}  // namespace

// cli: the usage lists the authentication options
TEST(CliOutput, CliUsageListsTheAuthenticationOptions) {
    const svkt::test::TempPath tmp_log("test_cli_auth_usage.log");
    EXPECT_EQ(run_cli("--help", tmp_log), 0);
    const std::string text = svkt::test::read_file(tmp_log.path());
    for (const char* o : {"--auth-user NAME", "--auth-password-stdin", "--auth-token-stdin", "--auth-key FILE",
                          "--auth-method NAME", "--auth-allow-cleartext"})
        EXPECT_NE(text.find(o), std::string::npos) << o;
}

// cli: capture from a producer that requires a token: from the environment or stdin it captures; without it the
// stream line says what to set; a wrong token and a busy producer leave an existing output file unchanged
TEST(CliOutput, CliCaptureFromAProducerThatRequiresAToken) {
    const CliAuthEnv env;
    svkt::test::MockProducer mock(svkt::test::MockProducer::Mode::Normal, 0, token_auth());
    const svkt::test::TempPath out("test_cli_auth_token.svkt"), log("test_cli_auth_token.log");
    {
        const int rc = run_cli(capture_args(mock, out), log);
        const std::string text = svkt::test::read_file(log.path());
        SCOPED_TRACE(text);
        EXPECT_NE(rc, 0);
        EXPECT_NE(text.find("the producer requires authentication (token); no credentials for it are set; set "
                            "$SVKT_AUTH_TOKEN / --auth-token-stdin"),
                  std::string::npos);
        EXPECT_EQ(mock.auth_responses.load(), 0);
    }
    {
        const svkt::test::EnvOverride token("SVKT_AUTH_TOKEN", "s3cret");
        const int rc = run_cli(capture_args(mock, out), log);
        const std::string text = svkt::test::read_file(log.path());
        SCOPED_TRACE(text);
        EXPECT_EQ(rc, 0);
        EXPECT_EQ(text.find("s3cret"), std::string::npos);  // never printed
        EXPECT_EQ(zones_in(out), 10u);
    }
    {
        const svkt::test::TempPath secret("test_cli_auth_token_stdin.txt");
        {
            std::ofstream f(secret.path(), std::ios::binary);
            f << "s3cret\n";
        }
        std::filesystem::remove(out.path());
        const int rc = run_cli(capture_args(mock, out) + " --auth-token-stdin < \"" + secret.str() + "\"", log);
        SCOPED_TRACE(svkt::test::read_file(log.path()));
        EXPECT_EQ(rc, 0);
        EXPECT_EQ(zones_in(out), 10u);
    }
    // A wrong token: the existing output stays as it was.
    {
        const std::string before = svkt::test::read_file(out.path());
        const svkt::test::EnvOverride token("SVKT_AUTH_TOKEN", "wrong");
        const int rc = run_cli(capture_args(mock, out), log);
        const std::string text = svkt::test::read_file(log.path());
        SCOPED_TRACE(text);
        EXPECT_NE(rc, 0);
        EXPECT_NE(text.find("no data (authentication failed (token))"), std::string::npos);
        EXPECT_NE(text.find("left unchanged"), std::string::npos);
        EXPECT_EQ(svkt::test::read_file(out.path()), before);
    }
    // A producer that is busy after the authentication: the same.
    {
        svkt::test::MockProducer busy(svkt::test::MockProducer::Mode::Busy, 0, token_auth());
        const std::string before = svkt::test::read_file(out.path());
        const svkt::test::EnvOverride token("SVKT_AUTH_TOKEN", "s3cret");
        const int rc = run_cli(capture_args(busy, out), log);
        const std::string text = svkt::test::read_file(log.path());
        SCOPED_TRACE(text);
        EXPECT_NE(rc, 0);
        EXPECT_NE(text.find("producer busy"), std::string::npos);
        EXPECT_EQ(svkt::test::read_file(out.path()), before);
    }
}

// cli: a refused key falls back to the password (SVKT_AUTH_KEY, SVKT_AUTH_USER, SVKT_AUTH_PASSWORD), and the capture
// has the data
TEST(CliOutput, CliCaptureKeyRefusedThenPasswordAccepted) {
    const CliAuthEnv env;
    const svkt::test::TempPath key_file("test_cli_auth_key");
    {
        const std::string text = svkt::test::openssh_key_file(svkt::test::test_seed(0x31));
        std::ofstream f(key_file.path(), std::ios::binary);
        f.write(text.data(), std::streamsize(text.size()));
    }
    svkt::auth::Key32 other{};
    svkt::auth::ed25519_public_key(svkt::test::test_seed(0x32), other);
    svkt::test::MockProducer::Auth a;
    a.require = true;
    a.methods = {uint8_t(P::AuthMethod::Password), uint8_t(P::AuthMethod::Ed25519)};
    a.user = "op";
    a.password = "pw";
    a.keys = {other};
    svkt::test::MockProducer mock(svkt::test::MockProducer::Mode::Normal, 0, a);
    const svkt::test::TempPath out("test_cli_auth_fallback.svkt"), log("test_cli_auth_fallback.log");
    const svkt::test::EnvOverride k("SVKT_AUTH_KEY", key_file.str()), u("SVKT_AUTH_USER", "op"),
        p("SVKT_AUTH_PASSWORD", "pw");
    const int rc = run_cli(capture_args(mock, out), log);
    SCOPED_TRACE(svkt::test::read_file(log.path()));
    EXPECT_EQ(rc, 0);
    EXPECT_EQ(mock.connections.load(), 2);
    EXPECT_EQ(zones_in(out), 10u);
}
#endif
