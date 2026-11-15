// Test consumer: connects to a producer over TCP (127.0.0.1), performs the PROTOCOL 3.1
// handshake and decodes every message into a svkt_test::File (svkt_test_decoder.hpp), so the
// same structural checks as for files apply to live streams (definitions before use, record
// layout, ...). Sends Ping / SaveRequest / SetStreamLevel / Bye.
#pragma once

#include <algorithm>

#include "svkt_test_decoder.hpp"

#include "net.hpp"
#include "clock.hpp"

#include <svkt/protocol.hpp>

#include <chrono>
#include <cstring>
#include <string>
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

    // Receives and decodes until pred(file) is true, the connection closes or timeout_ms passes.
    // Pings every 300 ms (heartbeat) unless auto_ping is false.
    template <class Pred>
    bool pump_until(Pred&& pred, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (pred(f)) return true;
            if (closed_ || std::chrono::steady_clock::now() >= deadline) return pred(f);
            if (auto_ping && std::chrono::steady_clock::now() - last_ping_ > std::chrono::milliseconds(300))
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
    std::chrono::steady_clock::time_point last_ping_{};
};

}  // namespace svkt_test
