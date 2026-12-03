// Test helper: builds framed SVKT wire messages with the shared protocol Writer.
#pragma once

#include <svkt/protocol.hpp>

#include <cstdint>
#include <cstring>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace svkt::test {

namespace P = svkt::proto;

struct TestArg {
    uint32_t key = 0;
    P::ArgType type = P::ArgType::I64;
    int64_t i = 0;
    uint64_t u = 0;
    double f = 0;
    std::string s;
    static TestArg I(uint32_t k, int64_t v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::I64;
        a.i = v;
        return a;
    }
    static TestArg U(uint32_t k, uint64_t v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::U64;
        a.u = v;
        return a;
    }
    static TestArg F(uint32_t k, double v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::F64;
        a.f = v;
        return a;
    }
    static TestArg B(uint32_t k, bool v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::Bool;
        a.u = v;
        return a;
    }
    static TestArg S(uint32_t k, std::string v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::StrInline;
        a.s = std::move(v);
        return a;
    }
    static TestArg Id(uint32_t k, uint32_t v) {
        TestArg a;
        a.key = k;
        a.type = P::ArgType::StrId;
        a.u = v;
        return a;
    }
};
struct FlowSpec {
    uint8_t phase;
    uint64_t id;
};
using Flows = std::vector<FlowSpec>;

class Builder {
public:
    std::vector<uint8_t> out;

    void hello(uint64_t instance, double ns_per_tick = 1.0, const std::string& domain = "test-domain",
               uint32_t pid = 1234, const std::string& name = "proc",
               uint64_t caps = P::caps::PingPong | P::caps::SaveRequest | P::caps::SetStreamLevel |
                               P::caps::OpenZones) {
        size_t t = w.begin_message(P::Msg::Hello);
        w.u16(P::kVersion);
        w.u32(P::kMinorRevision);
        w.u64(caps);
        w.u32(pid);
        w.u64(instance);
        w.f64(ns_per_tick);
        w.str(name);
        w.str("host");
        w.str(domain);
        w.str("svkt-test 1.0");
        w.end_message(t);
    }
    void system_info(const std::vector<std::pair<std::string, std::string>>& entries) {
        size_t t = w.begin_message(P::Msg::SystemInfo);
        w.u16(static_cast<uint16_t>(entries.size()));
        for (const auto& [k, v] : entries) {
            w.str(k);
            w.str(v);
        }
        w.end_message(t);
    }
    void clock(uint64_t ticks, uint64_t mono, uint64_t real) {
        size_t t = w.begin_message(P::Msg::ClockSync);
        w.u64(ticks);
        w.u64(mono);
        w.u64(real);
        w.end_message(t);
    }
    void str(uint32_t id, std::string_view s) {
        size_t t = w.begin_message(P::Msg::StringDef);
        w.u32(id);
        w.str(s);
        w.end_message(t);
    }
    void loc(uint32_t id, uint32_t name, uint32_t func = 0, uint32_t file = 0, uint32_t line = 0, uint32_t color = 0,
             uint8_t level = 0) {
        size_t t = w.begin_message(P::Msg::SourceLocDef);
        w.u32(id);
        w.u32(name);
        w.u32(func);
        w.u32(file);
        w.u32(line);
        w.u32(color);
        w.u8(level);
        w.end_message(t);
    }
    void track(uint64_t id, P::TrackKind kind, std::string_view name, uint64_t tid = 0, uint64_t parent = 0,
               uint64_t t_create = 0) {
        size_t t = w.begin_message(P::Msg::TrackDef);
        w.u64(id);
        w.u8(static_cast<uint8_t>(kind));
        w.u64(tid);
        w.u64(parent);
        w.u64(t_create);
        w.str(name);
        w.end_message(t);
    }
    void history_begin(uint8_t reason = 1) {
        simple(P::Msg::HistoryBegin, [&] { w.u8(reason); });
    }
    void history_end() {
        simple(P::Msg::HistoryEnd, [] {});
    }
    void goodbye() {
        simple(P::Msg::Goodbye, [] {});
    }
    void dropped(uint64_t track, uint64_t count, uint64_t from, uint64_t to) {
        simple(P::Msg::Dropped, [&] {
            w.u64(track);
            w.u64(count);
            w.u64(from);
            w.u64(to);
        });
    }
    void track_end(uint64_t track, uint64_t t) {
        simple(P::Msg::TrackEnd, [&] {
            w.u64(track);
            w.u64(t);
        });
    }
    void tier(uint64_t track, uint8_t tier, uint8_t lvl, uint64_t a, uint64_t b, uint64_t disc) {
        simple(P::Msg::TierCoverage, [&] {
            w.u64(track);
            w.u8(tier);
            w.u8(lvl);
            w.u64(a);
            w.u64(b);
            w.u64(disc);
        });
    }
    void pong(uint64_t token, uint64_t cns, uint64_t ticks, uint64_t mono, uint64_t real) {
        simple(P::Msg::Pong, [&] {
            w.u64(token);
            w.u64(cns);
            w.u64(ticks);
            w.u64(mono);
            w.u64(real);
        });
    }
    void response(uint32_t id, uint8_t status, std::string_view msg) {
        simple(P::Msg::Response, [&] {
            w.u32(id);
            w.u8(status);
            w.str(msg);
        });
    }
    void error(uint32_t code, std::string_view msg) {
        simple(P::Msg::Error, [&] {
            w.u32(code);
            w.str(msg);
        });
    }
    void time_offset(int64_t off) {
        simple(P::Msg::TimeOffset, [&] { w.i64(off); });
    }
    void stream_alignment(uint8_t method, int64_t off, uint64_t rtt) {
        simple(P::Msg::StreamAlignment, [&] {
            w.u8(method);
            w.i64(off);
            w.u64(rtt);
        });
    }
    void ping(uint64_t token, uint64_t ns) {
        simple(P::Msg::Ping, [&] {
            w.u64(token);
            w.u64(ns);
        });
    }
    void save_request(uint32_t id, uint8_t fmt, std::string_view tag) {
        simple(P::Msg::SaveRequest, [&] {
            w.u32(id);
            w.u8(fmt);
            w.str(tag);
        });
    }
    void set_stream_level(uint8_t l) {
        simple(P::Msg::SetStreamLevel, [&] { w.u8(l); });
    }
    void bye() {
        simple(P::Msg::Bye, [] {});
    }
    // AuthRequest: the nonce (32 bytes) and the method ids; raw (not empty) replaces that payload as it is.
    void auth_request(const uint8_t* nonce, const std::vector<uint8_t>& methods, const std::vector<uint8_t>& raw = {}) {
        simple(P::Msg::AuthRequest, [&] {
            if (!raw.empty()) {
                w.bytes(raw.data(), raw.size());
                return;
            }
            w.bytes(nonce, P::kAuthNonceSize);
            w.u8(static_cast<uint8_t>(methods.size()));
            w.bytes(methods.data(), methods.size());
        });
    }
    void auth_password(std::string_view user, std::string_view password) {
        simple(P::Msg::AuthResponse, [&] {
            w.u8(static_cast<uint8_t>(P::AuthMethod::Password));
            w.str(user);
            w.str(password);
        });
    }
    void auth_token(std::string_view token) {
        simple(P::Msg::AuthResponse, [&] {
            w.u8(static_cast<uint8_t>(P::AuthMethod::Token));
            w.str(token);
        });
    }
    void auth_key(const uint8_t* public_key, const uint8_t* consumer_nonce, const uint8_t* signature) {
        simple(P::Msg::AuthResponse, [&] {
            w.u8(static_cast<uint8_t>(P::AuthMethod::Ed25519));
            w.bytes(public_key, P::kAuthPublicKeySize);
            w.bytes(consumer_nonce, P::kAuthNonceSize);
            w.bytes(signature, P::kAuthSignatureSize);
        });
    }
    void unknown_message(uint8_t type, std::vector<uint8_t> payload) {
        size_t t = w.begin_message(static_cast<P::Msg>(type));
        w.bytes(payload.data(), payload.size());
        w.end_message(t);
    }

    // ---- Events ----
    void begin_events(uint64_t track) {
        ev_tok_ = w.begin_message(P::Msg::Events);
        w.u64(track);
    }
    void end_events() { w.end_message(ev_tok_); }

    void zone(uint8_t level, uint16_t depth, uint32_t loc, uint32_t name, uint64_t tb, uint64_t te,
              const Flows& flows = {}, const std::vector<TestArg>& args = {}, uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Zone);
        uint16_t flags = extra_flags;
        if (!flows.empty()) flags |= P::flags::HasFlows;
        if (!args.empty()) flags |= P::flags::HasArgs;
        w.u8(level);
        w.u16(depth);
        w.u16(flags);
        w.u32(loc);
        w.u32(name);
        w.u64(tb);
        w.u64(te);
        put_blocks(flows, args);
        w.end_record(t);
    }
    // extra_flags (all record kinds): e.g. P::severity_to_flags(P::Severity::Warning).
    void instant(uint8_t level, uint32_t loc, uint32_t name, uint64_t t_, const Flows& flows = {},
                 const std::vector<TestArg>& args = {}, uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Instant);
        uint16_t flags = extra_flags;
        if (!flows.empty()) flags |= P::flags::HasFlows;
        if (!args.empty()) flags |= P::flags::HasArgs;
        w.u8(level);
        w.u16(flags);
        w.u32(loc);
        w.u32(name);
        w.u64(t_);
        put_blocks(flows, args);
        w.end_record(t);
    }
    void counter(uint32_t name, uint64_t t_, double v, uint32_t loc = 0, uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Counter);
        w.u8(1);
        w.u16(extra_flags);
        w.u32(loc);
        w.u32(name);
        w.u64(t_);
        w.f64(v);
        w.end_record(t);
    }
    void message(uint64_t t_, std::string_view text, uint32_t color = 0, uint8_t level = 1, uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Message);
        w.u8(level);
        w.u16(extra_flags);
        w.u32(0);
        w.u32(color);
        w.u64(t_);
        w.str(text);
        w.end_record(t);
    }
    void frame(uint32_t name, uint64_t t_, uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Frame);
        w.u8(2);
        w.u16(extra_flags);
        w.u32(0);
        w.u32(name);
        w.u64(t_);
        w.end_record(t);
    }
    void flow(uint8_t phase, uint64_t id, uint64_t t_, uint16_t depth = P::kFlowDepthInnermost, uint32_t name = 0,
              uint16_t extra_flags = 0) {
        size_t t = w.begin_record(P::Rec::Flow);
        w.u8(phase);
        w.u8(1);
        w.u16(extra_flags);
        w.u16(depth);
        w.u64(id);
        w.u32(name);
        w.u64(t_);
        w.end_record(t);
    }
    void fiber_slice(uint64_t fiber, uint16_t depth, uint64_t tb, uint64_t te) {
        size_t t = w.begin_record(P::Rec::FiberSlice);
        w.u64(fiber);
        w.u16(depth);
        w.u64(tb);
        w.u64(te);
        w.end_record(t);
    }
    void open_zone(uint8_t level, uint16_t depth, uint32_t loc, uint32_t name, uint64_t tb) {
        size_t t = w.begin_record(P::Rec::OpenZone);
        w.u8(level);
        w.u16(depth);
        w.u32(loc);
        w.u32(name);
        w.u64(tb);
        w.end_record(t);
    }
    void unknown_record(uint8_t kind, std::vector<uint8_t> body) {
        w.u8(kind);
        w.u16(static_cast<uint16_t>(body.size()));
        w.bytes(body.data(), body.size());
    }
    // Convenience: one zone in its own Events message.
    void zone_msg(uint64_t track, uint16_t depth, uint32_t loc, uint32_t name, uint64_t tb, uint64_t te,
                  uint16_t extra_flags = 0, uint8_t level = 1) {
        begin_events(track);
        zone(level, depth, loc, name, tb, te, {}, {}, extra_flags);
        end_events();
    }

    // Wraps all messages into a .svkt file image (all with the given stream id).
    std::vector<uint8_t> file_image(uint32_t stream_id = 0) const {
        std::vector<uint8_t> f;
        P::write_file_header(f);
        append_to_file(f, stream_id);
        return f;
    }
    void append_to_file(std::vector<uint8_t>& f, uint32_t stream_id) const {
        size_t pos = 0;
        while (pos + 4 <= out.size()) {
            uint32_t size = 0;
            std::memcpy(&size, out.data() + pos, 4);
            P::Writer fw(f);
            fw.u32(stream_id);
            fw.bytes(out.data() + pos, size_t(size) + 4);
            pos += size_t(size) + 4;
        }
    }
    void clear() { out.clear(); }

private:
    template <class F>
    void simple(P::Msg type, F&& body) {
        size_t t = w.begin_message(type);
        body();
        w.end_message(t);
    }
    void put_blocks(const Flows& flows, const std::vector<TestArg>& args) {
        if (!flows.empty()) {
            w.u8(static_cast<uint8_t>(flows.size()));
            for (const FlowSpec& f : flows) {
                w.u8(f.phase);
                w.u64(f.id);
            }
        }
        if (!args.empty()) {
            std::vector<uint8_t> a;
            P::Writer aw(a);
            aw.u8(static_cast<uint8_t>(args.size()));
            for (const TestArg& x : args) {
                aw.u32(x.key);
                aw.u8(static_cast<uint8_t>(x.type));
                switch (x.type) {
                    case P::ArgType::I64:
                        aw.u16(8);
                        aw.i64(x.i);
                        break;
                    case P::ArgType::U64:
                        aw.u16(8);
                        aw.u64(x.u);
                        break;
                    case P::ArgType::F64:
                        aw.u16(8);
                        aw.f64(x.f);
                        break;
                    case P::ArgType::Bool:
                        aw.u16(1);
                        aw.u8(x.u ? 1 : 0);
                        break;
                    case P::ArgType::StrInline:
                        aw.u16(static_cast<uint16_t>(x.s.size()));
                        aw.bytes(x.s.data(), x.s.size());
                        break;
                    case P::ArgType::StrId:
                        aw.u16(4);
                        aw.u32(static_cast<uint32_t>(x.u));
                        break;
                }
            }
            w.u16(static_cast<uint16_t>(a.size()));
            w.bytes(a.data(), a.size());
        }
    }
    P::Writer w{out};
    size_t ev_tok_ = 0;
};

}  // namespace svkt::test
