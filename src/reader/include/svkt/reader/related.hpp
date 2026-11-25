// SVKT reader: zones related to a zone through nesting and flow arrows (DESIGN 4 "Related zones").
//
// Like the "preceding / following events" of Chrome's trace viewer, over three kinds of edges:
//   nesting: a zone's ancestors on its track precede it; its descendants follow it.
//   slices:  nesting across tracks where a thread ran a fiber. A zone on a fiber track is preceded by the fiber
//            slice (on the thread that ran the fiber) in which it began; a slice is followed by the zones of its
//            fiber that begin in it. (A zone open across a suspension lies in several slices; only the one it began
//            in is its parent: the later ones are reached through its resume flows, where the producer records them.)
//   flows:   in a flow chain (TraceModel::flow_chain order), the previous point's zone precedes, the next point's zone
//            follows. Points without a zone (recorded outside any zone, bound to an instant, or their zone is not
//            retained) are skipped, so the chain stays connected; those between a reached zone and its neighbour
//            (or the chain's end) on the side searched are reported as points(): where the flow passes a track
//            without a zone.
// Preceding follows only "precedes" edges from the start zone, Following only "follows" edges; Connected follows
// both kinds from every zone it reaches (that includes the siblings of the start zone's ancestors, and so on),
// except above a slice it reached from its fiber: there it takes the slice's ancestors on the thread (where the fiber
// ran, in which work item) but not their other descendants. Otherwise one coroutine would connect to everything its
// worker threads ran, and through them to every other coroutine of the pool.
#pragma once

#include <svkt/reader/model.hpp>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace svkt::reader {

enum class RelatedDirection : uint8_t { Preceding, Following, Connected };

struct RelatedZone {
    ZoneRef ref;         // ref.begin: local ns
    int64_t end = 0;     // local ns (kTimeMax: open zone)
    uint16_t depth = 0;  // the zone's depth
};

// A point of a traversed flow chain that has no zone.
struct RelatedPoint {
    uint64_t flow_id = 0;
    uint32_t track = kNone;
    int64_t t = 0;  // local ns
};

// Resumable search: run() does a bounded amount of work per call, so a UI can spread a large search over several
// frames. Every phase of expanding one zone resumes: the scan of its flow points, its flow chains (one per step) and
// the scan of its descendants (it can contain millions). Between calls the model may ingest: ZoneRefs stay valid
// (a queued open zone that closed meanwhile is found again in its depth lane) and scans resume by time. Restart when
// TraceModel::flow_generation() changes (eviction, clear) and, for live data, now and then when data_generation()
// changes (late zones bind more flow points).
// Per-call costs beyond the budget: reading one flow chain (at most kMaxChainPoints points; its points without a
// zone are read once more per side) and the ancestors of one zone (one lookup per depth lane plus one pass over the
// overflow rows at its begin).
class RelatedSearch {
public:
    static constexpr size_t kDefaultMaxZones = 100000;
    static constexpr size_t kMaxChainPoints = 10000;  // points read per flow id (longer chains: truncated())

    void reset(const TraceModel& m, const ZoneRef& start, RelatedDirection dir, size_t max_zones = kDefaultMaxZones);
    // Does about max_work units of work (one unit per zone examined, ancestor looked up, flow point read or chain
    // point visited); at least one unit per call. Returns done().
    bool run(const TraceModel& m, size_t max_work = ~size_t(0));
    bool done() const { return head_ >= queue_.size() && !cur_.active; }
    // The zone limit was reached, a flow chain had more than kMaxChainPoints points, or more than max_zones points
    // without a zone were passed: the result is incomplete.
    bool truncated() const { return truncated_; }
    // Zones found so far, excluding the start zone, in discovery order (breadth first).
    const std::vector<RelatedZone>& zones() const { return zones_; }
    // Flow points without a zone passed so far (each once, at most max_zones), in discovery order.
    const std::vector<RelatedPoint>& points() const { return points_; }
    // Flow ids with at least one traversed arrow (to a zone or to a point without one), in discovery order.
    const std::vector<uint64_t>& flows() const { return flows_; }
    const ZoneRef& start() const { return start_; }
    RelatedDirection direction() const { return dir_; }
    uint64_t flow_generation() const { return flow_gen_; }  // TraceModel::flow_generation() at reset()
    uint64_t data_generation() const { return data_gen_; }  // TraceModel::data_generation() at reset()

private:
    struct Node {
        ZoneRef ref;
        uint16_t depth = 0;
        // Nesting already covered by the zone it was reached from: the ancestors of an ancestor are ancestors of
        // that zone, the descendants of a descendant are descendants of it (and so are the zones between them).
        // Only granted where nesting is well-formed (depth lanes, full containment).
        bool anc_covered = false, desc_covered = false;
        // Connected: reached upward from a fiber through its slice. Its ancestors are added without their
        // descendants (desc_covered) and pass this on.
        bool up_only = false;
    };
    struct RefHash {
        size_t operator()(const ZoneRef& r) const {
            uint64_t h = (uint64_t(r.track) << 32) ^ uint32_t(r.lane);
            h = (h ^ uint64_t(r.begin)) * 0x9e3779b97f4a7c15ull;
            return size_t(h ^ (h >> 29));
        }
    };
    struct Chain {
        std::vector<ZoneRef> refs;  // bound zone per point in chain order (invalid: unbound)
        // Per point: the nearest bound point before / after it with a different zone (kNone: none).
        std::vector<uint32_t> prev, next;
        std::unordered_map<ZoneRef, std::vector<uint32_t>, RefHash> pos;  // positions per zone (long chains only)
        // Points without a zone; all empty when the chain has none. Per point: the nearest such point before /
        // after it (kNone: none), its track and time, and the sides it was already reached from (kBefore, kAfter).
        std::vector<uint32_t> uprev, unext;
        std::vector<uint32_t> utrack;
        std::vector<int64_t> ut;
        std::vector<uint8_t> umark;
    };
    static constexpr uint8_t kBefore = 1, kAfter = 2;
    // The zone being expanded, phase by phase. SliceParent: the slice a fiber zone began in (precedes);
    // SliceChildren: the fiber zones beginning in a slice (follow), scanned like Descendants on the fiber's track.
    enum class Phase : uint8_t { Ancestors, SliceParent, FlowPoints, Arrows, Descendants, SliceChildren };
    struct Current {
        bool active = false;
        Node n;
        Zone z;
        Phase phase = Phase::Ancestors;
        // FlowPoints: resume position in the track's flow index (time + entries with that time already read).
        bool fp_started = false;
        int64_t fp_t = 0;
        uint64_t fp_skip = 0;
        uint64_t fp_gen = 0;  // the index's evict_generation() the position belongs to
        std::vector<uint64_t> ids;
        size_t id_i = 0;  // Arrows: next flow id
        // Descendants: [0, A) depth lanes depth + 1 + li; [A, A + overflow rows): overflow rows; then open zones.
        // SliceChildren: the same over the fiber track, from depth lane 0.
        size_t li = 0;
        bool lane_started = false;
        int64_t resume_begin = 0;
        uint64_t resume_skip = 0;
    };

    // Returns false when the zone limit is reached (the search stops).
    bool add(const TraceModel& m, const ZoneRef& r, bool anc_covered, bool desc_covered);
    bool add_zone(const ZoneRef& r, const Zone& z, bool anc_covered, bool desc_covered, bool up_only = false);
    const Zone* resolve(const TraceModel& m, ZoneRef& r, uint16_t depth) const;
    void start_node(const TraceModel& m, const Node& n);
    size_t step(const TraceModel& m, size_t budget);  // advances cur_; returns the work done (>= 1)
    size_t ancestors(const TraceModel& m);
    size_t flow_points(const TraceModel& m, size_t budget);
    size_t arrows(const TraceModel& m, size_t budget);
    size_t slice_parent(const TraceModel& m);
    // Descendants of the current zone on its track, or (Phase::SliceChildren) the zones of a slice's fiber that begin
    // in the slice.
    size_t descendants(const TraceModel& m, size_t budget);
    Chain& chain(const TraceModel& m, uint64_t id, bool* fresh);
    size_t zoneless(Chain& ch, uint64_t id, uint32_t k, uint8_t side);
    void note_flow(uint64_t id);

    ZoneRef start_;
    RelatedDirection dir_ = RelatedDirection::Following;
    size_t max_zones_ = kDefaultMaxZones;
    uint64_t flow_gen_ = 0, data_gen_ = 0;
    std::vector<Node> queue_;
    size_t head_ = 0;
    Current cur_;
    std::unordered_set<ZoneRef, RefHash> seen_;
    std::vector<RelatedZone> zones_;
    std::vector<RelatedPoint> points_;
    std::vector<uint64_t> flows_;
    std::unordered_set<uint64_t> flow_seen_;
    std::unordered_map<uint64_t, Chain> chains_;  // read once per flow id
    bool truncated_ = false;
    bool full_ = false;  // zone limit reached
};

// Runs a search to completion.
std::vector<RelatedZone> related_zones(const TraceModel& m, const ZoneRef& start, RelatedDirection dir,
                                       size_t max_zones = RelatedSearch::kDefaultMaxZones, bool* truncated = nullptr);

}  // namespace svkt::reader
