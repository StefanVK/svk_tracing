// Test helper: a minimal SVKT producer on <address>:<ephemeral port> (127.0.0.1 by default) for the reader's
// connection and CLI tests and the viewer's headless UI tests. It serves one consumer at a time, one after the
// other, until it is destroyed: Hello, a clock sample, a history of 10 zones, then Pongs and Responses.
//
// Authentication (PROTOCOL 3.3): with Auth::require, every connection first gets the stream header and an
// AuthRequest, and its one AuthResponse is judged against Auth's credentials (refused: Error{AuthFailed}, then
// close; accepted: Hello and the rest, without a second stream header).
//
// Uses the reader's internal socket helpers (src/reader/src/net.hpp, included by its relative path); needs
// tests/common (svkt_gtest.hpp) on the include path, and links svkt::reader (and with it ws2_32 on Windows).
#pragma once

#include "builder.hpp"
#include "../../src/reader/src/net.hpp"
#include "svkt_gtest.hpp"

#include <svkt/auth.hpp>
#include <svkt/protocol.hpp>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace svkt::test {

namespace rnet = svkt::reader::net;

class MockProducer {
public:
    // Silent: sends its history, then nothing at all (a dead peer). FewPongs: answers only the first two Pings.
    // Busy: Error{Busy} instead of Hello (after a successful authentication when Auth::require).
    enum class Mode { Normal, Flood, Busy, Silent, FewPongs };
    static constexpr int64_t kOffset = 5'000'000'000;  // producer monotonic = consumer monotonic + 5 s

    struct Auth {
        bool require = false;                 // header + AuthRequest first; Hello only after an accepted AuthResponse
        std::vector<uint8_t> methods;         // the method ids the AuthRequest lists (as given: order, unknown ids)
        std::vector<uint8_t> raw_request;     // not empty: this AuthRequest payload instead of nonce + methods
        std::string user, password, token;    // accepted credentials (an empty password / token accepts nothing)
        std::vector<svkt::auth::Key32> keys;  // accepted public keys
        uint32_t error_code = 0;  // not 0: every AuthResponse is answered with this Error (and the connection closed)
        std::string error_text = "authentication failed";
        bool close_without_reply = false;  // close at once after the AuthResponse, without any answer
        int verdict_delay_ms = 0;          // wait this long before answering an AuthResponse
        int split_ms = 0;                  // > 0: the stream header, a pause, then the AuthRequest
        bool request_twice = false;        // a second AuthRequest right after the first
        bool request_after_hello = false;  // an AuthRequest after Hello (also without require)
        int require_connections = 0;       // > 0: only the first this many connections are asked (later: no auth)
        // Not 0: this Error in the same segment as the AuthRequest (as a producer's authentication timeout reads to a
        // consumer that was suspended); an AuthResponse that still arrives is counted, then the connection closes.
        uint32_t error_with_request = 0;
        uint32_t error_after_hello = 0;  // not 0: this Error right after the history (and the stream goes on)
    };
    // What the producer received in one AuthResponse.
    struct Received {
        uint8_t method = 0;
        std::string user, password, token;
        svkt::auth::Key32 public_key{};
        bool accepted = false;
    };

    // (Not `Auth auth = {}`: g++ 13 refuses a default argument of a nested class with default member initializers
    // inside the enclosing class, GCC bug 96645.)
    explicit MockProducer(Mode mode, uint64_t flood_bytes = 0) : MockProducer(mode, flood_bytes, Auth()) {}
    MockProducer(Mode mode, uint64_t flood_bytes, Auth auth, const std::string& address = "127.0.0.1",
                 int hello_delay_ms = 0)
        : mode_(mode), flood_bytes_(flood_bytes), auth_(std::move(auth)), hello_delay_ms_(hello_delay_ms) {
        svkt::reader::net_init();
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = 0;
        inet_pton(AF_INET, address.c_str(), &sa.sin_addr);
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::bind(listen_, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0));
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(::listen(listen_, 8), 0));
        socklen_t len = sizeof(sa);
        getsockname(listen_, reinterpret_cast<sockaddr*>(&sa), &len);
        port = ntohs(sa.sin_port);
        th_ = std::thread([this] { run(); });
    }
    ~MockProducer() {
        stop = true;
        if (th_.joinable()) th_.join();
        rnet::close_socket(listen_);
    }
    MockProducer(const MockProducer&) = delete;
    MockProducer& operator=(const MockProducer&) = delete;

    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> pings{0}, saves{0}, byes{0}, level{-1};
    std::atomic<uint64_t> flood_sent{0};
    std::atomic<bool> flood_done{false}, consumer_gone{false};
    std::atomic<int> connections{0};            // consumers accepted (with a valid stream header)
    std::atomic<int> auth_responses{0};         // AuthResponses received
    std::atomic<int> not_auth_first{0};         // connections whose first message was not an AuthResponse
    std::atomic<uint64_t> early_bytes{0};       // bytes received after the consumer's header and before Hello was sent
    std::atomic<int> hellos{0};                 // Hellos sent
    std::atomic<uint64_t> instance_id{0x5151};  // the instance id its Hellos carry

    std::vector<Received> received() const {
        std::lock_guard lk(mu_);
        return received_;
    }

private:
    using socket_t = rnet::socket_t;
    void send_all(socket_t s, const std::vector<uint8_t>& v) { rnet::send_all(s, v.data(), v.size(), 5000); }

    static int recv_some(socket_t c, uint8_t* p, size_t n) {
        return static_cast<int>(::recv(c, reinterpret_cast<char*>(p), static_cast<int>(n), 0));
    }
    // Reads into buf until `want` bytes are there; false on close, error, stop or after timeout_ms.
    bool read_until(socket_t c, std::vector<uint8_t>& buf, size_t want, int timeout_ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        uint8_t tmp[4096];
        while (buf.size() < want) {
            if (stop || std::chrono::steady_clock::now() >= end) return false;
            rnet::pollfd_t p{};
            p.fd = c;
            p.events = POLLIN;
            if (rnet::poll_fds(&p, 1, 10) <= 0) continue;
            const int n = recv_some(c, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && rnet::would_block(rnet::last_error())) continue;
                return false;
            }
            buf.insert(buf.end(), tmp, tmp + n);
        }
        return true;
    }

    void run() {
        rnet::pollfd_t pf{};
        pf.fd = listen_;
        pf.events = POLLIN;
        while (!stop) {
            if (rnet::poll_fds(&pf, 1, 20) <= 0) continue;
            const socket_t c = ::accept(listen_, nullptr, nullptr);
            if (c == rnet::kInvalid) continue;
            serve(c);
            rnet::close_socket(c);
        }
    }

    // Judges one AuthResponse (rest of the decoded message in m).
    bool judge(const svkt::reader::AuthResponseMsg& m, const uint8_t nonce[32]) const {
        if (std::find(auth_.methods.begin(), auth_.methods.end(), m.method) == auth_.methods.end()) return false;
        switch (static_cast<P::AuthMethod>(m.method)) {
            case P::AuthMethod::Password:
                return !auth_.password.empty() && m.username == auth_.user && m.password == auth_.password;
            case P::AuthMethod::Token: return !auth_.token.empty() && m.token == auth_.token;
            case P::AuthMethod::Ed25519: {
                svkt::auth::Key32 pk{};
                std::memcpy(pk.data(), m.public_key, 32);
                if (std::find(auth_.keys.begin(), auth_.keys.end(), pk) == auth_.keys.end()) return false;
                svkt::auth::Sig64 sig{};
                std::memcpy(sig.data(), m.signature, 64);
                const auto sm = svkt::auth::signed_message(nonce, m.consumer_nonce);
                return svkt::auth::ed25519_verify(pk, sm.data(), sm.size(), sig);
            }
        }
        return false;
    }

    // The authentication of one connection: true = accepted (the stream follows); false = refused / gone.
    bool authenticate(socket_t c, std::vector<uint8_t>& in) {
        std::vector<uint8_t> out;
        P::write_stream_header(out, P::Role::Producer);
        uint8_t nonce[32];
        svkt::auth::random_bytes(nonce, sizeof(nonce));
        Builder req;
        req.auth_request(nonce, auth_.methods, auth_.raw_request);
        if (auth_.split_ms > 0) {
            send_all(c, out);
            std::this_thread::sleep_for(std::chrono::milliseconds(auth_.split_ms));
            out.clear();
        }
        out.insert(out.end(), req.out.begin(), req.out.end());
        if (auth_.request_twice) out.insert(out.end(), req.out.begin(), req.out.end());
        if (auth_.error_with_request != 0) {
            Builder e;
            e.error(auth_.error_with_request, "authentication timed out");
            out.insert(out.end(), e.out.begin(), e.out.end());
            send_all(c, out);
            if (read_until(c, in, 5, 300) && in[4] == static_cast<uint8_t>(P::Msg::AuthResponse)) ++auth_responses;
            return false;
        }
        send_all(c, out);
        // One framed message.
        if (!read_until(c, in, 5, 10000)) return false;
        uint32_t size = 0;
        std::memcpy(&size, in.data(), 4);
        const bool is_response = in[4] == static_cast<uint8_t>(P::Msg::AuthResponse);
        if (!is_response || size == 0 || size > P::kMaxAuthResponseSize) {
            ++not_auth_first;
            Builder e;
            e.error(uint32_t(P::ErrorCode::AuthRequired), "authentication required");
            send_all(c, e.out);
            return false;
        }
        if (!read_until(c, in, size_t(size) + 4, 10000)) return false;
        ++auth_responses;
        struct H : svkt::reader::DecodeHandler {
            const MockProducer& p;
            const uint8_t* nonce;
            Received r;
            bool decoded = false;
            H(const MockProducer& pp, const uint8_t* n) : p(pp), nonce(n) {}
            void on_auth_response(const svkt::reader::AuthResponseMsg& m) override {
                decoded = true;
                r.method = m.method;
                r.user = std::string(m.username);
                r.password = std::string(m.password);
                r.token = std::string(m.token);
                if (m.public_key) std::memcpy(r.public_key.data(), m.public_key, 32);
                r.accepted = p.judge(m, nonce);
            }
        } h(*this, nonce);
        svkt::reader::decode_message(in[4], in.data() + 5, size - 1, h);
        in.erase(in.begin(), in.begin() + std::ptrdiff_t(size) + 4);
        {
            std::lock_guard lk(mu_);
            received_.push_back(h.r);
        }
        if (auth_.verdict_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(auth_.verdict_delay_ms));
        if (auth_.close_without_reply) return false;
        if (auth_.error_code != 0 || !h.r.accepted) {
            Builder e;
            e.error(auth_.error_code != 0 ? auth_.error_code : uint32_t(P::ErrorCode::AuthFailed), auth_.error_text);
            send_all(c, e.out);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return false;
        }
        return true;
    }

    void serve(socket_t c) {
        rnet::set_nonblocking(c, true);
        if (mode_ == Mode::Flood) {
            int sz = 64 * 1024;
            setsockopt(c, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sz), sizeof(sz));
        }
        // The consumer's stream header first (as a real producer does).
        std::vector<uint8_t> in;
        if (!read_until(c, in, 8, 10000) || std::memcmp(in.data(), P::kStreamMagic, 4) != 0) return;
        in.erase(in.begin(), in.begin() + 8);
        const int number = ++connections;
        svkt::reader::MessageFramer framer(false);
        std::vector<uint8_t> out;
        if (auth_.require && (auth_.require_connections <= 0 || number <= auth_.require_connections)) {
            if (!authenticate(c, in)) return;
            framer.feed(in.data(), in.size());  // (what the consumer sent after its AuthResponse)
        } else {
            P::write_stream_header(out, P::Role::Producer);
            if (hello_delay_ms_ > 0) {
                send_all(c, out);
                out.clear();
                // Count what the consumer sends before it has seen any message (it must send nothing).
                std::vector<uint8_t> early;
                read_until(c, early, size_t(-1), hello_delay_ms_);
                early_bytes += in.size() + early.size();
                framer.feed(in.data(), in.size());
                framer.feed(early.data(), early.size());
            } else {
                early_bytes += in.size();
                framer.feed(in.data(), in.size());
            }
        }
        Builder b;
        if (mode_ == Mode::Busy) {
            b.error(uint32_t(P::ErrorCode::Busy), "another consumer is connected");
        } else {
            const uint64_t mono = svkt::reader::monotonic_ns() + kOffset;
            b.hello(instance_id.load(), 1.0, "mock-domain", 4242, "mock");
            b.clock(mono, mono, svkt::reader::realtime_ns());
            b.history_begin(0);
            b.str(1, "history zone");
            b.loc(1, 1);
            b.track(1, P::TrackKind::Thread, "mock main", 1);
            for (int i = 0; i < 10; ++i)
                b.zone_msg(1, 0, 1, 0, mono - 1000000 + uint64_t(i) * 1000, mono - 1000000 + uint64_t(i) * 1000 + 500);
            b.history_end();
            if (auth_.error_after_hello != 0) b.error(auth_.error_after_hello, "authentication failed");
            if (auth_.request_after_hello) {
                uint8_t nonce[32] = {};
                b.auth_request(nonce, {1, 2, 3});
            }
            ++hellos;
        }
        out.insert(out.end(), b.out.begin(), b.out.end());
        send_all(c, out);
        if (mode_ == Mode::Busy) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return;
        }
        // Flood payload: Events messages of ~64 KiB each with zones.
        std::vector<uint8_t> chunk;
        if (mode_ == Mode::Flood) {
            Builder f;
            f.begin_events(1);
            uint64_t t0 = svkt::reader::monotonic_ns() + kOffset;
            for (int i = 0; i < 1500; ++i) f.zone(1, 0, 1, 0, t0 + uint64_t(i) * 10, t0 + uint64_t(i) * 10 + 5);
            f.end_events();
            chunk = f.out;
        }
        size_t chunk_pos = 0;
        std::vector<uint8_t> rbuf(65536);
        svkt::reader::FramedMessage m;
        while (framer.next(m)) handle(c, m);
        while (!stop) {
            rnet::pollfd_t p{};
            p.fd = c;
            p.events = POLLIN;
            if (mode_ == Mode::Flood && !flood_done) p.events |= POLLOUT;
            rnet::poll_fds(&p, 1, 10);
            if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
                const int n = recv_some(c, rbuf.data(), rbuf.size());
                if (n == 0) {
                    consumer_gone = true;
                    break;
                }
                if (n < 0 && !rnet::would_block(rnet::last_error()) && !rnet::interrupted(rnet::last_error())) {
                    consumer_gone = true;
                    break;
                }
                if (n > 0) {
                    framer.feed(rbuf.data(), size_t(n));
                    while (framer.next(m)) handle(c, m);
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
    }

    void handle(socket_t c, const svkt::reader::FramedMessage& m) {
        struct H : svkt::reader::DecodeHandler {
            MockProducer& p;
            socket_t c;
            H(MockProducer& pp, socket_t cc) : p(pp), c(cc) {}
            void on_ping(const svkt::reader::PingMsg& m) override {
                ++p.pings;
                if (p.mode_ == Mode::Silent || (p.mode_ == Mode::FewPongs && p.pings.load() > 2)) return;
                Builder b;
                uint64_t mono = svkt::reader::monotonic_ns() + kOffset;
                b.pong(m.token, m.consumer_ns, mono, mono, svkt::reader::realtime_ns());
                p.reply(c, b.out);
            }
            void on_save_request(const svkt::reader::SaveRequestMsg& m) override {
                ++p.saves;
                Builder b;
                b.response(m.request_id, 0, "/tmp/svkt/mock_" + std::string(m.tag) + ".svkt");
                p.reply(c, b.out);
            }
            void on_set_stream_level(uint8_t l) override { p.level = l; }
            void on_bye() override { ++p.byes; }
        } h(*this, c);
        svkt::reader::decode_message(m.type, m.payload.data(), m.payload.size(), h);
    }
    void reply(socket_t c, const std::vector<uint8_t>& v) {
        // During a flood the reply must not interleave inside a partially sent chunk; tests that flood do not
        // depend on Pong timing, so replies are simply skipped then.
        if (mode_ == Mode::Flood && !flood_done) return;
        send_all(c, v);
    }

    Mode mode_;
    uint64_t flood_bytes_;
    Auth auth_;
    int hello_delay_ms_ = 0;
    socket_t listen_ = rnet::kInvalid;
    std::thread th_;
    mutable std::mutex mu_;
    std::vector<Received> received_;
};

}  // namespace svkt::test
