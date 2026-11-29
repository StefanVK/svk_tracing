// Connection against an in-test mock producer on 127.0.0.1:<ephemeral>: handshake, ping/pong offset estimation,
// requests, backpressure, busy/refused handling, model ingestion of live data.
#include "builder.hpp"
#include "scoped_env.hpp"
#include "temp_path.hpp"
#include "net.hpp"
#include "../client/perf_gate.hpp"  // SVKT_PERF_EXPECT_*

#include "svkt_gtest.hpp"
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
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::bind(listen_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0));
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::listen(listen_, 4), 0));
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

// connection: handshake, ping/pong offset, requests, model ingestion, bye
TEST(ConnectionPerf, HandshakePingPongOffsetRequestsModelIngestionBye) {
    const int64_t t_start = int64_t(monotonic_ns());
    MockProducer mock(MockProducer::Mode::Normal);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    auto conn = std::make_shared<Connection>(o);
    ASSERT_TRUE(conn->start());
    ASSERT_TRUE(wait_for([&] { return conn->status().history_done; }, 5000));
    ConnectionStatus st = conn->status();
    EXPECT_EQ(st.state, ConnState::Streaming);
    EXPECT_EQ(st.hello.process_name, "mock");
    EXPECT_EQ(st.hello.instance_id, 0x5151);
    ASSERT_TRUE(wait_for([&] { return conn->status().offset_frozen; }, 5000));
    st = conn->status();
    EXPECT_GE(st.pongs, 4);
    // The mock answers between the Ping's send and the Pong's receipt (one clock: its monotonic + kOffset), so the
    // estimate (Pong time - midpoint) is off by at most half the round trip, however long that took (+1 us of
    // rounding).
    SCOPED_TRACE(::testing::Message() << "st.rtt_ns = " << st.rtt_ns);
    EXPECT_LE(std::llabs(st.offset_ns - MockProducer::kOffset), int64_t(st.rtt_ns / 2) + 1000);
    // The best round trip on loopback: a wall-time gate (a loaded machine was seen at 20.04 ms), with a plain check
    // only against a hang.
    SVKT_PERF_EXPECT_LT(st.rtt_ns, 20'000'000u);
    EXPECT_LT(st.rtt_ns, 2'000'000'000);
    Alignment a = compute_live_alignment(st);
    EXPECT_EQ(a.method, P::AlignMethod::Ping);
    EXPECT_TRUE(a.final);

    uint32_t rid = 0;
    ASSERT_TRUE(conn->save_request(P::SaveFormat::Native, "unit", &rid));
    ASSERT_TRUE(wait_for([&] { return mock.saves.load() == 1; }, 3000));
    std::vector<ResponseInfo> resp;
    ASSERT_TRUE(wait_for(
        [&] {
            auto r = conn->take_responses();
            resp.insert(resp.end(), r.begin(), r.end());
            return !resp.empty();
        },
        3000));
    EXPECT_EQ(resp[0].request_id, rid);
    EXPECT_NE(resp[0].message.find("mock_unit"), std::string::npos);
    ASSERT_TRUE(conn->set_stream_level(2));
    ASSERT_TRUE(wait_for([&] { return mock.level.load() == 2; }, 3000));

    // The model pulls the queued batches on "its" thread.
    TraceModel m;
    m.add_connection(conn);
    ASSERT_TRUE(wait_for(
        [&] {
            m.ingest();
            return m.total_zones() == 10;
        },
        5000));
    ASSERT_EQ(m.streams().size(), 1);
    const Stream& s = m.stream(0);
    EXPECT_TRUE(s.live);
    EXPECT_TRUE(m.any_live());
    EXPECT_TRUE(s.history_complete);
    EXPECT_EQ(s.alignment.method, P::AlignMethod::Ping);
    EXPECT_LE(std::llabs(s.alignment.offset_ns - MockProducer::kOffset), int64_t(s.alignment.rtt_ns / 2) + 1000);
    // Zones recorded "1 ms ago" in producer time land about 1 ms before now on the consumer timeline: before now, and
    // no earlier than 1 ms (plus the alignment's error) before the test started the mock.
    int64_t last = m.timeline_last();
    int64_t now = int64_t(monotonic_ns());
    EXPECT_LT(last, now);
    EXPECT_GE(last, t_start - 1'000'000 - int64_t(s.alignment.rtt_ns / 2) - 1000);
    SVKT_PERF_EXPECT_LT(now - last, 2'000'000'000);
    EXPECT_GE(mock.pings.load(), 4);

    conn->stop(true);
    ASSERT_TRUE(wait_for([&] { return mock.byes.load() == 1; }, 3000));
    EXPECT_EQ(conn->status().state, ConnState::Closed);
    m.ingest();
    EXPECT_FALSE(m.stream(0).live);
    EXPECT_TRUE(m.sources()[0].done);
}

// connection: bounded queue applies TCP backpressure; pings continue; all data arrives afterwards
TEST(Connection, BoundedQueueAppliesTCPBackpressurePingsContinueAllDataArrivesAfterwards) {
    const uint64_t kFlood = 96ull << 20;
    MockProducer mock(MockProducer::Mode::Flood, kFlood);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    o.max_queue_bytes = 1u << 20;
    o.recv_chunk = 64 * 1024;
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    // Nobody pops: the queue fills, the reader pauses, the producer's sends stall.
    ASSERT_TRUE(wait_for([&] { return conn.status().backpressure_events > 0; }, 5000));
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
    SCOPED_TRACE(::testing::Message() << "flood_sent " << sent_before << " -> " << sent_while_blocked
                                      << " in the last 500 ms window");
    EXPECT_TRUE(plateau);
    EXPECT_LT(sent_while_blocked, kFlood);
    EXPECT_FALSE(mock.flood_done.load());
    ConnectionStatus st = conn.status();
    EXPECT_GE(st.queue_bytes, o.max_queue_bytes);
    EXPECT_GE(mock.pings.load(), 4);  // heartbeat kept going while blocked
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
            EXPECT_TRUE(dec.feed(b.data.data(), b.data.size(), counter));
        }
        if (mock.flood_done.load() && conn.status().queue_bytes == 0 && bytes >= mock.flood_sent.load()) break;
    }
    EXPECT_TRUE(mock.flood_done.load());
    EXPECT_TRUE(dec.finish());
    const uint64_t per_chunk = 1500;
    EXPECT_GE(zones, 10 + per_chunk * (kFlood / (1500 * 34)));  // at least the flood's zones (approx bound)
    conn.stop(true);
}

// connection: busy producer and refused connections fail cleanly
TEST(Connection, BusyProducerAndRefusedConnectionsFailCleanly) {
    {
        MockProducer mock(MockProducer::Mode::Busy);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = mock.port;
        Connection c(o);
        c.start();
        ASSERT_TRUE(wait_for(
            [&] {
                auto s = c.status();
                return s.state == ConnState::Closed || s.state == ConnState::Failed;
            },
            5000));
        EXPECT_NE(c.status().error.find("busy"), std::string::npos);
        Batch b;
        EXPECT_TRUE(c.pop(b));  // Error message delivered as data too
        EXPECT_TRUE(wait_for([&] { return c.finished(); }, 1000));
    }
    {
        // A port that nobody listens on.
        net_init();
        net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        ASSERT_EQ(::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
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
        ASSERT_TRUE(wait_for([&] { return c.status().state == ConnState::Failed; }, 8000));
        EXPECT_TRUE(c.finished());
        EXPECT_FALSE(c.save_request(P::SaveFormat::Native, "x"));
    }
}

// connection: a producer that goes silent times out; a stop while connecting ends 'closed'
TEST(Connection, AProducerThatGoesSilentTimesOutAStopWhileConnectingEndsClosed) {
    {
        MockProducer mock(MockProducer::Mode::Silent);
        ConnectionOptions o;
        o.host = "127.0.0.1";
        o.port = mock.port;
        o.idle_timeout_ms = 400;
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().state == ConnState::Failed; }, 5000));
        EXPECT_NE(c.status().error.find("no data from producer"), std::string::npos);
        EXPECT_TRUE(wait_for([&] { return c.finished() || c.status().queue_bytes > 0; }, 1000));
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
        ASSERT_TRUE(c.start());
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        EXPECT_EQ(c.status().state, ConnState::Streaming);
        c.stop(true);
    }
    {
        // Stop during connect: never stays "connecting". (On Windows a refused loopback connect takes ~2 s.)
        net_init();
        net::socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        ASSERT_EQ(::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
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
        EXPECT_TRUE((st == ConnState::Closed || st == ConnState::Failed));
        EXPECT_TRUE(c.finished());
    }
}

namespace {

// A producer that completes the handshake, then sends `count` Responses nobody asked for (id 7777) and one with id
// 4242, then Goodbye, and closes.
void serve_responses(net::socket_t listen_sock, int count, std::atomic<bool>& done) {
    net::pollfd_t pf{};
    pf.fd = listen_sock;
    pf.events = POLLIN;
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (Clock::now() < deadline && net::poll_fds(&pf, 1, 20) <= 0) {
    }
    net::socket_t c = ::accept(listen_sock, nullptr, nullptr);
    if (c == net::kInvalid) return;
    std::vector<uint8_t> out;
    P::write_stream_header(out, P::Role::Producer);
    Builder b;
    const uint64_t mono = monotonic_ns();
    b.hello(0x6161, 1.0, "mock-domain", 4243, "responder");
    b.clock(mono, mono, realtime_ns());
    b.history_begin(0);
    b.history_end();
    for (int i = 0; i < count; ++i) b.response(7777, 0, "");
    std::string long_text = "a";  // 6001 bytes; byte 4096 continues a character
    for (int i = 0; i < 3000; ++i) long_text += "\xC3\xA9";
    b.response(4241, 0, long_text);
    b.response(4242, 0, "the last one");
    b.goodbye();
    out.insert(out.end(), b.out.begin(), b.out.end());
    net::send_all(c, out.data(), out.size(), 5000);
    done = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    net::close_socket(c);
}

std::atomic<int> slow_lookups{0};

bool slow_failing_lookup(const std::string&, in_addr&) {
    ++slow_lookups;
    std::this_thread::sleep_for(std::chrono::seconds(3));  // a name service that does not answer
    return false;
}

}  // namespace

// connection: Responses nobody takes are bounded
TEST(Connection, ResponsesNobodyTakesAreBounded) {
    net_init();
    net::socket_t ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    ASSERT_EQ(::bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    ASSERT_EQ(::listen(ls, 1), 0);
    socklen_t len = sizeof(sa);
    getsockname(ls, reinterpret_cast<sockaddr*>(&sa), &len);
    constexpr int kFlood = 10000;
    std::atomic<bool> sent{false};
    std::thread producer([&] { serve_responses(ls, kFlood, sent); });
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = ntohs(sa.sin_port);
    Connection c(o);
    ASSERT_TRUE(c.start());
    ASSERT_TRUE(wait_for([&] { return c.status().goodbye; }, 10000));
    producer.join();
    net::close_socket(ls);
    const std::vector<ResponseInfo> r = c.take_responses();
    EXPECT_LE(r.size(), 1024);
    EXPECT_GE(r.size(), 512);
    ASSERT_FALSE(r.empty());
    EXPECT_EQ(r.back().request_id, 4242);  // the newest are kept
    EXPECT_EQ(r.back().message, "the last one");
    ASSERT_GE(r.size(), 2);
    EXPECT_EQ(r[r.size() - 2].request_id, 4241);
    EXPECT_EQ(r[r.size() - 2].message.size(), 4095);  // cut to 4 KiB, before the character byte 4096 is part of
    EXPECT_EQ(r[r.size() - 2].message.back(), '\xA9');
    bool logged = false;
    for (const std::string& l : c.take_log()) logged = logged || l.find("responses not taken") != std::string::npos;
    EXPECT_TRUE(logged);
    c.stop(false);
}

// connection: a stop does not wait for a host name lookup
TEST(Connection, AStopDoesNotWaitForAHostNameLookup) {
    net::resolve_hook.store(&slow_failing_lookup);
    ConnectionOptions o;
    o.host = "slow.invalid";
    o.port = 47474;
    {
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([] { return slow_lookups.load() >= 1; }, 2000));
        const auto t0 = Clock::now();
        c.stop(true);
        const auto took = Clock::now() - t0;
        EXPECT_LT(took, std::chrono::seconds(1));  // (the lookup itself takes 3 s; a hang guard, not a perf gate)
        EXPECT_EQ(c.status().state, ConnState::Closed);
        EXPECT_TRUE(c.finished());
    }
    {
        // Without a stop the failed lookup is reported as before.
        Connection c(o);
        ASSERT_TRUE(c.start());
        ASSERT_TRUE(wait_for([&] { return c.status().state == ConnState::Failed; }, 10000));
        EXPECT_NE(c.status().error.find("cannot resolve host 'slow.invalid'"), std::string::npos);
    }
    net::resolve_hook.store(nullptr);
}

// model: a provisional Ping alignment survives the end of its live source
TEST(Connection, ModelAProvisionalPingAlignmentSurvivesTheEndOfItsLiveSource) {
    MockProducer mock(MockProducer::Mode::FewPongs);
    ConnectionOptions o;
    o.host = "127.0.0.1";
    o.port = mock.port;
    auto conn = std::make_shared<Connection>(o);
    ASSERT_TRUE(conn->start());
    TraceModel m;
    m.add_connection(conn);
    ASSERT_TRUE(wait_for(
        [&] {
            m.ingest();
            return m.total_zones() == 10 && conn->status().offset_valid;
        },
        5000));
    m.ingest();
    ASSERT_EQ(m.streams().size(), 1);
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Ping);
    EXPECT_FALSE(conn->status().offset_frozen);
    const int64_t off = m.stream(0).alignment.offset_ns;
    conn->stop(true);
    ASSERT_TRUE(wait_for(
        [&] {
            m.ingest();
            return m.sources()[0].done;
        },
        3000));
    m.ingest();
    // Not re-placed by the realtime clocks after the fact: same method and offset, now settled.
    EXPECT_EQ(m.stream(0).alignment.method, P::AlignMethod::Ping);
    EXPECT_EQ(m.stream(0).alignment.offset_ns, off);
    EXPECT_TRUE(m.stream(0).alignment.final);
}

// connection: host:port parsing
TEST(Connection, HostPortParsing) {
    std::string h;
    uint16_t p = 0;
    EXPECT_TRUE(parse_host_port("localhost", h, p));
    EXPECT_EQ(h, "localhost");
    EXPECT_EQ(p, P::kDefaultPort);
    EXPECT_TRUE(parse_host_port("10.0.0.1:1234", h, p));
    EXPECT_EQ(h, "10.0.0.1");
    EXPECT_EQ(p, 1234);
    EXPECT_FALSE(parse_host_port("a:", h, p));
    EXPECT_FALSE(parse_host_port("a:99999", h, p));
    EXPECT_FALSE(parse_host_port("a:12x", h, p));
    EXPECT_FALSE(parse_host_port("", h, p));
}

#ifdef SVKT_FAKE_SSH_PATH
// "ssh://" endpoints: the connection runs ssh (here its stand-in, which relays the local port to the mock producer
// as `ssh -L` does to a producer on another machine) and connects through it.
TEST(Connection, SshTunnelStreamsAndSshEndsWithTheConnection) {
    using svkt::test::ScopedEnv;
    const svkt::test::TempPath args_file("test_ssh_args.txt");
    ConnectionOptions o;
    MockProducer mock(MockProducer::Mode::Normal);
    ScopedEnv args("SVKT_FAKE_SSH_ARGS", args_file.str());
    ASSERT_TRUE(parse_endpoint("ssh://op@line3:" + std::to_string(mock.port), o));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    auto conn = std::make_shared<Connection>(o);
    EXPECT_EQ(conn->endpoint(), "ssh://op@line3:" + std::to_string(mock.port));
    ASSERT_TRUE(conn->start());
    ASSERT_TRUE(wait_for([&] { return conn->status().history_done; }, 15000));
    ConnectionStatus st = conn->status();
    EXPECT_EQ(st.state, ConnState::Streaming);
    EXPECT_EQ(st.hello.process_name, "mock");
    ASSERT_TRUE(wait_for([&] { return conn->status().offset_frozen; }, 5000));  // pings pass the tunnel both ways
    uint32_t rid = 0;
    ASSERT_TRUE(conn->save_request(P::SaveFormat::Native, "tunnel", &rid));
    ASSERT_TRUE(wait_for([&] { return mock.saves.load() == 1; }, 3000));
    conn->stop(true);
    EXPECT_EQ(conn->status().state, ConnState::Closed);
    EXPECT_TRUE(conn->status().error.empty());
    // The Bye went through before ssh was ended (stop() waits for the producer's end to close), so both hold
    // right after stop().
    EXPECT_EQ(mock.byes.load(), 1);
    EXPECT_TRUE(mock.consumer_gone.load());
    // What ssh was asked: no prompts, both ends of the forwarding on loopback, the destination after "--".
    const std::string asked = svkt::test::read_file(args_file.path());
    SCOPED_TRACE(asked);
    EXPECT_NE(asked.find("BatchMode=yes\n"), std::string::npos);
    EXPECT_NE(asked.find("ControlPath=none\n"), std::string::npos);
    const std::string tail = ":127.0.0.1:" + std::to_string(mock.port) + "\n--\nop@line3\n";
    const size_t spec_end = asked.find(tail);
    ASSERT_NE(spec_end, std::string::npos);
    // ssh has ended with the connection: nothing listens on the tunnel's local port any more.
    const size_t spec_begin = asked.rfind("127.0.0.1:", spec_end);
    ASSERT_NE(spec_begin, std::string::npos);
    const int local_port = std::atoi(asked.c_str() + spec_begin + 10);
    ASSERT_GT(local_port, 0);
    net::socket_t probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(local_port));
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    EXPECT_NE(::connect(probe, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    net::close_socket(probe);
}

// What ssh printed during the login is not taken for the cause of a later end.
TEST(Connection, SshTunnelLoginOutputIsNotTheCauseOfALaterEnd) {
    using svkt::test::ScopedEnv;
    ConnectionOptions o;
    ScopedEnv mode("SVKT_FAKE_SSH", "banner");  // a server banner and ssh's warnings on stderr, then a normal login
    auto mock = std::make_unique<MockProducer>(MockProducer::Mode::Normal);
    ASSERT_TRUE(parse_endpoint("ssh://line3:" + std::to_string(mock->port), o));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    ASSERT_TRUE(wait_for([&] { return conn.status().history_done; }, 15000));
    mock.reset();  // the producer goes away
    ASSERT_TRUE(wait_for(
        [&] {
            const ConnState s = conn.status().state;
            return s == ConnState::Closed || s == ConnState::Failed;
        },
        15000));
    SCOPED_TRACE(conn.status().error);
    EXPECT_EQ(conn.status().state, ConnState::Closed);
    EXPECT_EQ(conn.status().error, "connection closed by producer");
}

TEST(Connection, SshTunnelALoginThatIsRefusedSaysWhy) {
    using svkt::test::ScopedEnv;
    ConnectionOptions o;
    ScopedEnv mode("SVKT_FAKE_SSH", "denied");
    ASSERT_TRUE(parse_endpoint("ssh://line3:47474", o));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    ASSERT_TRUE(wait_for([&] { return conn.status().state == ConnState::Failed; }, 15000));
    const std::string e = conn.status().error;
    EXPECT_NE(e.find("Permission denied (publickey)"), std::string::npos);
    EXPECT_NE(e.find("ssh-agent"), std::string::npos);  // the hint: ssh cannot ask for a passphrase here
    EXPECT_TRUE(conn.finished());
}

TEST(Connection, SshTunnelNoProducerOnThatPortOfTheMachine) {
    using svkt::test::ScopedEnv;
    ConnectionOptions o;
    ScopedEnv mode("SVKT_FAKE_SSH", "refused");
    ASSERT_TRUE(parse_endpoint("ssh://line3:47474", o));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    ASSERT_TRUE(wait_for([&] { return conn.finished(); }, 15000));
    SCOPED_TRACE(conn.status().error);
    EXPECT_NE(conn.status().error.find("nothing is listening"), std::string::npos);
    EXPECT_NE(conn.status().state, ConnState::Streaming);
}

// A login that hangs times out; a stop during it returns at once.
TEST(Connection, SshTunnelALoginThatHangsTimesOut) {
    using svkt::test::ScopedEnv;
    ConnectionOptions o;
    ScopedEnv mode("SVKT_FAKE_SSH", "hang");
    ASSERT_TRUE(parse_endpoint("ssh://line3:47474", o));
    o.ssh_options.command = {SVKT_FAKE_SSH_PATH};
    o.ssh_options.ready_timeout_ms = 1500;
    {
        Connection conn(o);
        ASSERT_TRUE(conn.start());
        ASSERT_TRUE(wait_for([&] { return conn.status().state == ConnState::Failed; }, 15000));
        EXPECT_NE(conn.status().error.find("ssh login took longer"), std::string::npos);
    }
    o.ssh_options.ready_timeout_ms = 60000;
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(conn.status().state, ConnState::Connecting);
    const auto t0 = Clock::now();
    conn.stop(true);
    EXPECT_LT(Clock::now() - t0, std::chrono::seconds(3));
    EXPECT_EQ(conn.status().state, ConnState::Closed);
}

TEST(Connection, SshTunnelNoSshClient) {
    ConnectionOptions o;
    ASSERT_TRUE(parse_endpoint("ssh://line3", o));
    o.ssh_options.command = {"svkt-no-such-ssh-xyz"};
    Connection conn(o);
    ASSERT_TRUE(conn.start());
    ASSERT_TRUE(wait_for([&] { return conn.status().state == ConnState::Failed; }, 5000));
    EXPECT_NE(conn.status().error.find("svkt-no-such-ssh-xyz"), std::string::npos);
}
#endif

#ifdef SVKT_CLI_PATH
namespace {
// Runs a command line (UTF-8), returns its exit code; stdout+stderr go to `out_file`.
int run_cmd(const std::string& args, const svkt::test::TempPath& out_file) {
    std::string cmd = std::string("\"") + SVKT_CLI_PATH + "\" " + args + " > \"" + out_file.str() + "\" 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
    return svkt::test::run_utf8(cmd);
}
std::string slurp(const svkt::test::TempPath& p) { return svkt::test::read_file(p.path()); }
}  // namespace

// cli: svkt capture records a live producer (with StreamAlignment) and svkt discover lists the registry
TEST(Connection, CliSvktCaptureRecordsALiveProducerWithStreamAlignmentAndSvktDiscoverListsTheRegistry) {
    MockProducer mock(MockProducer::Mode::Normal);
    const svkt::test::TempPath tmp_out("test_cli_capture.svkt"), tmp_log("test_cli_capture.log");
    const std::string& out = tmp_out.str();
    int rc = run_cmd("capture 127.0.0.1:" + std::to_string(mock.port) + " -o \"" + out + "\" --seconds 2", tmp_log);
    SCOPED_TRACE(slurp(tmp_log));
    ASSERT_EQ(rc, 0);
    // (The capture has exited; the mock's thread reads the Bye within its next poll.)
    EXPECT_TRUE(wait_for([&] { return mock.byes.load() == 1; }, 3000));
    TraceModel m;
    std::string err;
    ASSERT_TRUE(m.load_file(out, &err));
    ASSERT_EQ(m.streams().size(), 1);
    const Stream& s = m.stream(0);
    EXPECT_EQ(s.info.process_name, "mock");
    EXPECT_EQ(s.zone_count(), 10);
    EXPECT_TRUE(s.alignment.from_file);
    EXPECT_EQ(s.alignment.method, P::AlignMethod::Ping);
    EXPECT_LT(std::llabs(s.alignment.offset_ns - MockProducer::kOffset), 50'000'000);

    namespace fs = std::filesystem;
    const svkt::test::TempPath tmp_dir("test_cli_registry");
    const fs::path& dir = tmp_dir.path();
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
    rc = run_cmd("discover --seconds 1 --no-multicast --registry-dir \"" + tmp_dir.str() + "\"", tmp_log);
    std::string text = slurp(tmp_log);
    SCOPED_TRACE(text);
    EXPECT_EQ(rc, 0);
    EXPECT_NE(text.find("registry-proc"), std::string::npos);
    EXPECT_NE(text.find("127.0.0.1:45678"), std::string::npos);
    fs::remove_all(dir);
}

#ifdef SVKT_FAKE_SSH_PATH
// cli: capture through an ssh tunnel and discover --ssh (SVKT_SSH_COMMAND names the ssh client)
TEST(Connection, CliCaptureThroughAnSshTunnelAndDiscoverSshSVKTSSHCOMMANDNamesTheSshClient) {
    namespace fs = std::filesystem;
    // The stand-in ssh, as a user would name another ssh client (quoted: the path may hold spaces).
    const svkt::test::ScopedEnv ssh("SVKT_SSH_COMMAND", std::string("\"") + SVKT_FAKE_SSH_PATH + "\"");
    MockProducer mock(MockProducer::Mode::Normal);
    const svkt::test::TempPath tmp_out("test_cli_ssh.svkt"), tmp_log("test_cli_ssh.log");
    int rc = run_cmd(
        "capture ssh://op@line3:" + std::to_string(mock.port) + " -o \"" + tmp_out.str() + "\" --seconds 2", tmp_log);
    std::string text = slurp(tmp_log);
    SCOPED_TRACE(text);
    ASSERT_EQ(rc, 0);
    EXPECT_TRUE(wait_for([&] { return mock.byes.load() == 1; }, 3000));
    EXPECT_NE(text.find("ssh://op@line3:" + std::to_string(mock.port)), std::string::npos);
    TraceModel m;
    std::string err;
    ASSERT_TRUE(m.load_file(tmp_out.str(), &err));
    ASSERT_EQ(m.streams().size(), 1);
    EXPECT_EQ(m.stream(0).info.process_name, "mock");
    EXPECT_EQ(m.stream(0).zone_count(), 10);

    // discover --ssh: the registry "there" (a directory here, read by the real listing command).
    const svkt::test::TempPath tmp_dir("test_cli_ssh_registry");
    fs::create_directories(tmp_dir.path());
    Announcement a;
    a.protocol_version = 1;
    a.tcp_port = 45679;
    a.pid = current_pid();
    a.instance_id = 0xC0FFEF;
    a.process_name = "far-proc";
    a.host_name = "line3";
    {
        auto bytes = encode_announcement(a);
        std::ofstream f(tmp_dir.path() / "0000000000c0ffef.ann", std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    rc = run_cmd("discover --ssh op@line3 --registry-dir \"" + tmp_dir.str() + "\"", tmp_log);
    text = slurp(tmp_log);
    SCOPED_TRACE(text);
    EXPECT_EQ(rc, 0);
    EXPECT_NE(text.find("far-proc"), std::string::npos);
    EXPECT_NE(text.find("ssh://op@line3:45679"), std::string::npos);
    std::error_code ec;
    fs::remove_all(tmp_dir.path(), ec);

    // Addresses that would put an option on ssh's command line are refused before anything runs.
    rc = run_cmd("capture ssh://-oProxyCommand=x:47474 -o \"" + tmp_out.str() + "\"", tmp_log);
    EXPECT_NE(rc, 0);
    EXPECT_NE(slurp(tmp_log).find("bad endpoint"), std::string::npos);
    rc = run_cmd("discover --ssh -oProxyCommand=x", tmp_log);
    EXPECT_NE(rc, 0);
}
#endif

// cli: capture --seconds accepts fractions; a stream without data says why
TEST(Connection, CliCaptureSecondsAcceptsFractionsAStreamWithoutDataSaysWhy) {
    // A listener that never accepts: the TCP connection completes (backlog), but no producer header / Hello comes.
    net_init();
    net::socket_t ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    ASSERT_EQ(::bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    ASSERT_EQ(::listen(ls, 4), 0);
    socklen_t len = sizeof(sa);
    getsockname(ls, reinterpret_cast<sockaddr*>(&sa), &len);
    const uint16_t port = ntohs(sa.sin_port);
    const svkt::test::TempPath tmp_out("test_cli_fraction.svkt"), tmp_log("test_cli_fraction.log");
    const std::string& out = tmp_out.str();
    const auto t0 = Clock::now();
    int rc = run_cmd("capture 127.0.0.1:" + std::to_string(port) + " -o \"" + out + "\" --seconds 1.5", tmp_log);
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
    net::close_socket(ls);
    std::string text = slurp(tmp_log);
    SCOPED_TRACE(text);
    EXPECT_NE(rc, 0);         // exit code 1 (std::system returns a wait status on POSIX)
    EXPECT_GE(elapsed, 1.4);  // was truncated to 1 s (and anything below 1 s meant "until Ctrl+C")
    EXPECT_LT(elapsed, 30.0);
    EXPECT_NE(text.find("no Hello before the capture ended"), std::string::npos);
}
#endif
