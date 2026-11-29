// `svkt gen`: writes a realistic synthetic multi-stream .svkt file without holding the trace in memory.
//
// Per stream (= process): several OS threads producing nested zone trees (up to depth ~12), a producer thread
// that posts work to worker threads (flows, also across streams), fibers with FiberSlices, counters, frame marks,
// messages, instants with args, runtime-named zones, TierCoverage, a Dropped range, open zones and a TrackEnd.
// Severities: about one zone in a thousand is an Error; the "miss" instants and every 1000th message are Warnings.
// Streams are written interleaved (round robin), each Events message <= 256 KiB, as a real capture would be.
#include "gen.hpp"

#include <svkt/protocol.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/platform.hpp>
// The library's version header (include/svkt), not on this target's include path (it links svkt::reader only).
#include "../../include/svkt/version.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <memory>
#include <vector>

namespace svkt::cli {

using namespace svkt::reader;
namespace P = svkt::proto;

namespace {

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint64_t next() {
        s += 0x9E3779B97F4A7C15ull;
        return P::splitmix64(s);
    }
    uint32_t below(uint32_t n) { return n ? static_cast<uint32_t>(next() % n) : 0; }
    double unit() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
    // log-uniform in [lo, hi]
    int64_t logu(double lo, double hi) { return static_cast<int64_t>(lo * std::pow(hi / lo, unit())); }
    bool chance(double p) { return unit() < p; }
};

// String ids (identical in every stream: each stream gets the same StringDefs).
struct Strings {
    std::vector<std::string> list;  // index = id - 1
    uint32_t add(std::string s) {
        list.push_back(std::move(s));
        return static_cast<uint32_t>(list.size());
    }
};

struct Loc {
    uint32_t id, name, func, file, line, color;
    uint8_t level;
};

struct TrackOut {
    uint64_t track_id = 0;
    std::vector<uint8_t> buf;  // Events payload being built (starts with the track id)
    int64_t now = 0;           // local ns
    uint32_t trees = 0;
};

struct CrossFlow {
    uint64_t id;
    int64_t realtime;  // when it began (realtime ns), used to place the consumer side
};

constexpr int kMaxDepth = 12;

class Generator {
public:
    explicit Generator(const GenOptions& o) : opt_(o), rng_(o.seed) {}

    GenResult run() {
        GenResult res;
        auto t_start = std::chrono::steady_clock::now();
        if (!fw_.open(opt_.output)) {
            res.error = fw_.error();
            return res;
        }
        setup_strings();
        const uint32_t S = std::max<uint32_t>(1, opt_.streams);
        const uint32_t T = std::max<uint32_t>(1, opt_.threads);
        streams_.resize(S);
        cross_.resize(S);
        for (uint32_t i = 0; i < S; ++i) init_stream(i, T);
        uint64_t last_report = 0;
        while (zones_ < opt_.zones && fw_.ok()) {
            for (uint32_t i = 0; i < S && zones_ < opt_.zones; ++i) {
                StreamGen& s = streams_[i];
                for (uint32_t t = 0; t < s.threads.size() && zones_ < opt_.zones; ++t) gen_tree(s, t);
            }
            if (!opt_.quiet && zones_ - last_report >= 5000000) {
                last_report = zones_;
                std::fprintf(stderr, "  %llu zones...\n", static_cast<unsigned long long>(zones_));
            }
        }
        for (auto& s : streams_) finish_stream(s);
        bool ok = fw_.close();
        res.zones = zones_;
        res.events = events_;
        res.bytes = fw_.bytes_written();
        res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
        if (!ok) res.error = fw_.error();
        return res;
    }

private:
    struct StreamGen {
        uint32_t sid = 0;
        uint64_t instance = 0;
        uint32_t pid = 0;
        double ns_per_tick = 1.0;   // advertised (Hello)
        double ticks_per_ns = 1.0;  // actual (slightly off the advertised value, as after calibration)
        uint64_t tick_base = 0;
        int64_t mono_base = 0;    // local monotonic ns at t = 0
        int64_t real_base = 0;    // realtime ns at t = 0
        int64_t next_clock = 0;   // next ClockSync time (relative ns)
        int64_t detail_from = 0;  // Detail zones only after this time (TierCoverage demo)
        std::vector<TrackOut> threads;
        std::vector<TrackOut> fibers;
        std::vector<int> fiber_depth;
        std::deque<std::pair<uint64_t, int64_t>> work;  // (flow id, begin time) posted to worker threads
        uint64_t flow_counter = 0;
        double memory_mb = 512;
        bool dropped_sent = false;
        std::string domain;
    };

    void setup_strings() {
        const char* names[] = {"frame",     "process_request", "decode",    "preprocess", "infer",      "postprocess",
                               "publish",   "resize",          "normalize", "layer_conv", "layer_relu", "nms",
                               "serialize", "kernel_a",        "kernel_b",  "memcpy",     "alloc",      "lock_wait",
                               "hash",      "coro_step",       "await_io",  "parse",      "fiber_body"};
        const char* files[] = {"pipeline.cpp", "inference.cpp", "io.cpp"};
        uint32_t file_ids[3];
        for (int i = 0; i < 3; ++i) file_ids[i] = str_.add(std::string("src/") + files[i]);
        const uint32_t colors[] = {0, 0x4caf50, 0x2196f3, 0, 0xff9800, 0, 0x9c27b0};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            Loc l;
            l.name = str_.add(names[i]);
            l.func = str_.add(std::string("svkt_demo::") + names[i]);
            l.file = file_ids[i % 3];
            l.line = static_cast<uint32_t>(100 + i * 17);
            l.color = colors[i % 7];
            l.level = i < 2 ? P::kLevelImportant : (i < 7 ? P::kLevelNormal : P::kLevelDetail);
            l.id = static_cast<uint32_t>(locs_.size() + 1);
            locs_.push_back(l);
        }
        key_image = str_.add("image_id");
        key_score = str_.add("score");
        key_camera = str_.add("camera");
        key_hit = str_.add("cache_hit");
        key_model = str_.add("model");
        key_key = str_.add("key");
        val_model = str_.add("resnet50-int8");
        name_queue = str_.add("queue_depth");
        name_mem = str_.add("memory_mb");
        name_camera = str_.add("camera0");
        name_miss = str_.add("cache_miss");
        name_handoff = str_.add("handoff");
        for (int i = 0; i < 256; ++i) dyn_names_.push_back(str_.add("tile_" + std::to_string(i)));
    }

    uint64_t ticks(const StreamGen& s, int64_t rel_ns) const {
        return s.tick_base + static_cast<uint64_t>(double(rel_ns) * s.ticks_per_ns);
    }

    void write_msg(const StreamGen& s, P::Msg type, const std::vector<uint8_t>& payload) {
        fw_.write_message(s.sid, type, payload);
    }

    void init_stream(uint32_t i, uint32_t T) {
        StreamGen& s = streams_[i];
        s.sid = i;
        s.instance = P::splitmix64(opt_.seed * 1000003ull + i) | 1;
        s.pid = 4000 + i * 17;
        const double npt[] = {0.4, 1.0, 0.3125};
        s.ns_per_tick = npt[i % 3];
        s.ticks_per_ns = (1.0 / s.ns_per_tick) * (1.0 + 2.5e-6 * double(i + 1));  // calibration error
        s.tick_base = 1000000000ull * (i + 7);
        const bool foreign = opt_.foreign_domain && i % 3 == 2;
        s.domain = foreign ? "svkt-gen-domain-B" : "svkt-gen-domain-A";
        // Same-domain streams share the monotonic clock; the foreign host's monotonic clock started elsewhere.
        const int64_t real0 = 1700000000000000000ll;
        s.mono_base = foreign ? 987654321000ll : 123456789000ll;
        s.real_base = real0 + 1000000ll * i;  // processes started 1 ms apart
        s.mono_base += 1000000ll * i;
        s.detail_from = 0;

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
        w.str(foreign ? "edge-box" : "gen-host");
        w.str(s.domain);
        w.str("svkt-gen " SVKT_VERSION_STRING);
        write_msg(s, P::Msg::Hello, m);
        // PROTOCOL 2.2: a file carries its clock samples before any event data. The synthetic tick clock is exactly
        // linear, so a sample at t = 0 plus one an hour ahead pin the mapping for everything generated (Hello's
        // ns_per_tick is deliberately a little off, as after calibration, and must not be what maps the early
        // events). The per-second samples written along the way lie on the same line.
        emit_clock(s, 0);
        emit_clock(s, 3600ll * 1000000000ll);
        s.next_clock = 1000000000ll;
        m.clear();
        w.u8(1);
        write_msg(s, P::Msg::HistoryBegin, m);
        for (size_t k = 0; k < str_.list.size(); ++k) {
            m.clear();
            w.u32(static_cast<uint32_t>(k + 1));
            w.str(str_.list[k]);
            write_msg(s, P::Msg::StringDef, m);
        }
        for (const Loc& l : locs_) {
            m.clear();
            w.u32(l.id);
            w.u32(l.name);
            w.u32(l.func);
            w.u32(l.file);
            w.u32(l.line);
            w.u32(l.color);
            w.u8(l.level);
            write_msg(s, P::Msg::SourceLocDef, m);
        }
        const char* tnames[] = {"main", "camera_rx", "worker", "io"};
        for (uint32_t t = 0; t < T; ++t) {
            TrackOut tr;
            tr.track_id = (uint64_t(i + 1) << 32) | (t + 1);
            tr.now = int64_t(rng_.below(100000));
            reset_buf(tr);
            s.threads.push_back(std::move(tr));
            std::string nm = t < 2 ? tnames[t] : std::string(tnames[2 + (t % 2)]) + "_" + std::to_string(t);
            emit_track_def(s, s.threads.back().track_id, P::TrackKind::Thread, 10000 + t, 0, nm);
        }
        for (uint32_t f = 0; f < opt_.fibers; ++f) {
            TrackOut tr;
            tr.track_id = (uint64_t(i + 1) << 32) | (0x10000u + f);
            reset_buf(tr);
            s.fibers.push_back(std::move(tr));
            s.fiber_depth.push_back(0);
            emit_track_def(s, s.fibers.back().track_id, P::TrackKind::Fiber, 0,
                           s.threads[std::min<uint32_t>(1, T - 1)].track_id, "conn " + std::to_string(f));
        }
    }

    // A buffer of its own, not init_stream's reused one: after clear(), g++ 15.2 at -O3 reports -Wstringop-overflow
    // inside std::vector::insert for the u64 that follows (a reallocation path that copies nothing when the vector is
    // empty).
    void emit_track_def(StreamGen& s, uint64_t track_id, P::TrackKind kind, uint64_t os_thread_id, uint64_t parent,
                        const std::string& name) {
        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u64(track_id);
        w.u8(static_cast<uint8_t>(kind));
        w.u64(os_thread_id);
        w.u64(parent);
        w.u64(ticks(s, 0));
        w.str(name);
        write_msg(s, P::Msg::TrackDef, m);
    }

    void emit_clock(StreamGen& s, int64_t rel) {
        std::vector<uint8_t> m;
        P::Writer w(m);
        w.u64(ticks(s, rel));
        w.u64(static_cast<uint64_t>(s.mono_base + rel));
        w.u64(static_cast<uint64_t>(s.real_base + rel));
        write_msg(s, P::Msg::ClockSync, m);
    }

    static void reset_buf(TrackOut& t) {
        t.buf.clear();
        P::Writer w(t.buf);
        w.u64(t.track_id);
    }

    void flush(StreamGen& s, TrackOut& t, bool force) {
        if (t.buf.size() > 8 && (force || t.buf.size() >= P::kEventsSplitSize)) {
            write_msg(s, P::Msg::Events, t.buf);
            reset_buf(t);
        }
    }

    // Advances the ClockSync schedule (one sample per second of generated time).
    void clock_tick(StreamGen& s, int64_t rel) {
        while (rel >= s.next_clock) {
            emit_clock(s, s.next_clock);
            s.next_clock += 1000000000ll;
        }
    }

    void zone_rec(StreamGen& s, TrackOut& t, const Loc& l, uint16_t depth, int64_t b, int64_t e, uint32_t name_id,
                  const std::vector<std::pair<uint8_t, uint64_t>>& flows, int args_kind) {
        P::Writer w(t.buf);
        size_t tok = w.begin_record(P::Rec::Zone);
        uint16_t flags = 0;
        if (!flows.empty()) flags |= P::flags::HasFlows;
        if (args_kind) flags |= P::flags::HasArgs;
        // Severity demo: about one zone in a thousand is an error (deterministic: the random sequence is unchanged).
        if (zones_ % 997 == 996) flags |= P::severity_to_flags(P::Severity::Error);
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
        ++zones_;
        ++events_;
        flush(s, t, false);
    }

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
        aw.u8(0);  // count placeholder
        key(key_image, P::ArgType::I64, 8);
        aw.i64(static_cast<int64_t>(rng_.below(1000000)));
        if (kind >= 2) {
            key(key_score, P::ArgType::F64, 8);
            aw.f64(rng_.unit());
            std::string cam = "cam" + std::to_string(rng_.below(4));
            key(key_camera, P::ArgType::StrInline, static_cast<uint16_t>(cam.size()));
            aw.bytes(cam.data(), cam.size());
            key(key_hit, P::ArgType::Bool, 1);
            aw.u8(rng_.below(2) ? 1 : 0);
            key(key_model, P::ArgType::StrId, 4);
            aw.u32(val_model);
        }
        a[0] = count;
        w.u16(static_cast<uint16_t>(a.size()));
        w.bytes(a.data(), a.size());
    }

    // Generates one zone (and its subtree) beginning at `b`; returns its end.
    int64_t gen_zone(StreamGen& s, TrackOut& t, uint32_t thread_idx, int depth, int64_t b, int loc_hint) {
        const Loc* l;
        if (depth == 0) l = &locs_[thread_idx == 0 ? 0 : 1];
        else if (depth == 1) l = &locs_[2 + rng_.below(5)];
        else if (depth == 2) l = &locs_[7 + rng_.below(6)];
        else l = &locs_[13 + rng_.below(6)];
        if (loc_hint >= 0) l = &locs_[static_cast<size_t>(loc_hint)];

        int max_children = depth == 0 ? 6 : depth == 1 ? 4 : depth < 4 ? 3 : (depth < kMaxDepth ? 2 : 0);
        int nchild = max_children ? static_cast<int>(rng_.below(static_cast<uint32_t>(max_children) + 1)) : 0;
        if (depth >= 3 && rng_.chance(0.45)) nchild = 0;
        if (zones_ >= opt_.zones) nchild = 0;
        int64_t cur = b + rng_.logu(100, 3000);
        std::vector<std::pair<uint8_t, uint64_t>> flows;
        uint64_t posted = 0;
        // Producer thread roots post work to workers (flow begin) and to the next process (cross-stream flow).
        if (depth == 0 && thread_idx == 0) {
            posted = P::make_flow_id(s.instance, ++s.flow_counter);
            flows.emplace_back(uint8_t(P::FlowPhase::Begin), posted);
            if (streams_.size() > 1 && rng_.chance(0.3)) {
                uint64_t xid = P::make_flow_id(s.instance, ++s.flow_counter);
                flows.emplace_back(uint8_t(P::FlowPhase::Begin), xid);
                auto& q = cross_[(s.sid + 1) % streams_.size()];
                if (q.size() < 1024) q.push_back(CrossFlow{xid, s.real_base + b});
            }
        }
        // Worker roots consume posted work (flow end) - possibly from another process.
        if (depth == 0 && thread_idx > 0) {
            if (!s.work.empty() && rng_.chance(0.7)) {
                flows.emplace_back(uint8_t(P::FlowPhase::End), s.work.front().first);
                s.work.pop_front();
            } else if (thread_idx == 1 && !cross_[s.sid].empty()) {
                flows.emplace_back(uint8_t(P::FlowPhase::End), cross_[s.sid].front().id);
                cross_[s.sid].pop_front();
            }
        }
        for (int c = 0; c < nchild; ++c) {
            // Fibers: a worker thread runs a coroutine for a while (FiberSlice at this depth + fiber zones).
            int64_t fe = -1;
            if (depth == 1 && thread_idx > 1 && !s.fibers.empty() && rng_.chance(0.08))
                fe = gen_fiber_slice(s, t, depth + 1, cur);
            cur = fe >= 0 ? fe : gen_zone(s, t, thread_idx, depth + 1, cur, -1);
            cur += rng_.logu(50, 2000);
        }
        if (nchild == 0) cur += rng_.logu(800, depth == 0 ? 2000000 : 150000);
        int64_t e = cur + rng_.logu(100, 5000);
        // Standalone flow step inside the producer's "publish" (bound lazily to the innermost zone).
        if (posted && rng_.chance(0.5)) {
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
            ++events_;
        }
        if (posted && s.work.size() < 4096) s.work.emplace_back(posted, b);
        // Instants with args on workers.
        if (depth == 2 && rng_.chance(0.02)) {
            P::Writer w(t.buf);
            size_t tok = w.begin_record(P::Rec::Instant);
            w.u8(P::kLevelNormal);
            // A miss is a warning.
            w.u16(static_cast<uint16_t>(P::flags::HasArgs | P::severity_to_flags(P::Severity::Warning)));
            w.u32(0);
            w.u32(name_miss);
            w.u64(ticks(s, b + (e - b) / 3));
            write_args(w, 1);
            w.end_record(tok);
            ++events_;
        }
        uint32_t name_id = 0;
        if (depth == 2 && l->id == 10 && rng_.chance(0.5)) name_id = dyn_names_[rng_.below(256)];  // runtime name
        int args_kind = (depth <= 1 && rng_.chance(0.1)) ? (rng_.chance(0.5) ? 2 : 1) : 0;
        // TierCoverage demo: Detail zones are absent from the oldest part of the history.
        bool keep = l->level > P::kLevelDetail || b >= s.detail_from;
        if (keep) zone_rec(s, t, *l, static_cast<uint16_t>(depth), b, e, name_id, flows, args_kind);
        return e;
    }

    // Returns the slice end, or -1 if no fiber is free at time b (a fiber runs on one thread at a time).
    int64_t gen_fiber_slice(StreamGen& s, TrackOut& t, int thread_depth, int64_t b) {
        uint32_t start = rng_.below(static_cast<uint32_t>(s.fibers.size()));
        uint32_t fi = ~0u;
        for (uint32_t k = 0; k < s.fibers.size(); ++k) {
            uint32_t c = (start + k) % static_cast<uint32_t>(s.fibers.size());
            if (s.fibers[c].now < b) {
                fi = c;
                break;
            }
        }
        if (fi == ~0u) return -1;
        TrackOut& f = s.fibers[fi];
        int64_t cur = b + rng_.logu(100, 1000);
        int n = 1 + static_cast<int>(rng_.below(3));
        for (int k = 0; k < n; ++k) {
            int64_t zb = cur;
            int64_t inner_end = zb + rng_.logu(500, 2000);
            int64_t ie = inner_end + rng_.logu(1000, 50000);
            zone_rec(s, f, locs_[20 + rng_.below(2)], 1, inner_end, ie, 0, {}, 0);  // await_io / parse at depth 1
            int64_t ze = ie + rng_.logu(200, 3000);
            zone_rec(s, f, locs_[19], 0, zb, ze, 0, {}, 0);  // coro_step at depth 0
            cur = ze + rng_.logu(100, 1000);
        }
        int64_t e = cur + rng_.logu(100, 1000);
        f.now = e;
        P::Writer w(t.buf);
        size_t tok = w.begin_record(P::Rec::FiberSlice);
        w.u64(f.track_id);
        w.u16(static_cast<uint16_t>(thread_depth));
        w.u64(ticks(s, b));
        w.u64(ticks(s, e));
        w.end_record(tok);
        ++events_;
        flush(s, f, false);
        return e;
    }

    void gen_tree(StreamGen& s, uint32_t ti) {
        TrackOut& t = s.threads[ti];
        int64_t b = t.now + rng_.logu(1000, 200000);
        // Workers do not start a task before it was posted (keeps flow arrows pointing forward).
        if (ti > 0 && !s.work.empty()) b = std::max(b, s.work.front().second + 20000);
        if (ti == 1 && s.work.empty() && !cross_[s.sid].empty()) {
            int64_t from = cross_[s.sid].front().realtime - s.real_base + 20000;
            b = std::max(b, from);
        }
        clock_tick(s, b);
        if (t.trees == 0 && ti == 0) s.detail_from = b + 200000000ll;  // first 200 ms: Normal+ only
        int64_t e = gen_zone(s, t, ti, 0, b, -1);
        t.now = e;
        ++t.trees;
        if (ti == 0) {
            // Frame mark, counters and occasional log messages on the main thread.
            P::Writer w(t.buf);
            size_t tok = w.begin_record(P::Rec::Frame);
            w.u8(P::kLevelImportant);
            w.u16(0);
            w.u32(0);
            w.u32(name_camera);
            w.u64(ticks(s, b));
            w.end_record(tok);
            s.memory_mb = std::clamp(s.memory_mb + (rng_.unit() - 0.5) * 8.0, 128.0, 4096.0);
            for (int c = 0; c < 2; ++c) {
                tok = w.begin_record(P::Rec::Counter);
                w.u8(P::kLevelNormal);
                w.u16(0);
                w.u32(0);
                w.u32(c == 0 ? name_queue : name_mem);
                w.u64(ticks(s, e));
                w.f64(c == 0 ? double(s.work.size()) : s.memory_mb);
                w.end_record(tok);
            }
            events_ += 3;
            if (t.trees % 100 == 0) {
                tok = w.begin_record(P::Rec::Message);
                w.u8(t.trees % 1000 == 0 ? P::kLevelImportant : P::kLevelNormal);
                w.u16(t.trees % 1000 == 0 ? P::severity_to_flags(P::Severity::Warning) : uint16_t(0));
                w.u32(0);
                w.u32(t.trees % 1000 == 0 ? 0xff5722 : 0);
                w.u64(ticks(s, e));
                w.str("processed " + std::to_string(t.trees) + " frames, queue " + std::to_string(s.work.size()));
                w.end_record(tok);
                ++events_;
            }
            flush(s, t, false);
            if (!s.dropped_sent && t.trees == 50 && s.threads.size() > 2) {
                // The producer lost some records of one thread (slow consumer).
                std::vector<uint8_t> m;
                P::Writer mw(m);
                mw.u64(s.threads[2].track_id);
                mw.u64(1234);
                mw.u64(ticks(s, b - 5000000));
                mw.u64(ticks(s, b - 4000000));
                write_msg(s, P::Msg::Dropped, m);
                s.dropped_sent = true;
            }
        }
    }

    void finish_stream(StreamGen& s) {
        // TierCoverage: per thread, tier 1 (Normal+) for the oldest 200 ms, tier 0 afterwards.
        std::vector<uint8_t> m;
        P::Writer w(m);
        int64_t end = 0;
        for (auto& t : s.threads) end = std::max(end, t.now);
        for (auto& t : s.threads) {
            m.clear();
            w.u64(t.track_id);
            w.u8(1);
            w.u8(P::kLevelNormal);
            w.u64(ticks(s, 0));
            w.u64(ticks(s, s.detail_from));
            w.u64(0);
            write_msg(s, P::Msg::TierCoverage, m);
            m.clear();
            w.u64(t.track_id);
            w.u8(0);
            w.u8(P::kLevelDetail);
            w.u64(ticks(s, s.detail_from));
            w.u64(ticks(s, end));
            w.u64(0);
            write_msg(s, P::Msg::TierCoverage, m);
        }
        for (auto& t : s.threads) flush(s, t, true);
        for (auto& f : s.fibers) flush(s, f, true);
        // Open zones on thread 1: a request that is still running at "save" time.
        if (s.threads.size() > 1) {
            TrackOut& t = s.threads[1];
            int64_t b = t.now + 10000;
            for (int d = 0; d < 2; ++d) {
                P::Writer rw(t.buf);
                size_t tok = rw.begin_record(P::Rec::OpenZone);
                rw.u8(d == 0 ? P::kLevelImportant : P::kLevelNormal);
                rw.u16(static_cast<uint16_t>(d));
                rw.u32(d == 0 ? locs_[1].id : locs_[4].id);
                rw.u32(0);
                rw.u64(ticks(s, b + d * 5000));
                rw.end_record(tok);
                ++events_;
            }
            flush(s, t, true);
        }
        clock_tick(s, end + 1000000000ll);
        // The last worker thread exited.
        if (s.threads.size() > 2) {
            m.clear();
            w.u64(s.threads.back().track_id);
            w.u64(ticks(s, s.threads.back().now + 1000));
            write_msg(s, P::Msg::TrackEnd, m);
        }
        m.clear();
        write_msg(s, P::Msg::HistoryEnd, m);
    }

    GenOptions opt_;
    Rng rng_;
    FileWriter fw_;
    Strings str_;
    std::vector<Loc> locs_;
    std::vector<uint32_t> dyn_names_;
    std::vector<StreamGen> streams_;
    std::vector<std::deque<CrossFlow>> cross_;  // per destination stream
    uint64_t zones_ = 0, events_ = 0;
    uint32_t key_image = 0, key_score = 0, key_camera = 0, key_hit = 0, key_model = 0, key_key = 0, val_model = 0;
    uint32_t name_queue = 0, name_mem = 0, name_camera = 0, name_miss = 0, name_handoff = 0;
};

}  // namespace

GenResult generate(const GenOptions& opt) { return Generator(opt).run(); }

}  // namespace svkt::cli
