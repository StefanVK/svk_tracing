#include "synth.hpp"

#include <svkt/protocol.hpp>
#include <svkt/reader/platform.hpp>
// The library's version header (include/svkt), not on this target's include path (it links svkt::reader only).
#include "../../include/svkt/version.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace svkt::viewer {

namespace P = svkt::proto;

namespace {

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 7) {}
    uint64_t next() {
        s += 0x9E3779B97F4A7C15ull;
        return P::splitmix64(s);
    }
    uint32_t below(uint32_t n) { return n ? static_cast<uint32_t>(next() % n) : 0; }
    double unit() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
    int64_t logu(double lo, double hi) { return static_cast<int64_t>(lo * std::pow(hi / lo, unit())); }
    bool chance(double p) { return unit() < p; }
};

struct Loc {
    uint32_t id = 0, name = 0, func = 0, file = 0, line = 0, color = 0;
    uint8_t level = 0;
};

struct TrackGen {
    uint64_t id = 0;
    std::vector<uint8_t> buf;   // Events payload under construction (starts with the track id)
    std::vector<uint8_t> hold;  // realtime mode: records of a tree that has not "ended" yet
    int64_t hold_until = 0;
    int64_t now = 0;  // relative ns: end of the last generated tree
    uint32_t trees = 0;
};

struct FiberGen {
    TrackGen t;
    int64_t retire_at = 0;
    bool alive = false;
    uint32_t kind = 0;  // 0: "conn N"; 1, 2: coroutine named by a (cut-off) function signature
};

struct CrossFlow {
    uint64_t id = 0;
    int64_t realtime = 0;
};

struct StreamGen {
    uint32_t sid = 0;
    uint64_t instance = 0;
    uint32_t pid = 0;
    double ns_per_tick = 1.0;
    uint64_t tick_base = 0;
    int64_t mono_base = 0, real_base = 0;
    int64_t next_clock = 0;
    int64_t next_live_clock = 0;  // realtime mode: next per-step ClockSync (10 Hz, like the C++ producer)
    int64_t detail_from = 0;
    std::string domain;
    std::vector<TrackGen> threads;
    std::vector<FiberGen> fibers;
    uint32_t fiber_serial = 0;
    TrackGen bg;  // "background" thread with long-running zones (open zones while live)
    int64_t long_begin = -1, long_end = 0;
    int64_t child_b = -1, child_e = 0;
    int64_t next_open_set = 0;
    std::deque<std::pair<uint64_t, int64_t>> work;  // posted work: (flow id, post time)
    uint64_t flow_counter = 0;
    double memory_mb = 512;
    bool dropped_sent = false;
    std::vector<uint8_t> out;  // framed messages waiting for the sink
};

constexpr int kMaxDepth = 11;
constexpr size_t kEventsFlush = 64 * 1024;

}  // namespace

struct SynthGenerator::Impl {
    SynthOptions opt;
    Sink sink;
    Rng rng;
    std::vector<std::string> strings;  // id = index + 1
    std::vector<Loc> locs;
    std::vector<uint32_t> dyn_names;
    std::vector<StreamGen> streams;
    std::vector<std::deque<CrossFlow>> cross;
    uint64_t zones = 0, slices = 0, events = 0, bytes = 0, open_records = 0;
    bool finished = false;
    bool suppress_flush = false;  // realtime: keep a tree's records together until it is released
    uint32_t key_image = 0, key_score = 0, key_camera = 0, key_hit = 0, key_model = 0, val_model = 0;
    uint32_t name_queue = 0, name_mem = 0, name_camera = 0, name_miss = 0, name_handoff = 0;
    enum : size_t { kCoro = 19, kAwait = 20, kParse = 21, kLong = 22, kWaitIo = 23, kCoroThumb = 24, kCoroRest = 25 };

    Impl(const SynthOptions& o, Sink s) : opt(o), sink(std::move(s)), rng(o.seed) {
        opt.streams = std::max<uint32_t>(1, opt.streams);
        opt.threads = std::max<uint32_t>(1, opt.threads);
        if (opt.gap_scale <= 0) opt.gap_scale = 1;
        if (opt.batch_bytes < 4096) opt.batch_bytes = 4096;
        setup_strings();
        streams.resize(opt.streams);
        cross.resize(opt.streams);
        const int64_t mono_now = static_cast<int64_t>(reader::monotonic_ns());
        const int64_t real_now = static_cast<int64_t>(reader::realtime_ns());
        for (uint32_t i = 0; i < opt.streams; ++i) init_stream(i, mono_now, real_now);
    }

    uint32_t add_str(std::string s) {
        strings.push_back(std::move(s));
        return static_cast<uint32_t>(strings.size());
    }

    void setup_strings() {
        const char* names[] = {"frame", "process_request", "decode", "preprocess", "infer", "postprocess", "publish",
                               "resize", "normalize", "layer_conv", "layer_relu", "nms", "serialize", "kernel_a",
                               "kernel_b", "memcpy", "alloc", "lock_wait", "hash", "coro_step", "await_io", "parse",
                               "long_task", "wait_io",
                               // Coroutine lifetime zones named by __PRETTY_FUNCTION__ (the fiber name is cut off
                               // at 47 bytes like the C++ producer does; the viewer groups by the full name).
                               "async::Task<bool> Net::ThumbnailCache::load(int)",
                               "async::Task<std::string> Net::RestClient::call(std::string_view)"};
        const char* files[] = {"src/pipeline.cpp", "src/inference.cpp", "src/io.cpp"};
        uint32_t file_ids[3];
        for (int i = 0; i < 3; ++i) file_ids[i] = add_str(files[i]);
        const uint32_t colors[] = {0, 0x4caf50, 0x2196f3, 0, 0xff9800, 0, 0x9c27b0, 0};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            Loc l;
            l.name = add_str(names[i]);
            l.func = add_str(std::string("svkt_demo::") + names[i]);
            l.file = file_ids[i % 3];
            l.line = static_cast<uint32_t>(100 + i * 17);
            l.color = colors[i % 8];
            l.level =
                i < 2 || i == kLong ? P::kLevelImportant : (i < 7 || i == kWaitIo ? P::kLevelNormal : P::kLevelDetail);
            l.id = static_cast<uint32_t>(locs.size() + 1);
            locs.push_back(l);
        }
        key_image = add_str("image_id");
        key_score = add_str("score");
        key_camera = add_str("camera");
        key_hit = add_str("cache_hit");
        key_model = add_str("model");
        val_model = add_str("resnet50-int8");
        name_queue = add_str("queue_depth");
        name_mem = add_str("memory_mb");
        name_camera = add_str("camera0");
        name_miss = add_str("cache_miss");
        name_handoff = add_str("handoff");
        for (int i = 0; i < 256; ++i) dyn_names.push_back(add_str("tile_" + std::to_string(i)));
    }

    // ---- output helpers ----------------------------------------------------------------------------------------
    uint64_t ticks(const StreamGen& s, int64_t rel) const {
        return s.tick_base + static_cast<uint64_t>(std::llround(double(rel) / s.ns_per_tick));
    }
    void msg(StreamGen& s, P::Msg type, const std::vector<uint8_t>& payload) {
        P::Writer w(s.out);
        size_t tok = w.begin_message(type);
        w.bytes(payload.data(), payload.size());
        w.end_message(tok);
    }
    static void reset_buf(TrackGen& t) {
        t.buf.clear();
        P::Writer w(t.buf);
        w.u64(t.id);
    }
    void flush_track(StreamGen& s, TrackGen& t, bool force) {
        if (t.buf.size() > 8 && (force || t.buf.size() >= kEventsFlush)) {
            msg(s, P::Msg::Events, t.buf);
            reset_buf(t);
        }
    }
    void flush_stream(StreamGen& s, bool force) {
        if (s.out.empty() || (!force && s.out.size() < opt.batch_bytes)) return;
        bytes += s.out.size();
        std::vector<uint8_t> b;
        b.swap(s.out);
        s.out.reserve(opt.batch_bytes + kEventsFlush * 2);
        sink(s.sid, std::move(b));
    }
    void emit_clock(StreamGen& s, int64_t rel) {
        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u64(ticks(s, rel));
        w.u64(static_cast<uint64_t>(s.mono_base + rel));
        w.u64(static_cast<uint64_t>(s.real_base + rel));
        msg(s, P::Msg::ClockSync, m);
    }
    void clock_tick(StreamGen& s, int64_t rel) {
        while (rel >= s.next_clock) {
            emit_clock(s, s.next_clock);
            s.next_clock += 1000000000ll;
        }
    }
    void track_def(StreamGen& s, uint64_t id, P::TrackKind kind, uint64_t os_tid, uint64_t parent, int64_t t_create,
                   const std::string& name) {
        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u64(id);
        w.u8(static_cast<uint8_t>(kind));
        w.u64(os_tid);
        w.u64(parent);
        w.u64(ticks(s, t_create));
        w.str(name);
        msg(s, P::Msg::TrackDef, m);
    }
    void track_end(StreamGen& s, uint64_t id, int64_t t) {
        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u64(id);
        w.u64(ticks(s, t));
        msg(s, P::Msg::TrackEnd, m);
    }

    void init_stream(uint32_t i, int64_t mono_now, int64_t real_now) {
        StreamGen& s = streams[i];
        s.sid = i;
        s.instance = P::splitmix64(opt.seed * 1000003ull + i + (opt.realtime ? uint64_t(mono_now) : 0)) | 1;
        s.pid = 4000 + i * 17;
        const double npt[] = {1.0, 0.4, 0.3125};
        s.ns_per_tick = npt[i % 3];
        s.tick_base = 1000000000ull * (i + 7);
        if (opt.realtime) {
            // Same clock domain as this consumer: local ns == consumer monotonic ns, so data appears at "now".
            s.domain = reader::local_clock_domain_id();
            s.mono_base = mono_now;
            s.real_base = real_now;
        } else {
            const bool foreign = i % 3 == 2;
            s.domain = foreign ? "svkt-synth-domain-B" : "svkt-synth-domain-A";
            s.mono_base = (foreign ? 987654321000ll : 123456789000ll) + 1000000ll * i;
            s.real_base = 1700000000000000000ll + 1000000ll * i;
        }
        s.detail_from = 200000000ll;  // first 200 ms: only Normal+ retained (TierCoverage demo)
        s.out.reserve(opt.batch_bytes + kEventsFlush * 2);

        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u16(P::kVersion);
        w.u32(P::kMinorRevision);
        w.u64(P::caps::PingPong | P::caps::OpenZones);
        w.u32(s.pid);
        w.u64(s.instance);
        w.f64(s.ns_per_tick);
        const char* pnames[] = {"camera_pipeline", "inference_server", "recorder"};
        w.str(std::string(pnames[i % 3]) + (i >= 3 ? "_" + std::to_string(i) : ""));
        w.str(opt.realtime ? reader::local_host_name() : (i % 3 == 2 ? "edge-box" : "synth-host"));
        w.str(s.domain);
        w.str("svkt-viewer-synth " SVKT_VERSION_STRING);
        msg(s, P::Msg::Hello, m);
        emit_clock(s, 0);
        // Batch data is written like a snapshot file (PROTOCOL 2.2: samples before event data). The synthetic tick
        // clock is exactly linear, so a second sample an hour ahead pins the mapping for all generated data and
        // consumers never have to hold events back waiting for a covering sample. (Realtime mode behaves like a
        // live producer instead: a fresh sample after each step.)
        if (!opt.realtime) emit_clock(s, 3600ll * 1000000000ll);
        s.next_clock = 1000000000ll;
        if (opt.history) {
            m.clear();
            w.u8(1);
            msg(s, P::Msg::HistoryBegin, m);
        }
        for (size_t k = 0; k < strings.size(); ++k) {
            m.clear();
            w.u32(static_cast<uint32_t>(k + 1));
            w.str(strings[k]);
            msg(s, P::Msg::StringDef, m);
        }
        for (const Loc& l : locs) {
            m.clear();
            w.u32(l.id);
            w.u32(l.name);
            w.u32(l.func);
            w.u32(l.file);
            w.u32(l.line);
            w.u32(l.color);
            w.u8(l.level);
            msg(s, P::Msg::SourceLocDef, m);
        }
        const char* tnames[] = {"main", "camera_rx", "worker", "io"};
        for (uint32_t t = 0; t < opt.threads; ++t) {
            TrackGen tr;
            tr.id = (uint64_t(i + 1) << 32) | (t + 1);
            tr.now = int64_t(rng.below(100000));
            reset_buf(tr);
            s.threads.push_back(std::move(tr));
            std::string nm = t < 2 ? tnames[t]
                             : opt.pool_names && t % 2 == 0
                                 ? std::string(tnames[2])
                                 : std::string(tnames[2 + (t % 2)]) + "_" + std::to_string(t);
            track_def(s, s.threads.back().id, P::TrackKind::Thread, 10000 + t, 0, 0, nm);
        }
        s.bg.id = (uint64_t(i + 1) << 32) | 0x8000u;
        reset_buf(s.bg);
        track_def(s, s.bg.id, P::TrackKind::Thread, 10999, 0, 0, "background");
        s.fibers.resize(opt.fibers);
        // TierCoverage: per thread, the oldest 200 ms only retained Normal+ events.
        for (auto& t : s.threads) {
            m.clear();
            w.u64(t.id);
            w.u8(1);
            w.u8(P::kLevelNormal);
            w.u64(ticks(s, 0));
            w.u64(ticks(s, s.detail_from));
            w.u64(0);
            msg(s, P::Msg::TierCoverage, m);
        }
        flush_stream(s, false);
    }

    // ---- records -----------------------------------------------------------------------------------------------
    void write_args(P::Writer& w, int kind) {
        std::vector<uint8_t> a;
        P::Writer aw(a);
        uint8_t count = 0;
        auto key = [&](uint32_t k, P::ArgType type, uint16_t size) {
            aw.u32(k);
            aw.u8(static_cast<uint8_t>(type));
            aw.u16(size);
            ++count;
        };
        aw.u8(0);
        key(key_image, P::ArgType::I64, 8);
        aw.i64(static_cast<int64_t>(rng.below(1000000)));
        if (kind >= 2) {
            key(key_score, P::ArgType::F64, 8);
            aw.f64(rng.unit());
            std::string cam = "cam" + std::to_string(rng.below(4));
            key(key_camera, P::ArgType::StrInline, static_cast<uint16_t>(cam.size()));
            aw.bytes(cam.data(), cam.size());
            key(key_hit, P::ArgType::Bool, 1);
            aw.u8(rng.below(2) ? 1 : 0);
            key(key_model, P::ArgType::StrId, 4);
            aw.u32(val_model);
        }
        a[0] = count;
        w.u16(static_cast<uint16_t>(a.size()));
        w.bytes(a.data(), a.size());
    }

    void zone_rec(StreamGen& s, TrackGen& t, const Loc& l, uint16_t depth, int64_t b, int64_t e, uint32_t name_id,
                  const std::vector<std::pair<uint8_t, uint64_t>>& flows, int args_kind, uint16_t extra_flags = 0) {
        P::Writer w(t.buf);
        size_t tok = w.begin_record(P::Rec::Zone);
        uint16_t flags = extra_flags;
        if (!flows.empty()) flags |= P::flags::HasFlows;
        if (args_kind) flags |= P::flags::HasArgs;
        w.u8(l.level);
        w.u16(depth);
        w.u16(flags);
        w.u32(l.id);
        w.u32(name_id);
        w.u64(ticks(s, b));
        w.u64(ticks(s, e));
        if (!flows.empty()) {
            w.u8(static_cast<uint8_t>(flows.size()));
            for (auto& [ph, id] : flows) {
                w.u8(ph);
                w.u64(id);
            }
        }
        if (args_kind) write_args(w, args_kind);
        w.end_record(tok);
        ++zones;
        ++events;
        if (!suppress_flush) flush_track(s, t, false);
    }

    void open_zone_rec(StreamGen& s, TrackGen& t, const Loc& l, uint16_t depth, int64_t b) {
        P::Writer w(t.buf);
        size_t tok = w.begin_record(P::Rec::OpenZone);
        w.u8(l.level);
        w.u16(depth);
        w.u32(l.id);
        w.u32(0);
        w.u64(ticks(s, b));
        w.end_record(tok);
        ++open_records;  // provisional state, not counted as an event (the model does not count them either)
    }

    // ---- fibers ------------------------------------------------------------------------------------------------
    void new_fiber(StreamGen& s, FiberGen& f, int64_t t_create) {
        f.t = TrackGen{};
        f.t.id = (uint64_t(s.sid + 1) << 32) | (0x10000u + s.fiber_serial);
        f.t.now = t_create;
        reset_buf(f.t);
        f.retire_at = t_create + rng.logu(20e6, 400e6);
        f.alive = true;
        const uint64_t parent = s.threads[std::min<size_t>(1, s.threads.size() - 1)].id;
        f.kind = s.fiber_serial % 3;
        std::string name = "conn " + std::to_string(s.fiber_serial);
        if (f.kind != 0) name = strings[locs[f.kind == 1 ? kCoroThumb : kCoroRest].name - 1].substr(0, 47);
        track_def(s, f.t.id, P::TrackKind::Fiber, 0, parent, t_create, name);
        ++s.fiber_serial;
    }

    // Returns the slice end, or -1 if no fiber is free at time b (a fiber runs on one thread at a time).
    int64_t gen_fiber_slice(StreamGen& s, TrackGen& t, int thread_depth, int64_t b) {
        if (s.fibers.empty()) return -1;
        const uint32_t n = static_cast<uint32_t>(s.fibers.size());
        const uint32_t start = rng.below(n);
        FiberGen* f = nullptr;
        for (uint32_t k = 0; k < n; ++k) {
            FiberGen& c = s.fibers[(start + k) % n];
            if (!c.alive || c.t.now < b) {
                f = &c;
                break;
            }
        }
        if (!f) return -1;
        if (f->alive && f->retire_at < b) {
            // The coroutine finished: its track ends; a new connection's coroutine takes the slot.
            flush_track(s, f->t, true);
            track_end(s, f->t.id, f->t.now + 1000);
            f->alive = false;
        }
        if (!f->alive) new_fiber(s, *f, b - rng.logu(1000, 100000));
        TrackGen& ft = f->t;
        int64_t cur = b + rng.logu(100, 1000);
        const int steps = 1 + static_cast<int>(rng.below(3));
        for (int k = 0; k < steps; ++k) {
            const int64_t zb = cur;
            const int64_t ib = zb + rng.logu(500, 2000);
            const int64_t ie = ib + rng.logu(1000, 50000);
            // Some awaits on fibers warn (deterministic, as in gen_zone).
            zone_rec(s, ft, locs[kAwait + rng.below(2)], 1, ib, ie, 0, {}, 0,
                     zones % 197 == 3 ? P::severity_to_flags(P::Severity::Warning) : uint16_t(0));
            const int64_t ze = ie + rng.logu(200, 3000);
            zone_rec(s, ft, locs[f->kind == 0 ? kCoro : f->kind == 1 ? kCoroThumb : kCoroRest], 0, zb, ze, 0, {}, 0);
            cur = ze + rng.logu(100, 1000);
        }
        const int64_t e = cur + rng.logu(100, 1000);
        ft.now = e;
        P::Writer w(t.buf);
        size_t tok = w.begin_record(P::Rec::FiberSlice);
        w.u64(ft.id);
        w.u16(static_cast<uint16_t>(thread_depth));
        w.u64(ticks(s, b));
        w.u64(ticks(s, e));
        w.end_record(tok);
        ++events;
        ++slices;
        return e;
    }

    // ---- zone trees --------------------------------------------------------------------------------------------
    int64_t gen_zone(StreamGen& s, TrackGen& t, uint32_t ti, int depth, int64_t b) {
        const Loc* l;
        if (depth == 0) l = &locs[ti == 0 ? 0 : 1];
        else if (depth == 1) l = &locs[2 + rng.below(5)];
        else if (depth == 2) l = &locs[7 + rng.below(6)];
        else l = &locs[13 + rng.below(6)];
        const int max_children = depth == 0 ? 6 : depth == 1 ? 4 : depth < 4 ? 3 : (depth < kMaxDepth ? 2 : 0);
        int nchild = max_children ? static_cast<int>(rng.below(static_cast<uint32_t>(max_children) + 1)) : 0;
        if (depth >= 3 && rng.chance(0.45)) nchild = 0;
        if (!opt.realtime && zones >= opt.zones) nchild = 0;
        int64_t cur = b + rng.logu(100, 3000);
        std::vector<std::pair<uint8_t, uint64_t>> flows;
        uint64_t posted = 0;
        if (depth == 0 && ti == 0) {
            posted = P::make_flow_id(s.instance, ++s.flow_counter);
            flows.emplace_back(uint8_t(P::FlowPhase::Begin), posted);
            if (streams.size() > 1 && rng.chance(0.3)) {
                const uint64_t xid = P::make_flow_id(s.instance, ++s.flow_counter);
                flows.emplace_back(uint8_t(P::FlowPhase::Begin), xid);
                auto& q = cross[(s.sid + 1) % streams.size()];
                if (q.size() < 1024) q.push_back(CrossFlow{xid, s.real_base + b});
            }
        }
        if (depth == 0 && ti > 0) {
            if (!s.work.empty() && rng.chance(0.7)) {
                flows.emplace_back(uint8_t(P::FlowPhase::End), s.work.front().first);
                s.work.pop_front();
            } else if (ti == 1 && !cross[s.sid].empty()) {
                flows.emplace_back(uint8_t(P::FlowPhase::End), cross[s.sid].front().id);
                cross[s.sid].pop_front();
            }
        }
        for (int c = 0; c < nchild; ++c) {
            int64_t fe = -1;
            if (depth == 1 && ti > 1 && rng.chance(0.08)) fe = gen_fiber_slice(s, t, depth + 1, cur);
            cur = fe >= 0 ? fe : gen_zone(s, t, ti, depth + 1, cur);
            cur += rng.logu(50, 2000);
        }
        if (nchild == 0) cur += rng.logu(800, depth == 0 ? 2000000 : 150000);
        const int64_t e = cur + rng.logu(100, 5000);
        if (posted && rng.chance(0.5)) {
            // Standalone flow step, bound lazily to the innermost zone at that time.
            P::Writer w(t.buf);
            size_t tok = w.begin_record(P::Rec::Flow);
            w.u8(uint8_t(P::FlowPhase::Step));
            w.u8(P::kLevelNormal);
            w.u16(0);
            w.u16(P::kFlowDepthInnermost);
            w.u64(posted);
            w.u32(name_handoff);
            w.u64(ticks(s, b + (e - b) / 2));
            w.end_record(tok);
            ++events;
        }
        if (posted && s.work.size() < 4096) s.work.emplace_back(posted, b);
        if (depth == 2 && rng.chance(0.02)) {
            P::Writer w(t.buf);
            size_t tok = w.begin_record(P::Rec::Instant);
            w.u8(P::kLevelNormal);
            // Some cache misses are warnings.
            w.u16(static_cast<uint16_t>(P::flags::HasArgs |
                                        (events % 23 == 0 ? P::severity_to_flags(P::Severity::Warning) : 0u)));
            w.u32(0);
            w.u32(name_miss);
            w.u64(ticks(s, b + (e - b) / 3));
            write_args(w, 1);
            w.end_record(tok);
            ++events;
        }
        uint32_t name_id = 0;
        if (depth == 2 && l->id == 10 && rng.chance(0.5)) name_id = dyn_names[rng.below(256)];  // runtime name
        const int args_kind = (depth <= 1 && rng.chance(0.1)) ? (rng.chance(0.5) ? 2 : 1) : 0;
        // A zone that ended in another execution context (consumers put it in an overflow row).
        uint16_t xflags = (depth == 1 && ti > 1 && rng.chance(0.0005)) ? P::flags::CrossContext : 0;
        // Warnings and errors (deterministic, drawing no random numbers: the rest of the data stays as it was).
        if (depth == 1 && zones % 499 == 7) xflags |= P::severity_to_flags(P::Severity::Warning);
        else if (depth == 2 && zones % 1999 == 13) xflags |= P::severity_to_flags(P::Severity::Error);
        const bool keep = l->level > P::kLevelDetail || b >= s.detail_from;
        if (keep) zone_rec(s, t, *l, static_cast<uint16_t>(depth), b, e, name_id, flows, args_kind, xflags);
        return e;
    }

    // Generates one tree on thread ti; returns its end.
    int64_t gen_tree(StreamGen& s, uint32_t ti) {
        TrackGen& t = s.threads[ti];
        int64_t b = t.now + static_cast<int64_t>(double(rng.logu(1000, 200000)) * opt.gap_scale);
        if (ti > 0 && !s.work.empty()) b = std::max(b, s.work.front().second + 20000);
        if (ti == 1 && s.work.empty() && !cross[s.sid].empty())
            b = std::max(b, cross[s.sid].front().realtime - s.real_base + 20000);
        if (!opt.realtime) clock_tick(s, b);
        const int64_t e = gen_zone(s, t, ti, 0, b);
        t.now = e;
        ++t.trees;
        if (ti == 0) {
            P::Writer w(t.buf);
            size_t tok = w.begin_record(P::Rec::Frame);
            w.u8(P::kLevelImportant);
            // Warnings and errors below are deterministic (no random numbers drawn): every 200th frame an error, and
            // some memory samples and status messages warnings, plus an error message every 250 frames.
            w.u16(t.trees % 200 == 100 ? P::severity_to_flags(P::Severity::Error) : uint16_t(0));
            w.u32(0);
            w.u32(name_camera);
            w.u64(ticks(s, b));
            w.end_record(tok);
            s.memory_mb = std::clamp(s.memory_mb + (rng.unit() - 0.5) * 8.0, 128.0, 4096.0);
            for (int c = 0; c < 2; ++c) {
                tok = w.begin_record(P::Rec::Counter);
                w.u8(P::kLevelNormal);
                w.u16(c == 1 && t.trees % 150 == 75 ? P::severity_to_flags(P::Severity::Warning) : uint16_t(0));
                w.u32(0);
                w.u32(c == 0 ? name_queue : name_mem);
                w.u64(ticks(s, e));
                w.f64(c == 0 ? double(s.work.size()) : s.memory_mb);
                w.end_record(tok);
            }
            events += 3;
            if (t.trees % 250 == 125) {
                tok = w.begin_record(P::Rec::Message);
                w.u8(P::kLevelImportant);
                w.u16(P::severity_to_flags(P::Severity::Error));
                w.u32(0);
                w.u32(0);
                w.u64(ticks(s, e));
                w.str("camera timeout: frame " + std::to_string(t.trees) + " dropped");
                w.end_record(tok);
                ++events;
            }
            if (t.trees % 100 == 0) {
                tok = w.begin_record(P::Rec::Message);
                w.u8(t.trees % 1000 == 0 ? P::kLevelImportant : P::kLevelNormal);
                w.u16(t.trees % 200 == 100 ? P::severity_to_flags(P::Severity::Warning) : uint16_t(0));
                w.u32(0);
                w.u32(t.trees % 1000 == 0 ? 0xff5722 : 0);
                w.u64(ticks(s, e));
                w.str("processed " + std::to_string(t.trees) + " frames, queue depth " + std::to_string(s.work.size()));
                w.end_record(tok);
                ++events;
            }
            if (!suppress_flush) flush_track(s, t, false);
            if (!s.dropped_sent && t.trees == 50 && s.threads.size() > 2) {
                std::vector<uint8_t> m;
                P::Writer mw(m);
                mw.u64(s.threads[2].id);
                mw.u64(1234);
                const int64_t from = std::max<int64_t>(0, b - 5000000);
                mw.u64(ticks(s, from));
                mw.u64(ticks(s, from + 1000000));
                msg(s, P::Msg::Dropped, m);
                s.dropped_sent = true;
            }
        }
        return e;
    }

    // Background thread: long-running zones with periodic children. Emits only what completed before `until`.
    void advance_background(StreamGen& s, int64_t until) {
        TrackGen& t = s.bg;
        for (int guard = 0; guard < 100000; ++guard) {
            if (s.long_begin < 0) {
                const int64_t start = t.now + rng.logu(50e6, 200e6);
                if (start > until) return;
                s.long_begin = start;
                s.long_end = start + rng.logu(500e6, 3e9);
                s.child_b = start + rng.logu(1e6, 20e6);
                s.child_e = s.child_b + rng.logu(5e6, 40e6);
            }
            while (s.child_b >= 0) {
                if (s.child_e > s.long_end - 100000) {
                    s.child_b = -1;  // no more children in this long zone
                    break;
                }
                if (s.child_e > until) return;  // child still running
                zone_rec(s, t, locs[kWaitIo], 1, s.child_b, s.child_e, 0, {}, 0);
                s.child_b = s.child_e + rng.logu(10e6, 80e6);
                s.child_e = s.child_b + rng.logu(5e6, 40e6);
            }
            if (s.long_end > until) return;  // still open
            std::vector<std::pair<uint8_t, uint64_t>> none;
            zone_rec(s, t, locs[kLong], 0, s.long_begin, s.long_end, 0, none, 2);
            t.now = s.long_end;
            s.long_begin = -1;
        }
    }

    // OpenZone set for the background thread at `now` (complete set, outermost depth first).
    void emit_open_set(StreamGen& s, int64_t now) {
        if (s.long_begin < 0 || s.long_begin > now) return;
        flush_track(s, s.bg, true);
        open_zone_rec(s, s.bg, locs[kLong], 0, s.long_begin);
        if (s.child_b >= 0 && s.child_b <= now && s.child_e > now) open_zone_rec(s, s.bg, locs[kWaitIo], 1, s.child_b);
        flush_track(s, s.bg, true);
    }

    bool target_reached() const { return !opt.realtime && zones >= opt.zones; }

    bool step(uint64_t budget) {
        if (finished || opt.realtime) return false;
        const uint64_t stop = zones + std::max<uint64_t>(1, budget);
        while (zones < stop && !target_reached()) {
            for (StreamGen& s : streams) {
                int64_t min_now = INT64_MAX;
                for (uint32_t ti = 0; ti < s.threads.size() && !target_reached(); ++ti) gen_tree(s, ti);
                for (const auto& t : s.threads) min_now = std::min(min_now, t.now);
                advance_background(s, min_now);
                flush_stream(s, false);
                if (target_reached()) break;
            }
        }
        return !target_reached();
    }

    void step_until(int64_t rel) {
        if (finished || !opt.realtime) return;
        for (StreamGen& s : streams) {
            clock_tick(s, rel);
            for (uint32_t ti = 0; ti < s.threads.size(); ++ti) {
                TrackGen& t = s.threads[ti];
                for (int guard = 0; guard < 100000; ++guard) {
                    if (!t.hold.empty()) {
                        if (t.hold_until > rel) break;
                        t.buf.insert(t.buf.end(), t.hold.begin(), t.hold.end());
                        t.hold.clear();
                        flush_track(s, t, false);
                    }
                    // Generate the next tree; keep it back until it has "ended" on the consumer clock.
                    const size_t before = t.buf.size();
                    suppress_flush = true;
                    const int64_t e = gen_tree(s, ti);
                    suppress_flush = false;
                    if (e > rel) {
                        t.hold.assign(t.buf.begin() + static_cast<std::ptrdiff_t>(before), t.buf.end());
                        t.buf.resize(before);
                        t.hold_until = e;
                        break;
                    }
                    flush_track(s, t, false);
                }
                flush_track(s, t, true);
            }
            advance_background(s, rel);
            if (rel >= s.next_open_set) {
                emit_open_set(s, rel);
                s.next_open_set = rel + 100000000ll;  // ~10 Hz like the C++ producer
            }
            flush_track(s, s.bg, true);
            for (auto& f : s.fibers)
                if (f.alive) flush_track(s, f.t, true);
            // A fresh clock sample after the step's records (a live producer sends >= 10/s): consumers hold back
            // records newer than their latest sample until a sample covers them.
            if (rel >= s.next_live_clock) {
                emit_clock(s, rel);
                s.next_live_clock = rel + 100000000ll;
            }
            flush_stream(s, true);
        }
    }

    void finish() {
        if (finished) return;
        finished = true;
        for (StreamGen& s : streams) {
            int64_t end = 0;
            for (auto& t : s.threads) {
                if (!t.hold.empty()) {
                    t.buf.insert(t.buf.end(), t.hold.begin(), t.hold.end());
                    t.hold.clear();
                }
                end = std::max(end, t.now);
                flush_track(s, t, true);
            }
            for (auto& f : s.fibers)
                if (f.alive) flush_track(s, f.t, true);
            flush_track(s, s.bg, true);
            if (!opt.realtime) {
                // Zones still running at "save" time.
                advance_background(s, end);
                emit_open_set(s, end);
                if (s.threads.size() > 2) track_end(s, s.threads.back().id, s.threads.back().now + 1000);
                clock_tick(s, end + 1000000000ll);
            }
            if (opt.history) msg(s, P::Msg::HistoryEnd, {});
            flush_stream(s, true);
        }
    }

    void flush() {
        for (StreamGen& s : streams) {
            for (auto& t : s.threads) flush_track(s, t, true);
            for (auto& f : s.fibers)
                if (f.alive) flush_track(s, f.t, true);
            flush_track(s, s.bg, true);
            flush_stream(s, true);
        }
    }
};

SynthGenerator::SynthGenerator(const SynthOptions& opt, Sink sink)
    : impl_(std::make_unique<Impl>(opt, std::move(sink))) {}
SynthGenerator::~SynthGenerator() = default;
bool SynthGenerator::step(uint64_t zone_budget) { return impl_->step(zone_budget); }
void SynthGenerator::step_until(int64_t rel_ns) { impl_->step_until(rel_ns); }
void SynthGenerator::finish() { impl_->finish(); }
void SynthGenerator::flush() { impl_->flush(); }
bool SynthGenerator::done() const { return impl_->finished || impl_->target_reached(); }
uint64_t SynthGenerator::zones() const { return impl_->zones; }
uint64_t SynthGenerator::fiber_slices() const { return impl_->slices; }
uint64_t SynthGenerator::events() const { return impl_->events; }
uint64_t SynthGenerator::bytes() const { return impl_->bytes; }
const SynthOptions& SynthGenerator::options() const { return impl_->opt; }

}  // namespace svkt::viewer
