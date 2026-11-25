// soak_ctl: validator and control tool for the round-4 soak.
//   soak_ctl validate FILE [--edge-ms W]          checks a .svkt file, prints a report, exit 0 ok / 3 problems / 1 load error
//   soak_ctl saverequest HOST:PORT [json] [--timeout S]   sends a SaveRequest, prints the Response
//   soak_ctl level HOST:PORT LEVEL SECONDS        connects, SetStreamLevel, reads for SECONDS, Bye
#include <svkt/reader/connection.hpp>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace svkt::reader;
namespace P = svkt::proto;

namespace {

double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct Edges {
    std::vector<int64_t> t;  // timeline
    void add(int64_t x) {
        if (x != kTimeMin && x != kTimeMax) t.push_back(x);
    }
    void finish() { std::sort(t.begin(), t.end()); }
    bool near(int64_t x, int64_t w) const {
        auto it = std::lower_bound(t.begin(), t.end(), sat_sub(x, w));
        return it != t.end() && *it <= sat_add(x, w);
    }
};

int validate(const std::string& path, int64_t W) {
    TraceModel m;
    std::string err;
    const double t0 = now_s();
    if (!m.load_file(path, &err)) {
        std::printf("LOAD_ERROR %s: %s\n", path.c_str(), err.c_str());
        return 1;
    }
    m.ingest_all();
    const double load_s = now_s() - t0;
    int problems = 0;
    std::string src_err;
    for (const auto& s : m.sources())
        if (!s.error.empty()) src_err += s.error + "; ";
    std::printf("file %s loaded in %.2f s, streams %zu, zones %llu, events %llu%s%s\n", path.c_str(), load_s,
                m.streams().size(), (unsigned long long)m.total_zones(), (unsigned long long)m.total_events(),
                src_err.empty() ? "" : ", SOURCE ERROR: ", src_err.c_str());
    if (!src_err.empty()) ++problems;

    // ---- edges (timeline) ----
    Edges global;
    std::vector<Edges> per_track(m.tracks().size());
    std::vector<std::vector<std::pair<int64_t, int64_t>>> reduced(
        m.tracks().size());  // timeline ranges with min_level > 0
    uint64_t unnamed_fibers = 0, fibers_total = 0, ended_fibers = 0;
    std::vector<std::vector<std::pair<int64_t, int64_t>>> stream_reduced(m.streams().size());
    for (const auto& sp : m.streams()) {
        const Stream& s = *sp;
        uint64_t open = 0, fibers = 0;
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            open += t.open_zones().size();
            if (t.is_fiber()) {
                ++fibers;
                ++fibers_total;
                if (t.name.rfind("fiber ", 0) == 0) ++unnamed_fibers;
                if (t.t_end != kTimeMax) ++ended_fibers;
            }
        }
        std::printf(
            "stream %u '%s' pid %u: tracks %zu (fibers %llu) zones %llu overflow %llu open %llu msgs %zu dropped %llu "
            "dups %llu "
            "malformed %llu span %.1f s align %s\n",
            s.index, s.info.process_name.c_str(), s.info.pid, s.tracks().size(), (unsigned long long)fibers,
            (unsigned long long)s.zone_count(), (unsigned long long)s.overflow_count(), (unsigned long long)open,
            s.messages().size(), (unsigned long long)s.dropped_count(), (unsigned long long)s.duplicates_dropped(),
            (unsigned long long)s.malformed_count(),
            s.first_ns() <= s.last_ns() ? double(s.last_ns() - s.first_ns()) / 1e9 : 0.0,
            align_method_name(s.alignment.method));
        if (s.malformed_count()) {
            std::printf("PROBLEM malformed records in stream %u: %llu\n", s.index,
                        (unsigned long long)s.malformed_count());
            ++problems;
        }
        global.add(s.to_timeline(s.first_ns()));
        global.add(s.to_timeline(s.last_ns()));
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            Edges& e = per_track[ti];
            auto both = [&](int64_t local) {
                if (local == kTimeMin || local == kTimeMax) return;
                const int64_t tl = s.to_timeline(local);
                e.add(tl);
                global.add(tl);
            };
            const bool pipeline =
                !t.is_fiber() && (t.name.rfind("camera", 0) == 0 || t.name.rfind("decode", 0) == 0 ||
                                  t.name.rfind("worker", 0) == 0 || t.name.rfind("publisher", 0) == 0);
            for (const TierRange& r : t.tier_coverage()) {
                if (pipeline) {
                    both(r.t_first);
                    both(r.t_last);
                } else {
                    if (r.t_first != kTimeMin) e.add(s.to_timeline(r.t_first));
                    if (r.t_last != kTimeMax) e.add(s.to_timeline(r.t_last));
                }
                if (r.min_level > 0) {
                    reduced[ti].push_back({s.to_timeline(r.t_first), s.to_timeline(r.t_last)});
                    stream_reduced[s.index].push_back({s.to_timeline(r.t_first), s.to_timeline(r.t_last)});
                }
            }
            for (const DroppedRange& d : t.dropped()) {
                both(d.t_from);
                both(d.t_to);
            }
            both(t.evicted_before());
            if (pipeline && t.t_end != kTimeMax) global.add(s.to_timeline(t.t_end));
            e.add(s.to_timeline(s.first_ns()));
            e.add(s.to_timeline(s.last_ns()));
            if (t.first_ns() <= t.last_ns()) {
                e.add(s.to_timeline(t.first_ns()));
                e.add(s.to_timeline(t.last_ns()));
            }
        }
    }
    std::printf("fiber tracks %llu: unnamed ('fiber <id>') %llu, ended %llu\n", (unsigned long long)fibers_total,
                (unsigned long long)unnamed_fibers, (unsigned long long)ended_fibers);
    // level-change messages apply to every track
    std::vector<int64_t> lvl_msgs;
    std::vector<std::pair<int64_t, int>> lvl_changes;
    for (const auto& sp : m.streams())
        for (const auto& blk : sp->messages().blocks())
            for (const LogMessage& msg : blk) {
                const std::string_view txt = m.message_text(sp->index, msg);
                if (txt.substr(0, 15) == "soak: min_level") lvl_msgs.push_back(sp->to_timeline(msg.t));
                if (txt.substr(0, 19) == "soak: min_level -> ")
                    lvl_changes.push_back({sp->to_timeline(msg.t), std::atoi(std::string(txt.substr(19)).c_str())});
            }
    std::sort(lvl_changes.begin(), lvl_changes.end());
    std::vector<std::pair<int64_t, int64_t>> lvl_reduced;
    for (size_t i = 0; i < lvl_changes.size(); ++i)
        if (lvl_changes[i].second > 0)
            lvl_reduced.push_back(
                {lvl_changes[i].first, i + 1 < lvl_changes.size() ? lvl_changes[i + 1].first + 1000000000 : kTimeMax});
    // a reduced level that was active when the data begins (the "-> N" message aged out): unknown, treat the start as reduced
    if (!lvl_changes.empty() && lvl_changes.front().second == 0)
        lvl_reduced.push_back({kTimeMin, lvl_changes.front().first + 1000000000});
    auto in_reduced = [&](uint32_t ti, int64_t x) {
        // fiber records live in the buffers of whichever OS threads ran them: any thread's reduced range may apply
        const auto& rr = m.track(ti).is_fiber() ? stream_reduced[m.track(ti).stream] : reduced[ti];
        for (const auto& r : rr)
            if (x >= r.first && x <= sat_add(r.second, W)) return true;
        for (const auto& r : lvl_reduced)
            if (x >= r.first && x <= r.second) return true;
        return false;
    };
    for (auto& e : per_track) {
        for (int64_t x : lvl_msgs) e.add(x);
        e.finish();
    }
    for (int64_t x : lvl_msgs) global.add(x);
    global.finish();

    // ---- flows ----
    struct FlowAgg {
        uint8_t phases = 0;  // bit per phase
        int64_t tmin = kTimeMax, tmax = kTimeMin;
        uint32_t npts = 0;
        uint32_t streams = 0;    // bitmask
        bool thread_pt = false;  // has a point on a thread track (pipeline flow); else fiber wake flow
        bool camera = false;     // begins on a camera track (a frame through the pipeline)
        bool dropped = false;    // ended on a camera / decode / worker track: a queue-full drop, not published
        bool pub_step = false;   // a step on the publisher: sent by HTTP, the Python app ends it
    };
    std::unordered_map<uint64_t, FlowAgg> flows;
    flows.reserve(m.flow_point_count() / 3 + 16);
    m.for_each_flow_point([&](uint32_t, const FlowPointData& fp) {
        const Track& t = m.track(fp.track);
        const int64_t tl = m.stream(t.stream).to_timeline(fp.t);
        FlowAgg& a = flows[fp.flow_id];
        a.phases |= static_cast<uint8_t>(1u << (fp.phase & 7));
        a.tmin = std::min(a.tmin, tl);
        a.tmax = std::max(a.tmax, tl);
        a.npts++;
        a.streams |= 1u << (t.stream & 31);
        if (!t.is_fiber()) a.thread_pt = true;
        if (fp.phase == 1 && !t.is_fiber() && t.name.rfind("camera", 0) == 0) a.camera = true;
        if (fp.phase == 3 && !t.is_fiber() &&
            (t.name.rfind("camera", 0) == 0 || t.name.rfind("decode", 0) == 0 || t.name.rfind("worker", 0) == 0))
            a.dropped = true;
        if (fp.phase == 2 && !t.is_fiber() && t.name.rfind("publisher", 0) == 0) a.pub_step = true;
    });
    int64_t head_cut = kTimeMin, tail_cut = kTimeMax;
    for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
        const Track& t = m.track(ti);
        if (t.is_fiber() || t.first_ns() > t.last_ns()) continue;
        if (!(t.name.rfind("camera", 0) == 0 || t.name.rfind("decode", 0) == 0 || t.name.rfind("publisher", 0) == 0))
            continue;
        const Stream& s = m.stream(t.stream);
        head_cut = std::max(head_cut, s.to_timeline(t.first_ns()));
        tail_cut = std::min(tail_cut, s.to_timeline(t.last_ns()));
    }
    std::printf("pipeline data extent: head_cut %.3f s, tail_cut %.3f s (relative to timeline start)\n",
                head_cut == kTimeMin ? 0.0 : double(head_cut - m.timeline_first()) / 1e9,
                tail_cut == kTimeMax ? 0.0 : double(tail_cut - m.timeline_first()) / 1e9);
    int64_t first_complete = kTimeMax, last_complete = kTimeMin;
    int64_t latency_max = 0;  // longest begin-to-end of a complete frame (reported only)
    // Published frames (camera begin, end), sorted by begin. Not the frames dropped at a full queue: they end at
    // once on the dropping thread and would overtake every frame still queued for the publisher.
    std::vector<std::pair<int64_t, int64_t>> frames;
    uint64_t complete = 0, cross_stream = 0;
    for (auto& [id, a] : flows) {
        if ((a.phases & 0x2) && (a.phases & 0x8)) {
            ++complete;
            if (a.thread_pt) {
                first_complete = std::min(first_complete, a.tmin);
                last_complete = std::max(last_complete, a.tmax);
                if (a.camera && !a.dropped) {
                    latency_max = std::max(latency_max, a.tmax - a.tmin);
                    frames.push_back({a.tmin, a.tmax});
                }
            }
            if ((a.streams & (a.streams - 1)) != 0) ++cross_stream;
        }
    }
    std::sort(frames.begin(), frames.end());
    std::printf("pipeline latency max %.3f s (complete frames %zu)\n", double(latency_max) / 1e9, frames.size());
    // Frames in flight at a cut (the data's head or tail, or a min_level change that filters their Normal flow
    // points): the publisher drains its queue in order (the soak's queues are FIFO, the workers reorder by
    // milliseconds), so whether a frame was in flight is judged against its neighbours, not a fixed window:
    // - begun, not ended, cut at x: it began after the newest frame that completed by x (minus W);
    // - ended, not begun, its begin cut at y: it ended before the first frame begun after y completed (plus W).
    auto newest_begin_done_by = [&](int64_t x) {  // newest begin among complete frames that ended by x
        int64_t r = kTimeMin;
        for (const auto& f : frames)
            if (f.second <= x) r = std::max(r, f.first);
        return r;
    };
    auto first_end_begun_after = [&](int64_t y) {  // earliest end among complete frames begun at or after y
        int64_t r = kTimeMax;
        for (auto it = std::lower_bound(frames.begin(), frames.end(), std::make_pair(y, kTimeMin)); it != frames.end();
             ++it)
            r = std::min(r, it->second);
        return r;
    };
    // Flow points are Normal: only min_level >= 2 filters them. Ranges [raise, restore]; a reduced level already
    // active when the data begins (its "-> N" message aged out) is unknown: treated as filtering.
    struct Cut {
        int64_t at, frontier;
    };
    std::vector<Cut> raises, restores;  // begun-not-ended cut at a raise; begin cut before a restore
    for (size_t i = 0; i < lvl_changes.size(); ++i) {
        const bool filtering = lvl_changes[i].second >= 2;
        if (filtering) raises.push_back({lvl_changes[i].first, newest_begin_done_by(lvl_changes[i].first)});
        if (lvl_changes[i].second < 2 && (i > 0 ? lvl_changes[i - 1].second >= 2 : true))
            restores.push_back({lvl_changes[i].first, first_end_begun_after(lvl_changes[i].first)});
    }
    int64_t tail_frontier = newest_begin_done_by(kTimeMax);
    int64_t head_frontier = first_end_begun_after(head_cut == kTimeMin ? kTimeMin : head_cut);
    // No frame takes longer than the longest latency seen: a frontier never lies further from its cut (where no
    // published frame is near a cut, e.g. older tiers without Normal records, the neighbour would be far off).
    for (Cut& c : raises) c.frontier = std::max(c.frontier, sat_sub(c.at, latency_max));
    for (Cut& c : restores) c.frontier = std::min(c.frontier, sat_add(c.at, latency_max));
    if (tail_cut != kTimeMax) tail_frontier = std::max(tail_frontier, sat_sub(tail_cut, latency_max));
    if (head_cut != kTimeMin) head_frontier = std::min(head_frontier, sat_add(head_cut, latency_max));
    const bool has_begin_any = !frames.empty();
    if (has_begin_any) {
        const auto rel = [&](int64_t x) { return double(x - m.timeline_first()) / 1e9; };
        std::printf("in-flight frontiers: first published frame begun %.3f s, head %.3f s, tail %.3f s",
                    rel(frames.front().first), head_frontier == kTimeMax ? 0.0 : rel(head_frontier),
                    rel(tail_frontier));
        for (const Cut& c : raises) std::printf(", raise %.3f (%.3f)", rel(c.at), rel(c.frontier));
        for (const Cut& c : restores) std::printf(", restore %.3f (%.3f)", rel(c.at), rel(c.frontier));
        std::printf("\n");
    }
    auto end_cut_explained = [&](const FlowAgg& a) {  // begun, end missing: in flight at the tail or a raise
        if (!has_begin_any) return false;
        if (a.tmin > sat_sub(tail_frontier, W)) return true;
        if (a.tmin < sat_add(frames.front().first, W)) return true;  // its end fell before the data (older tier)
        for (const Cut& c : raises)
            if (a.tmin > sat_sub(c.frontier, W) && a.tmin <= sat_add(c.at, W)) return true;
        return false;
    };
    auto begin_cut_explained = [&](const FlowAgg& a) {  // begin missing: cut at the head or inside a range
        if (!has_begin_any) return false;
        if (a.tmax < sat_add(head_frontier, W)) return true;
        for (const Cut& c : restores)
            if (a.tmax >= sat_sub(c.at, W) && a.tmax < sat_add(c.frontier, W)) return true;
        return false;
    };
    uint64_t inc_head = 0, inc_tail = 0, inc_edge = 0, inc_unexpl = 0, inc_unexpl_wake = 0, inc_xproc = 0, inc_lvl = 0;
    uint64_t inc_flight = 0;
    std::map<std::string, uint64_t> unexpl_kind;
    std::vector<uint64_t> unexpl_ids;
    for (auto& [id, a] : flows) {
        if ((a.phases & 0x2) && (a.phases & 0x8)) continue;
        auto in_lvl = [&](int64_t x) {  // a point inside a filtering range (level >= 2)
            for (size_t i = 0; i < lvl_changes.size(); ++i) {
                if (lvl_changes[i].second < 2) continue;
                const int64_t end = i + 1 < lvl_changes.size() ? lvl_changes[i + 1].first : kTimeMax;
                if (x >= lvl_changes[i].first && x <= sat_add(end, W)) return true;
            }
            return !lvl_changes.empty() && lvl_changes.front().second == 0 &&
                   x <= sat_add(lvl_changes.front().first, W);
        };
        const bool no_begin = !(a.phases & 0x2), no_end = !(a.phases & 0x8);
        if (a.tmax < sat_add(first_complete, W) || (head_cut != kTimeMin && a.tmin < sat_add(head_cut, W))) ++inc_head;
        else if (a.tmin > sat_sub(last_complete, W) || (tail_cut != kTimeMax && a.tmax > sat_sub(tail_cut, W)))
            ++inc_tail;
        else if (in_lvl(a.tmin) || in_lvl(a.tmax)) ++inc_lvl;
        // (begin cut, sent by HTTP: in a file of this process only, the end is in the Python app's stream)
        else if (a.thread_pt && (!no_begin || begin_cut_explained(a)) &&
                 (!no_end || end_cut_explained(a) || (no_begin && m.streams().size() == 1 && a.pub_step)))
            ++inc_flight;
        else if (global.near(a.tmin, W) || global.near(a.tmax, W)) ++inc_edge;
        else if (m.streams().size() == 1 && (a.phases & 0x2) && (a.phases & 0x4) && !(a.phases & 0x8) && a.npts >= 4)
            ++inc_xproc;
        else if (!a.thread_pt) {
            ++inc_unexpl_wake;
            if (unexpl_ids.size() < 3) unexpl_ids.push_back(id);
        } else {
            ++inc_unexpl;
            if (unexpl_ids.size() < 16) unexpl_ids.push_back(id);
            std::string k;
            for (int ph = 1; ph <= 3; ++ph)
                if (a.phases & (1u << ph)) k += "ph" + std::to_string(ph);
            unexpl_kind[k + " streams" + std::to_string(a.streams)]++;
        }
    }
    std::printf(
        "flows: %zu ids, %zu points, complete %llu (cross-stream %llu), incomplete: before-first-complete %llu, "
        "after-last-complete %llu, near-edge %llu, in-reduced-level %llu, in-flight-at-cut %llu, other-process-end "
        "%llu, UNEXPLAINED pipeline %llu, unexplained fiber-only (wake) %llu\n",
        flows.size(), m.flow_point_count(), (unsigned long long)complete, (unsigned long long)cross_stream,
        (unsigned long long)inc_head, (unsigned long long)inc_tail, (unsigned long long)inc_edge,
        (unsigned long long)inc_lvl, (unsigned long long)inc_flight, (unsigned long long)inc_xproc,
        (unsigned long long)inc_unexpl, (unsigned long long)inc_unexpl_wake);
    for (const auto& [k, v] : unexpl_kind)
        std::printf("  unexplained kind %s: %llu\n", k.c_str(), (unsigned long long)v);
    const int64_t origin = m.timeline_first();
    for (uint64_t id : unexpl_ids) {
        std::printf("  unexplained flow 0x%llx:", (unsigned long long)id);
        for (const ResolvedFlowPoint& rp : m.flow_chain(id))
            std::printf(" [ph%u %s @%.6f s%s]", rp.phase, m.track(rp.track).name.c_str(),
                        double(rp.t_timeline - origin) / 1e9, rp.bound ? "" : " unbound");
        std::printf("\n");
    }
    if (inc_unexpl) ++problems;

    // ---- nesting: generic containment + "process" child counts ----
    uint64_t checked = 0, uncontained = 0, uncontained_edge = 0, proc = 0, proc_ok = 0, proc_bad = 0, proc_bad_edge = 0;
    uint64_t bad_order = 0, reduced_skip = 0;
    std::vector<std::string> samples;
    for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
        const Track& t = m.track(ti);
        const Stream& s = m.stream(t.stream);
        const auto& lanes = t.lanes();
        for (size_t d = 0; d < lanes.size(); ++d) {
            for (const auto& blk : lanes[d].blocks())
                for (const Zone& z : blk.z)
                    if (z.end < z.begin) ++bad_order;
        }
        for (size_t d = 1; d < lanes.size(); ++d) {
            const ZoneLane& parent = lanes[d - 1];
            for (const auto& blk : lanes[d].blocks()) {
                for (const Zone& z : blk.z) {
                    ++checked;
                    bool ok = false;
                    ZoneLane::Pos p = parent.lower_bound_begin(z.begin + 1);
                    if (!(p == parent.begin_pos())) {
                        parent.prev(p);
                        if (parent.valid(p)) {
                            const Zone& pz = parent.at(p);
                            if (pz.begin <= z.begin && pz.end >= z.end) ok = true;
                        }
                    }
                    if (!ok)
                        for (const Zone& oz : t.open_zones())
                            if (oz.depth + 1u == d && oz.begin <= z.begin) ok = true;
                    if (!ok && in_reduced(ti, s.to_timeline(z.begin))) {
                        ok = true;
                        ++reduced_skip;
                    }
                    if (!ok) {
                        const int64_t tb = s.to_timeline(z.begin), te = s.to_timeline(z.end);
                        if (per_track[ti].near(tb, W) || per_track[ti].near(te, W) || tb < sat_add(first_complete, W) ||
                            te > sat_sub(last_complete, W) || te > sat_sub(tail_cut, W))
                            ++uncontained_edge;
                        else {
                            ++uncontained;
                            if (samples.size() < 10) {
                                char b[512];
                                std::snprintf(b, sizeof b,
                                              "uncontained: track '%s' depth %zu zone '%.*s' @%.6f s dur %.1f us",
                                              t.name.c_str(), d, int(m.zone_name(z).size()), m.zone_name(z).data(),
                                              double(tb - origin) / 1e9, double(z.end - z.begin) / 1e3);
                                samples.push_back(b);
                            }
                        }
                    }
                }
            }
        }
        // "process" zones: count children at depth+1
        for (size_t d = 0; d + 1 < lanes.size(); ++d) {
            for (const auto& blk : lanes[d].blocks()) {
                for (const Zone& z : blk.z) {
                    if (m.zone_name(z) != "process") continue;
                    const Payload pl = m.payload(t.stream, z.payload);
                    int64_t want = -1;
                    for (const Arg& a : pl.args)
                        if (a.key == "nchild") want = a.type == P::ArgType::U64 ? int64_t(a.u) : a.i;
                    if (want < 0) continue;
                    ++proc;
                    const ZoneLane& ch = lanes[d + 1];
                    int64_t got = 0;
                    for (ZoneLane::Pos p = ch.lower_bound_begin(z.begin); ch.valid(p); ch.next(p)) {
                        const Zone& c = ch.at(p);
                        if (c.begin > z.end) break;
                        if (c.end <= z.end) ++got;
                    }
                    if (got == want) ++proc_ok;
                    else {
                        const int64_t tb = s.to_timeline(z.begin), te = s.to_timeline(z.end);
                        if (per_track[ti].near(tb, W) || per_track[ti].near(te, W) || tb < sat_add(first_complete, W) ||
                            te > sat_sub(last_complete, W) || te > sat_sub(tail_cut, W))
                            ++proc_bad_edge;
                        else {
                            ++proc_bad;
                            if (samples.size() < 20) {
                                char b[512];
                                std::snprintf(b, sizeof b, "process child count: track '%s' @%.6f s want %lld got %lld",
                                              t.name.c_str(), double(tb - origin) / 1e9, (long long)want,
                                              (long long)got);
                                samples.push_back(b);
                            }
                        }
                    }
                }
            }
        }
    }
    std::printf(
        "nesting: %llu zones checked (%llu parentless in reduced-level ranges), uncontained %llu (+%llu near edges), "
        "end<begin %llu; process zones %llu: ok %llu, MISMATCH %llu (+%llu near edges)\n",
        (unsigned long long)checked, (unsigned long long)reduced_skip, (unsigned long long)uncontained,
        (unsigned long long)uncontained_edge, (unsigned long long)bad_order, (unsigned long long)proc,
        (unsigned long long)proc_ok, (unsigned long long)proc_bad, (unsigned long long)proc_bad_edge);
    for (const auto& x : samples) std::printf("  %s\n", x.c_str());
    if (uncontained || proc_bad || bad_order) ++problems;
    std::printf("RESULT %s problems=%d\n", problems ? "FAIL" : "OK", problems);
    return problems ? 3 : 0;
}

int saverequest(const std::string& ep, bool json, double timeout_s) {
    ConnectionOptions co;
    if (!parse_host_port(ep, co.host, co.port)) return 2;
    Connection c(co);
    c.start();
    const double t_end = now_s() + timeout_s;
    bool sent = false;
    Batch b;
    while (now_s() < t_end) {
        while (c.pop(b)) {
        }
        const ConnectionStatus st = c.status();
        if (st.state == ConnState::Failed || st.state == ConnState::Closed) {
            std::printf("SAVEREQ connection ended: %s %s\n", conn_state_name(st.state), st.error.c_str());
            return 1;
        }
        if (!sent && st.state == ConnState::Streaming && st.history_done) {
            sent = c.save_request(json ? P::SaveFormat::ChromeJson : P::SaveFormat::Native, "soak");
            if (sent) std::printf("SAVEREQ sent\n");
        }
        for (const ResponseInfo& r : c.take_responses()) {
            std::printf("SAVEREQ response status %u: %s\n", static_cast<unsigned>(r.status), r.message.c_str());
            c.stop(true);
            while (c.pop(b)) {
            }
            return r.status == P::ResponseStatus::Ok ? 0 : 4;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::printf("SAVEREQ timeout (sent=%d)\n", sent ? 1 : 0);
    c.stop(true);
    return 5;
}

int level(const std::string& ep, int lvl, double secs) {
    ConnectionOptions co;
    if (!parse_host_port(ep, co.host, co.port)) return 2;
    Connection c(co);
    c.start();
    const double t_end = now_s() + secs;
    bool sent = false;
    Batch b;
    uint64_t bytes = 0;
    while (now_s() < t_end) {
        while (c.pop(b)) bytes += b.data.size();
        const ConnectionStatus st = c.status();
        if (st.state == ConnState::Failed || st.state == ConnState::Closed) break;
        if (!sent && st.state == ConnState::Streaming) sent = c.set_stream_level(static_cast<uint8_t>(lvl));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const ConnectionStatus st = c.status();
    std::printf("LEVEL done state %s err '%s' bytes %llu sent=%d\n", conn_state_name(st.state), st.error.c_str(),
                (unsigned long long)bytes, sent ? 1 : 0);
    c.stop(true);
    return 0;
}


int zstats(const std::string& path, const std::string& name, double bucket_s) {
    TraceModel m;
    std::string err;
    if (!m.load_file(path, &err)) {
        std::printf("LOAD_ERROR %s\n", err.c_str());
        return 1;
    }
    m.ingest_all();
    const int64_t origin = m.timeline_first();
    std::map<int64_t, std::tuple<uint64_t, double, double, std::string>> b;  // bucket -> count, sum ms, max ms, track
    for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
        const Track& t = m.track(ti);
        const Stream& s = m.stream(t.stream);
        auto visit = [&](const ZoneLane& l) {
            for (const auto& blk : l.blocks())
                for (const Zone& z : blk.z) {
                    if (m.zone_name(z) != name) continue;
                    const int64_t k = int64_t(double(s.to_timeline(z.begin) - origin) / 1e9 / bucket_s);
                    auto& e = b[k];
                    const double ms = double(z.end - z.begin) / 1e6;
                    std::get<0>(e)++;
                    std::get<1>(e) += ms;
                    if (ms > std::get<2>(e)) {
                        std::get<2>(e) = ms;
                        std::get<3>(e) = t.name;
                    }
                }
        };
        for (const ZoneLane& l : t.lanes()) visit(l);
        for (const ZoneLane& l : t.overflow_lanes()) visit(l);
    }
    for (const auto& [k, e] : b)
        std::printf("%8.1f s  n %6llu  mean %8.3f ms  max %9.3f ms (%s)\n", double(k) * bucket_s,
                    (unsigned long long)std::get<0>(e), std::get<1>(e) / double(std::get<0>(e)), std::get<2>(e),
                    std::get<3>(e).c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: soak_ctl validate FILE | saverequest HOST:PORT [json] | level HOST:PORT L S\n");
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "validate") {
        int64_t w = 1000;
        for (int i = 3; i + 1 < argc; ++i)
            if (!std::strcmp(argv[i], "--edge-ms")) w = std::atoll(argv[i + 1]);
        return validate(argv[2], w * 1000000);
    }
    if (cmd == "saverequest") {
        bool json = false;
        double tmo = 60;
        for (int i = 3; i < argc; ++i) {
            if (!std::strcmp(argv[i], "json")) json = true;
            else if (!std::strcmp(argv[i], "--timeout") && i + 1 < argc) tmo = std::atof(argv[++i]);
        }
        return saverequest(argv[2], json, tmo);
    }
    if (cmd == "tiers" && argc >= 4) {
        TraceModel m;
        std::string err;
        if (!m.load_file(argv[2], &err)) return 1;
        m.ingest_all();
        const int64_t o = m.timeline_first();
        for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
            const Track& t = m.track(ti);
            if (t.name != argv[3]) continue;
            const Stream& s = m.stream(t.stream);
            std::printf("track %s first %.6f last %.6f\n", t.name.c_str(),
                        double(s.to_timeline(t.first_ns()) - o) / 1e9, double(s.to_timeline(t.last_ns()) - o) / 1e9);
            for (const TierRange& r : t.tier_coverage())
                std::printf("  tier %u min_level %u  %.6f .. %.6f discarded %llu\n", r.tier, r.min_level,
                            r.t_first == kTimeMin ? -1.0 : double(s.to_timeline(r.t_first) - o) / 1e9,
                            r.t_last == kTimeMax ? -1.0 : double(s.to_timeline(r.t_last) - o) / 1e9,
                            (unsigned long long)r.discarded);
            for (const DroppedRange& d : t.dropped()) std::printf("  dropped %llu\n", (unsigned long long)d.count);
            for (size_t d = 0; d < t.lanes().size(); ++d) {
                const ZoneLane& l = t.lanes()[d];
                if (l.empty()) continue;
                std::printf("  lane %zu: %zu zones, first begin %.6f\n", d, l.size(),
                            double(s.to_timeline(l.first_begin()) - o) / 1e9);
            }
        }
        return 0;
    }
    if (cmd == "zstats" && argc >= 5) return zstats(argv[2], argv[3], std::atof(argv[4]));
    if (cmd == "level" && argc >= 5) return level(argv[2], std::atoi(argv[3]), std::atof(argv[4]));
    return 2;
}
