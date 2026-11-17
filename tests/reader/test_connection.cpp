// Connection against an in-test mock producer on 127.0.0.1:<ephemeral>: handshake, ping/pong offset estimation,
// requests, backpressure, busy/refused handling, model ingestion of live data.
#include "builder.hpp"
#include "net.hpp"

#include <doctest/doctest.h>
#include <svkt/reader/connection.hpp>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/platform.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

using namespace svkt::reader;
using svkt::test::Builder;
namespace P = svkt::proto;

namespace {

using Clock = std::chrono::steady_clock;

template <class Pred>
bool wait_for(Pred p, int ms) {
    auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return p();
}

// Minimal producer: listens on 127.0.0.1:0, serves one consumer.
class MockProducer {
public:
    // Silent: sends its history, then nothing at all (a dead peer). FewPongs: answers only the first two Pings.
    enum class Mode { Normal, Flood, Busy, Silent, FewPongs };
    static constexpr int64_t kOffset = 5'000'000'000;  // producer monotonic = consumer monotonic + 5 s

    explicit MockProducer(Mode mode, uint64_t flood_bytes = 0) : mode_(mode), flood_bytes_(flood_bytes) {
        net_init();
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        REQUIRE(::bind(listen_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0);
        REQUIRE(::listen(listen_, 4) == 0);
        socklen_t len = sizeof(sa);
        getsockname(listen_, reinterpret_cast<sockaddr*>(&sa), &len);
        port = ntohs(sa.sin_port);
        th_ = std::thread([this] { run(); });
    }
    ~MockProducer() {
        stop = true;
        if (th_.joinable()) th_.join();
        net::close_socket(listen_);
    }

    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> pings{0}, saves{0}, byes{0}, level{-1};
    std::atomic<uint64_t> flood_sent{0};
    std::atomic<bool> flood_done{false}, consumer_gone{false};

private:
    void send_all(net::socket_t s, const std::vector<uint8_t>& v) { net::send_all(s, v.data(), v.size(), 5000); }

    void run() {
        net::pollfd_t pf{};
        pf.fd = listen_;
        pf.events = POLLIN;
        auto deadline = Clock::now() + std::chrono::seconds(10);
        while (!stop && Clock::now() < deadline) {
            if (net::poll_fds(&pf, 1, 20) > 0) break;
        }
        if (stop || Clock::now() >= deadline) return;
        net::socket_t c = ::accept(listen_, nullptr, nullptr);
        if (c == net::kInvalid) return;
        if (mode_ == Mode::Flood) {
            int sz = 64 * 1024;
            setsockopt(c, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sz), sizeof(sz));
        }
        // Read the consumer's stream header first (as a real producer does).
        uint8_t hdr[8];
        size_t got = 0;
        while (got < 8 && !stop) {
#ifdef _WIN32
            int n = ::recv(c, reinterpret_cast<char*>(hdr + got), int(8 - got), 0);
#else
            ssize_t n = ::recv(c, hdr + got, 8 - got, 0);
#endif
            if (n <= 0) break;
            got += size_t(n);
        }
        if (got < 8 || std::memcmp(hdr, P::kStreamMagic, 4) != 0) {
            net::close_socket(c);
            return;
        }
        net::set_nonblocking(c, true);
        MessageFramer in(false);
        std::vector<uint8_t> out;
        P::write_stream_header(out, P::Role::Producer);
        Builder b;
        if (mode_ == Mode::Busy) {
            b.error(uint32_t(P::ErrorCode::Busy), "another consumer is connected");
        } else {
            uint64_t mono = monotonic_ns() + kOffset;
            b.hello(0x5151, 1.0, "mock-domain", 4242, "mock");
            b.clock(mono, mono, realtime_ns());
            b.history_begin(0);
            b.str(1, "history zone");
            b.loc(1, 1);
            b.track(1, P::TrackKind::Thread, "mock main", 1);
            for (int i = 0; i < 10; ++i)
                b.zone_msg(1, 0, 1, 0, mono - 1000000 + uint64_t(i) * 1000, mono - 1000000 + uint64_t(i) * 1000 + 500);
            b.history_end();
        }
        out.insert(out.end(), b.out.begin(), b.out.end());
        send_all(c, out);
        if (mode_ == Mode::Busy) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            net::close_socket(c);
            return;
        }
        // Flood payload: Events messages of ~64 KiB each with zones.
        std::vector<uint8_t> chunk;
        if (mode_ == Mode::Flood) {
            Builder f;
            f.begin_events(1);
            uint64_t t0 = monotonic_ns() + kOffset;
            for (int i = 0; i < 1500; ++i) f.zone(1, 0, 1, 0, t0 + uint64_t(i) * 10, t0 + uint64_t(i) * 10 + 5);
            f.end_events();
            chunk = f.out;
        }
        size_t chunk_pos = 0;
        std::vector<uint8_t> rbuf(65536);
        while (!stop) {
            net::pollfd_t p{};
            p.fd = c;
            p.events = POLLIN;
            if (mode_ == Mode::Flood && !flood_done) p.events |= POLLOUT;
            net::poll_fds(&p, 1, 10);
            if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
#ifdef _WIN32
                int n = ::recv(c, reinterpret_cast<char*>(rbuf.data()), int(rbuf.size()), 0);
#else
                ssize_t n = ::recv(c, rbuf.data(), rbuf.size(), 0);
#endif
                if (n == 0) {
                    consumer_gone = true;
                    break;
                }
                if (n > 0) {
                    in.feed(rbuf.data(), size_t(n));
                    FramedMessage m;
                    while (in.next(m)) handle(c, m);
                }
            }
            if (mode_ == Mode::Flood && !flood_done && (p.revents & POLLOUT)) {
                // Non-blocking sends: count what the kernel accepted (backpressure shows up as a plateau).
                for (int k = 0; k < 64 && !flood_done; ++k) {
#ifdef _WIN32
                    int n = ::send(c, reinterpret_cast<const char*>(chunk.data() + chunk_pos),
                                   int(chunk.size() - chunk_pos), 0);
#else
                    ssize_t n = ::send(c, chunk.data() + chunk_pos, chunk.size() - chunk_pos, MSG_NOSIGNAL);
#endif
                    if (n <= 0) break;
                    chunk_pos += size_t(n);
                    flood_sent += uint64_t(n);
                    if (chunk_pos == chunk.size()) chunk_pos = 0;
                    if (flood_sent >= flood_bytes_ && chunk_pos == 0) flood_done = true;
                }
            }
        }
        net::close_socket(c);
    }

    void handle(net::socket_t c, const FramedMessage& m) {
        struct H : DecodeHandler {
            MockProducer& p;
            net::socket_t c;
            H(MockProducer& pp, net::socket_t cc) : p(pp), c(cc) {}
            void on_ping(const PingMsg& m) override {
                ++p.pings;
                if (p.mode_ == Mode::Silent || (p.mode_ == Mode::FewPongs && p.pings.load() > 2)) return;
                Builder b;
                uint64_t mono = monotonic_ns() + kOffset;
                b.pong(m.token, m.consumer_ns, mono, mono, realtime_ns());
                p.reply(c, b.out);
            }
            void on_save_request(const SaveRequestMsg& m) override {
                ++p.saves;
                Builder b;
                b.response(m.request_id, 0, "/tmp/svkt/mock_" + std::string(m.tag) + ".svkt");
                p.reply(c, b.out);
            }
            void on_set_stream_level(uint8_t l) override { p.level = l; }
            void on_bye() override { ++p.byes; }
        } h(*this, c);
        decode_message(m.type, m.payload.data(), m.payload.size(), h);
    }
    void reply(net::socket_t c, const std::vector<uint8_t>& v) {
        // During a flood the reply must not interleave inside a partially sent chunk; tests that flood do not
        // depend on Pong timing, so replies are simply skipped then.
        if (mode_ == Mode::Flood && !flood_done) return;
        send_all(c, v);
    }

    Mode mode_;
    uint64_t flood_bytes_;
    net::socket_t listen_ = net::kInvalid;
    std::thread th_;
};

}  // namespace

TEST_CASE("connection: handshake, ping/pong offset, requests, model ingestion, bye") {
    MockProducer mock(MockProducer::Mode::Normal);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    auto conn = std::make_shared<Connection>(o);
    REQUIRE(conn->start());
    REQUIRE(wait_for([&] { return conn->status().history_done; }, 5000));
    ConnectionStatus st = conn->status();
    CHECK(st.state == ConnState::Streaming);
    CHECK(st.hello.process_name == "mock");
    CHECK(st.hello.instance_id == 0x5151);
    REQUIRE(wait_for([&] { return conn->status().offset_frozen; }, 5000));
    st = conn->status();
    CHECK(st.pongs >= 4);
    CHECK(std::llabs(st.offset_ns - MockProducer::kOffset) < 20'000'000);  // within the RTT bound (generous)
    CHECK(st.rtt_ns < 20'000'000);
    Alignment a = compute_live_alignment(st);
    CHECK(a.method == P::AlignMethod::Ping);
    CHECK(a.final);

    uint32_t rid = 0;
    REQUIRE(conn->save_request(P::SaveFormat::Native, "unit", &rid));
    REQUIRE(wait_for([&] { return mock.saves.load() == 1; }, 3000));
    std::vector<ResponseInfo> resp;
    REQUIRE(wait_for(
        [&] {
            auto r = conn->take_responses();
            resp.insert(resp.end(), r.begin(), r.end());
            return !resp.empty();
        },
        3000));
    CHECK(resp[0].request_id == rid);
    CHECK(resp[0].message.find("mock_unit") != std::string::npos);
    REQUIRE(conn->set_stream_level(2));
    REQUIRE(wait_for([&] { return mock.level.load() == 2; }, 3000));

    // The model pulls the queued batches on "its" thread.
    TraceModel m;
    m.add_connection(conn);
    REQUIRE(wait_for(
        [&] {
            m.ingest();
            return m.total_zones() == 10;
        },
        5000));
    REQUIRE(m.streams().size() == 1);
    const Stream& s = m.stream(0);
    CHECK(s.live);
    CHECK(m.any_live());
    CHECK(s.history_complete);
    CHECK(s.alignment.method == P::AlignMethod::Ping);
    CHECK(std::llabs(s.alignment.offset_ns - MockProducer::kOffset) < 20'000'000);
    // Zones recorded "1 ms ago" in producer time land about 1 ms before now on the consumer timeline.
    int64_t last = m.timeline_last();
    int64_t now = int64_t(monotonic_ns());
    CHECK(last < now);
    CHECK(now - last < 2'000'000'000);
    CHECK(mock.pings.load() >= 4);

    conn->stop(true);
    REQUIRE(wait_for([&] { return mock.byes.load() == 1; }, 3000));
    CHECK(conn->status().state == ConnState::Closed);
    m.ingest();
    CHECK_FALSE(m.stream(0).live);
    CHECK(m.sources()[0].done);
}

TEST_CASE("connection: bounded queue applies TCP backpressure; pings continue; all data arrives afterwards") {
    const uint64_t kFlood = 96ull << 20;
    MockProducer mock(MockProducer::Mode::Flood, kFlood);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    o.max_queue_bytes = 1u << 20;
    o.recv_chunk = 64 * 1024;
    Connection conn(o);
    REQUIRE(conn.start());
    // Nobody pops: the queue fills, the reader pauses, the producer's sends stall.
    REQUIRE(wait_for([&] { return conn.status().backpressure_events > 0; }, 5000));
    // Plateau: no progress while the consumer is full. The kernel buffers keep accepting for a while after the
    // reader stops (on hosted Windows CI runners still ~100-200 KB per 500 ms after 1.5 s), so wait until a
    // 500 ms window shows no progress instead of sampling once after a fixed delay.
    uint64_t sent_while_blocked = 0;
    uint64_t sent_before = 0;
    bool plateau = wait_for(
        [&] {
            sent_before = mock.flood_sent.load();
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            sent_while_blocked = mock.flood_sent.load();
            return sent_before == sent_while_blocked;
        },
        15000);
    INFO("flood_sent " << sent_before << " -> " << sent_while_blocked << " in the last 500 ms window");
    CHECK(plateau);
    CHECK(sent_while_blocked < kFlood);
    CHECK_FALSE(mock.flood_done.load());
    ConnectionStatus st = conn.status();
    CHECK(st.queue_bytes >= o.max_queue_bytes);
    CHECK(mock.pings.load() >= 4);  // heartbeat kept going while blocked
    // Drain: everything the producer sends eventually arrives, in order and intact.
    uint64_t zones = 0;
    struct Count : DecodeHandler {
        uint64_t& n;
        explicit Count(uint64_t& nn) : n(nn) {}
        void on_zone(uint64_t, const ZoneRec&) override { ++n; }
    } counter(zones);
    StreamDecoder dec(false);
    auto deadline = Clock::now() + std::chrono::seconds(60);
    uint64_t bytes = 0;
    while (Clock::now() < deadline) {
        Batch b;
        if (conn.pop_wait(b, 50)) {
            bytes += b.data.size();
            CHECK(dec.feed(b.data.data(), b.data.size(), counter));
        }
        if (mock.flood_done.load() && conn.status().queue_bytes == 0 && bytes >= mock.flood_sent.load()) break;
    }
    CHECK(mock.flood_done.load());
    CHECK(dec.finish());
    const uint64_t per_chunk = 1500;
    CHECK(zones >= 10 + per_chunk * (kFlood / (1500 * 34)));  // at least the flood's zones (approx bound)
    conn.stop(true);
}

TEST_CASE("connection: busy producer and refused connections fail cleanly") {
    {
        MockProducer mock(MockProducer::Mode::Busy);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = mock.port;
        Connection c(o);
        c.start();
        REQUIRE(wait_for(
            [&] {
                auto s = c.status();
                return s.state == ConnState::Closed || s.state == ConnState::Failed;
            },
            5000));
        CHECK(c.status().error.find("busy") != std::string::npos);
        Batch b;
        CHECK(c.pop(b));  // Error message delivered as data too
        CHECK(wait_for([&] { return c.finished(); }, 1000));
    }
    {
        // A port that nobody listens on.
        net_init();
        net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        ::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
        socklen_t len = sizeof(sa);
        getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len);
        uint16_t port = ntohs(sa.sin_port);
        net::close_socket(s);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = port;
        o.connect_timeout_ms = 4000;
        Connection c(o);
        c.start();
        REQUIRE(wait_for([&] { return c.status().state == ConnState::Failed; }, 8000));
        CHECK(c.finished());
        CHECK_FALSE(c.save_request(P::SaveFormat::Native, "x"));
    }
}

TEST_CASE("connection: a producer that goes silent times out; a stop while connecting ends 'closed'") {
    {
        MockProducer mock(MockProducer::Mode::Silent);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = mock.port;
        o.idle_timeout_ms = 400;
        Connection c(o);
        REQUIRE(c.start());
        REQUIRE(wait_for([&] { return c.status().state == ConnState::Failed; }, 5000));
        CHECK(c.status().error.find("no data from producer") != std::string::npos);
        CHECK(wait_for([&] { return c.finished() || c.status().queue_bytes > 0; }, 1000));
    }
    {
        // Normal producers keep the connection alive (ClockSync / Pong traffic) far beyond the idle timeout.
        MockProducer mock(MockProducer::Mode::Normal);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = mock.port;
        o.idle_timeout_ms = 1500;
        o.ping_interval_ms = 200;
        Connection c(o);
        REQUIRE(c.start());
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        CHECK(c.status().state == ConnState::Streaming);
        c.stop(true);
    }
    {
        // Stop during connect: never stays "connecting". (On Windows a refused loopback connect takes ~2 s.)
        net_init();
        net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        ::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
        socklen_t len = sizeof(sa);
        getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len);
        net::close_socket(s);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = ntohs(sa.sin_port);
        Connection c(o);
        c.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        c.stop(true);
        const ConnState st = c.status().state;
        CHECK((st == ConnState::Closed || st == ConnState::Failed));
        CHECK(c.finished());
    }
}

TEST_CASE("model: a provisional Ping alignment survives the end of its live source") {
    MockProducer mock(MockProducer::Mode::FewPongs);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    auto conn = std::make_shared<Connection>(o);
    REQUIRE(conn->start());
    TraceModel m;
    m.add_connection(conn);
    REQUIRE(wait_for(
        [&] {
            m.ingest();
            return m.total_zones() == 10 && conn->status().offset_valid;
        },
        5000));
    m.ingest();
    REQUIRE(m.streams().size() == 1);
    CHECK(m.stream(0).alignment.method == P::AlignMethod::Ping);
    CHECK_FALSE(conn->status().offset_frozen);
    const int64_t off = m.stream(0).alignment.offset_ns;
    conn->stop(true);
    REQUIRE(wait_for(
        [&] {
            m.ingest();
            return m.sources()[0].done;
        },
        3000));
    m.ingest();
    // Not re-placed by the realtime clocks after the fact: same method and offset, now settled.
    CHECK(m.stream(0).alignment.method == P::AlignMethod::Ping);
    CHECK(m.stream(0).alignment.offset_ns == off);
    CHECK(m.stream(0).alignment.final);
}

TEST_CASE("connection: host:port parsing") {
    std::string h;
    uint16_t p = 0;
    CHECK(parse_host_port("localhost", h, p));
    CHECK(h == "localhost");
    CHECK(p == P::kDefaultPort);
    CHECK(parse_host_port("10.0.0.1:1234", h, p));
    CHECK(h == "10.0.0.1");
    CHECK(p == 1234);
    CHECK_FALSE(parse_host_port("a:", h, p));
    CHECK_FALSE(parse_host_port("a:99999", h, p));
    CHECK_FALSE(parse_host_port("a:12x", h, p));
    CHECK_FALSE(parse_host_port("", h, p));
}

#ifdef SVKT_CLI_PATH
namespace {
// Runs a command line, returns its exit code; stdout+stderr go to `out_file`.
int run_cmd(const std::string& args, const std::string& out_file) {
    std::string cmd = std::string("\"") + SVKT_CLI_PATH + "\" " + args + " > \"" + out_file + "\" 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
    return std::system(cmd.c_str());
}
std::string slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
}  // namespace

TEST_CASE("cli: svkt capture records a live producer (with StreamAlignment) and svkt discover lists the registry") {
    MockProducer mock(MockProducer::Mode::Normal);
    const std::string out = "test_cli_capture.svkt", log = "test_cli_capture.log";
    std::remove(out.c_str());
    int rc = run_cmd("capture 127.0.0.1:" + std::to_string(mock.port) + " -o " + out + " --seconds 2", log);
    INFO(slurp(log));
    REQUIRE(rc == 0);
    CHECK(mock.byes.load() == 1);
    TraceModel m;
    std::string err;
    REQUIRE(m.load_file(out, &err));
    REQUIRE(m.streams().size() == 1);
    const Stream& s = m.stream(0);
    CHECK(s.info.process_name == "mock");
    CHECK(s.zone_count() == 10);
    CHECK(s.alignment.from_file);
    CHECK(s.alignment.method == P::AlignMethod::Ping);
    CHECK(std::llabs(s.alignment.offset_ns - MockProducer::kOffset) < 50'000'000);
    std::remove(out.c_str());
    std::remove(log.c_str());

    namespace fs = std::filesystem;
    fs::path dir = fs::path("test_cli_registry_" + std::to_string(current_pid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    Announcement a;
    a.protocol_version = 1;
    a.tcp_port = 45678;
    a.pid = current_pid();
    a.instance_id = 0xC0FFEE;
    a.process_name = "registry-proc";
    a.host_name = "here";
    {
        auto bytes = encode_announcement(a);
        std::ofstream f(dir / "0000000000c0ffee.ann", std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    rc = run_cmd("discover --seconds 1 --no-multicast --registry-dir " + dir.string(), log);
    std::string text = slurp(log);
    INFO(text);
    CHECK(rc == 0);
    CHECK(text.find("registry-proc") != std::string::npos);
    CHECK(text.find("127.0.0.1:45678") != std::string::npos);
    fs::remove_all(dir);
    std::remove(log.c_str());
}

TEST_CASE("cli: capture --seconds accepts fractions; a stream without data says why") {
    // A listener that never accepts: the TCP connection completes (backlog), but no producer header / Hello comes.
    net_init();
    net::socket_t ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    REQUIRE(::bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0);
    REQUIRE(::listen(ls, 4) == 0);
    socklen_t len = sizeof(sa);
    getsockname(ls, reinterpret_cast<sockaddr*>(&sa), &len);
    const uint16_t port = ntohs(sa.sin_port);
    const std::string out = "test_cli_fraction.svkt", log = "test_cli_fraction.log";
    const auto t0 = Clock::now();
    int rc = run_cmd("capture 127.0.0.1:" + std::to_string(port) + " -o " + out + " --seconds 1.5", log);
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
    net::close_socket(ls);
    std::string text = slurp(log);
    INFO(text);
    CHECK(rc != 0);         // exit code 1 (std::system returns a wait status on POSIX)
    CHECK(elapsed >= 1.4);  // was truncated to 1 s (and anything below 1 s meant "until Ctrl+C")
    CHECK(elapsed < 30.0);
    CHECK(text.find("no Hello before the capture ended") != std::string::npos);
    std::remove(out.c_str());
    std::remove(log.c_str());
}
#endif
