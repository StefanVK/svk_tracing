// Test consumer: connects to a producer over TCP (127.0.0.1), performs the PROTOCOL 3.1
// handshake and decodes every message into a svkt_test::File (svkt_test_decoder.hpp), so the
// same structural checks as for files apply to live streams (definitions before use, record
// layout, ...). Sends Ping / SaveRequest / SetStreamLevel / Bye, and the AuthResponse of
// PROTOCOL 3.3 (send_auth_*: built here byte by byte, independently of the producer's parser).
#pragma once

#include <algorithm>

#include "svkt_test_decoder.hpp"

#include "net.hpp"
#include "clock.hpp"

#include <svkt/auth.hpp>
#include <svkt/protocol.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace svkt_test {

namespace net = svkt::detail::net;
namespace proto = svkt::proto;

class Consumer {
public:
    // Connects (and, by default, sends the consumer stream header).
    bool connect(uint16_t port, bool send_header = true, uint16_t version = proto::kVersion,
                 uint16_t role = static_cast<uint16_t>(proto::Role::Consumer)) {
        if (!net::connect_tcp("127.0.0.1", port, sock_, 3000)) return false;
        closed_ = false;
        if (send_header) {
            std::vector<uint8_t> h;
            proto::Writer w(h);
            w.bytes(proto::kStreamMagic, 4);
            w.u16(version);
            w.u16(role);
            return send(h);
        }
        return true;
    }
    void disconnect() { sock_.close(); }

    bool send(const std::vector<uint8_t>& b) { return net::send_all(sock_.get(), b.data(), b.size()); }

    bool ping(uint64_t token) {
        std::vector<uint8_t> b;
        proto::Writer w(b);
        size_t t = w.begin_message(proto::Msg::Ping);
        w.u64(token);
        w.u64(svkt::detail::clk::monotonic_ns());
        w.end_message(t);
        last_ping_ = std::chrono::steady_clock::now();
        return send(b);
    }
    bool save_request(uint32_t id, uint8_t format, const std::string& tag) {
        std::vector<uint8_t> b;
        proto::Writer w(b);
        size_t t = w.begin_message(proto::Msg::SaveRequest);
        w.u32(id);
        w.u8(format);
        w.str(tag);
        w.end_message(t);
        return send(b);
    }
    bool set_stream_level(uint8_t level) {
        std::vector<uint8_t> b;
        proto::Writer w(b);
        size_t t = w.begin_message(proto::Msg::SetStreamLevel);
        w.u8(level);
        w.end_message(t);
        return send(b);
    }
    bool bye() {
        std::vector<uint8_t> b;
        proto::Writer w(b);
        size_t t = w.begin_message(proto::Msg::Bye);
        w.end_message(t);
        return send(b);
    }

    // ---- authentication (PROTOCOL 3.3) ----
    // TCP connection only, no stream header.
    bool connect_raw(uint16_t port) { return connect(port, false); }
    // Receives until the producer's AuthRequest arrived (or the connection closed / timeout_ms passed).
    bool expect_auth_request(int timeout_ms = 3000) {
        return pump_until([](const File& file) { return !file.auth_requests.empty(); }, timeout_ms);
    }
    // The nonce of the first AuthRequest (zeros if none arrived).
    std::array<uint8_t, 32> producer_nonce() const {
        std::array<uint8_t, 32> n{};
        if (!f.auth_requests.empty()) std::memcpy(n.data(), f.auth_requests.front().nonce, n.size());
        return n;
    }
    // One framed message of `type` with this payload (the size field is computed).
    static std::vector<uint8_t> frame(uint8_t type, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> b(5);
        const uint32_t size = static_cast<uint32_t>(payload.size() + 1);
        std::memcpy(b.data(), &size, 4);
        b[4] = type;
        b.insert(b.end(), payload.begin(), payload.end());
        return b;
    }
    // str = u16 length + bytes (no truncation: tests send over-long values on purpose)
    static void put_str(std::vector<uint8_t>& p, std::string_view s) {
        const uint16_t n = static_cast<uint16_t>(s.size());
        p.push_back(static_cast<uint8_t>(n & 0xFF));
        p.push_back(static_cast<uint8_t>(n >> 8));
        p.insert(p.end(), s.begin(), s.end());
    }
    static std::vector<uint8_t> password_payload(std::string_view user, std::string_view password) {
        std::vector<uint8_t> p{static_cast<uint8_t>(proto::AuthMethod::Password)};
        put_str(p, user);
        put_str(p, password);
        return p;
    }
    static std::vector<uint8_t> token_payload(std::string_view token) {
        std::vector<uint8_t> p{static_cast<uint8_t>(proto::AuthMethod::Token)};
        put_str(p, token);
        return p;
    }
    // Ed25519: the key of `seed` signs M = context . producer_nonce . consumer_nonce (consumer_nonce random unless
    // given). `public_key`, if not null, is sent instead of the seed's own key.
    static std::vector<uint8_t> key_payload(const svkt::auth::Key32& seed,
                                            const std::array<uint8_t, 32>& producer_nonce,
                                            const svkt::auth::Key32* public_key = nullptr,
                                            const std::array<uint8_t, 32>* consumer_nonce = nullptr) {
        svkt::auth::Key32 pk{};
        svkt::auth::ed25519_public_key(seed, pk);
        if (public_key) pk = *public_key;
        std::array<uint8_t, 32> cn{};
        if (consumer_nonce) cn = *consumer_nonce;
        else (void)svkt::auth::random_bytes(cn.data(), cn.size());
        const auto m = svkt::auth::signed_message(producer_nonce.data(), cn.data());
        svkt::auth::Sig64 sig{};
        svkt::auth::ed25519_sign(seed, m.data(), m.size(), sig);
        std::vector<uint8_t> p{static_cast<uint8_t>(proto::AuthMethod::Ed25519)};
        p.insert(p.end(), pk.begin(), pk.end());
        p.insert(p.end(), cn.begin(), cn.end());
        p.insert(p.end(), sig.begin(), sig.end());
        return p;
    }
    bool send_auth_raw(const std::vector<uint8_t>& payload) {
        return send(frame(static_cast<uint8_t>(proto::Msg::AuthResponse), payload));
    }
    bool send_auth_password(std::string_view user, std::string_view password) {
        return send_auth_raw(password_payload(user, password));
    }
    bool send_auth_token(std::string_view token) { return send_auth_raw(token_payload(token)); }
    bool send_auth_key(const svkt::auth::Key32& seed) { return send_auth_raw(key_payload(seed, producer_nonce())); }

    // Receives and decodes until pred(file) is true, the connection closes or timeout_ms passes.
    // Pings every 300 ms (heartbeat) unless auto_ping is false.
    template <class Pred>
    bool pump_until(Pred&& pred, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (pred(f)) return true;
            if (closed_ || std::chrono::steady_clock::now() >= deadline) return pred(f);
            if (auto_ping && (ping_before_hello || f.has_hello) &&
                std::chrono::steady_clock::now() - last_ping_ > std::chrono::milliseconds(300))
                ping(++ping_token_);
            receive_some(20);
        }
    }
    // Receives for a fixed time.
    void pump_for(int ms) {
        pump_until([](const File&) { return false; }, ms);
    }

    // One receive step (waits up to wait_ms for data, reads at most max_bytes). Returns false once the peer
    // closed.
    bool receive_some(int wait_ms, size_t max_bytes = 256 * 1024) {
        if (closed_) return false;
        if (rbuf_.empty()) rbuf_.resize(256 * 1024);
        uint8_t* tmp = rbuf_.data();
        long r = net::recv_timeout(sock_.get(), tmp, std::min(rbuf_.size(), max_bytes), wait_ms);
        if (r < 0) {
            closed_ = true;
            return false;
        }
        if (r == 0) return true;
        bytes_received += static_cast<uint64_t>(r);
        buf_.insert(buf_.end(), tmp, tmp + r);
        parse();
        return !closed_;
    }

    bool closed() const { return closed_; }

    File f;
    bool header_ok = false;
    bool header_seen = false;
    uint16_t header_version = 0, header_role = 0xFFFF;
    bool auto_ping = true;
    // false: the automatic pings start with Hello (PROTOCOL 3.1 since minor revision 4: a consumer sends nothing
    // before the producer's first message, and nothing but its AuthResponse before Hello). true: as consumers before
    // revision 4, which ping as soon as they connected.
    bool ping_before_hello = true;
    bool protocol_error = false;
    uint64_t bytes_received = 0;

private:
    void parse() {
        size_t off = 0;
        if (!header_seen) {
            if (buf_.size() < proto::kStreamHeaderSize) return;
            header_seen = true;
            std::memcpy(&header_version, buf_.data() + 4, 2);
            std::memcpy(&header_role, buf_.data() + 6, 2);
            header_ok = std::memcmp(buf_.data(), proto::kStreamMagic, 4) == 0;
            off = proto::kStreamHeaderSize;
        }
        while (buf_.size() - off >= 4) {
            uint32_t size;
            std::memcpy(&size, buf_.data() + off, 4);
            if (size == 0 || size > proto::kMaxMessageSize) {
                protocol_error = true;
                f.errors.push_back("invalid message size on the wire");
                closed_ = true;
                break;
            }
            if (buf_.size() - off - 4 < size) break;
            proto::Reader m(buf_.data() + off + 4, size);
            decode_message(f, m, size);
            off += 4 + size;
        }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(off));
    }

    net::Socket sock_;
    std::vector<uint8_t> buf_, rbuf_;
    bool closed_ = true;
    uint64_t ping_token_ = 0;
    std::chrono::steady_clock::time_point last_ping_;
};

}  // namespace svkt_test
