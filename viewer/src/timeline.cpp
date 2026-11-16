// Timeline: layout, view control, input handling. Drawing lives in timeline_draw.cpp.
#include "timeline.hpp"

#include "timeline_util.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cmath>

namespace svkt::viewer {

using namespace svkt::reader;

namespace {
constexpr double kMinNsPerPx = 0.002;  // ~500 px per ns
// Large enough that "fit all" can show any timeline range (the whole int64 range, 1.8e19 ns, fits in 50 px): a
// single outlier timestamp must not leave the fitted view showing only empty padding.
constexpr double kMaxNsPerPx = 4e17;
constexpr int kMaxAnimationFrames = 600;  // safety net: an animation always ends
}  // namespace

Timeline::Timeline(TraceModel& model) : m_(model) {}

int64_t Timeline::view_end() const { return add_ns(start_, double(area_w_) * npp_); }

float Timeline::x_of(int64_t t) const {
    double d = span_ns(start_, t) / npp_;
    d = std::clamp(d, -1.0e7, 1.0e7);
    return area_x0_ + static_cast<float>(d);
}

int64_t Timeline::t_of(float x) const { return add_ns(start_, double(x - area_x0_) * npp_); }

std::string_view Timeline::fit_text(std::string_view s, float max_w) const {
    if (!(max_w > 0)) return s.substr(0, 0);
    const double chars = std::min(1e6, double(max_w) / double(min_glyph_w_)) + 2;
    return s.substr(0, utf8_prefix_bytes(s, static_cast<size_t>(chars)));
}

uint32_t Timeline::stream_color(uint32_t s) const {
    if (s >= m_.streams().size()) return 0x808080;
    return hash_color(m_.stream(s).info.instance_id ^ 0x5bd1e995ull, 0.55, 0.85);
}

std::string Timeline::track_label(uint32_t ti) const {
    if (ti >= m_.tracks().size()) return "?";
    const Track& t = m_.track(ti);
    if (!t.name.empty()) {
        if (t.name.size() <= kMaxLabelBytes) return t.name;
        size_t n = kMaxLabelBytes;  // cut at a UTF-8 character boundary
        while (n > 0 && (static_cast<unsigned char>(t.name[n]) & 0xC0) == 0x80) --n;
        return t.name.substr(0, n) + "...";
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s 0x%llx", t.is_fiber() ? "fiber" : "track",
                  static_cast<unsigned long long>(t.id));
    return buf;
}

// ---------------------------------------------------------------------------------------------------------------
// View control
// ---------------------------------------------------------------------------------------------------------------
void Timeline::set_view(int64_t start, double ns_per_px) {
    start_ = start;
    npp_ = std::clamp(ns_per_px, kMinNsPerPx, kMaxNsPerPx);
    have_view_ = true;
    animating_ = false;
}

void Timeline::zoom_to(int64_t t0, int64_t t1, bool animate) {
    if (t1 < t0) std::swap(t0, t1);
    // At least 10 ns, and no narrower than the finest zoom (the view could not reach the target otherwise).
    const double w = std::max(1.0f, area_w_);
    const int64_t min_span = std::max<int64_t>(10, static_cast<int64_t>(std::ceil(kMinNsPerPx * w)) + 1);
    if (sat_sub(t1, t0) < min_span) {
        const int64_t c = mid_point(t0, t1);
        t0 = sat_sub(c, min_span / 2);
        t1 = sat_add(t0, min_span);
    }
    if (!animate || !have_view_) {
        set_view(t0, span_ns(t0, t1) / w);  // the span can exceed INT64_MAX
        return;
    }
    anim_t0_ = t0;
    anim_t1_ = t1;
    anim_frames_ = 0;
    animating_ = true;
}

void Timeline::fit_all(bool animate) {
    int64_t t0 = m_.timeline_first(), t1 = m_.timeline_last();
    if (t0 > t1) return;
    if (m_.any_live()) t1 = std::max(t1, m_.timeline_now());
    const int64_t pad = std::max<int64_t>(1000, sat_sub(t1, t0) / 50);
    zoom_to(sat_sub(t0, pad), sat_add(t1, pad), animate);
}

void Timeline::zoom_to_zone(const ZoneRef& ref, bool animate) {
    const Zone* z = m_.resolve(ref);
    if (!z || ref.track >= m_.tracks().size()) return;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const int64_t pad = std::max<int64_t>(20, sat_sub(e, b) / 8);
    user_navigated_ = true;
    follow_live = false;
    zoom_to(sat_sub(b, pad), sat_add(e, pad), animate);
}

void Timeline::center_on(int64_t t, bool animate) {
    const int64_t half = sat_llround(double(area_w_) * npp_ / 2);
    user_navigated_ = true;
    follow_live = false;
    zoom_to(sat_sub(t, half), sat_add(t, half), animate);
}

void Timeline::zoom_at(double factor, float x) {
    const int64_t t = t_of(area_x0_ + x);
    npp_ = std::clamp(npp_ * factor, kMinNsPerPx, kMaxNsPerPx);
    start_ = sat_sub(t, sat_llround(double(x) * npp_));
    user_navigated_ = true;
    animating_ = false;
}

void Timeline::pan_px(double dx) {
    if (dx == 0) return;
    start_ = sat_sub(start_, sat_llround(dx * npp_));
    user_navigated_ = true;
    follow_live = false;
    animating_ = false;
}

void Timeline::step_animation() {
    if (!animating_) return;
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
    const double k = 1.0 - std::exp(-double(dt) * 14.0);
    const double w = std::max(1.0f, area_w_);
    const double target_span = span_ns(anim_t0_, anim_t1_);  // can exceed INT64_MAX
    // Exponential approach of both view edges, computed on the exact int64 distance to the target (absolute times
    // near 1e18 have a double ulp of 128 ns and more), moving at least 1 ns per frame so that rounding cannot stall
    // it short of the target.
    auto approach = [k](int64_t cur, int64_t target) {
        const int64_t err = sat_sub(target, cur);
        if (err == 0) return cur;
        int64_t step = sat_llround(double(err) * k);
        if (step == 0) step = err > 0 ? 1 : -1;
        return sat_add(cur, step);
    };
    const int64_t n0 = approach(start_, anim_t0_), n1 = approach(view_end(), anim_t1_);
    // Done once both edges are within half a pixel of the target (or, as a safety net, after a bounded number of
    // frames): the view then snaps exactly onto the target.
    const double tol = target_span / w * 0.5;
    const bool close = std::fabs(span_ns(anim_t0_, n0)) <= tol && std::fabs(span_ns(anim_t1_, n1)) <= tol;
    if (close || ++anim_frames_ >= kMaxAnimationFrames) {
        set_view(anim_t0_, target_span / w);
        return;
    }
    start_ = n0;
    npp_ = std::clamp(std::max(1.0, span_ns(n0, n1)) / w, kMinNsPerPx, kMaxNsPerPx);
}

void Timeline::select(const ZoneRef& ref, bool reveal) {
    selected_ = ref;
    selection_changed_ = true;
    if (!reveal || !ref.valid()) return;
    reveal_track_ = ref.track;
    const Zone* z = m_.resolve(ref);
    if (!z) return;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const int64_t v0 = start_, v1 = view_end();
    const int64_t span = sat_sub(v1, v0);
    if (sat_sub(e, b) > span) zoom_to_zone(ref, true);
    else if (b < v0 || e > v1) center_on(mid_point(b, e), true);
}

bool Timeline::screen_pos_of(const ZoneRef& ref, ImVec2& out) const {
    const Zone* z = m_.resolve(ref);
    TrackGeom g;
    if (!z || !geom_of(ref.track, g)) return false;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const float xa = std::max(x_of(b), area_x0_), xb = std::min(x_of(e), area_x0_ + area_w_);
    if (g.collapsed) return false;
    int row = ref.lane >= 0 ? ref.lane : int(z->depth);
    if (ref.lane < 0 && ref.lane != ZoneRef::kOpenLane) {
        uint32_t r = 0;
        if (!overflow_row_of(ref.track, g, uint64_t(-1 - int64_t(ref.lane)), r)) return false;
        row = int(r);
    }
    if (ref.lane == ZoneRef::kOpenLane && row >= int(g.lanes)) return false;  // deeper than the rows laid out
    out = ImVec2((xa + xb) * 0.5f, content_top_screen_ + g.lanes_y + lane_h_ * (float(row) + 0.5f));
    return true;
}

void Timeline::sync_related() {
    if (selected_ == related_ref_) return;
    related_ref_ = selected_;
    for (RelatedState& s : related_) s.active = s.refreshing = false;
}

uint32_t Timeline::related_rgb(RelatedDirection d) {
    switch (d) {
        case RelatedDirection::Preceding: return 0x50dcff;
        case RelatedDirection::Following: return 0xffa03c;
        default: return 0xbe8cff;
    }
}

void Timeline::request_related(RelatedDirection d) {
    sync_related();
    RelatedState& s = related_[int(d)];
    if (s.active || !selected_.valid()) return;
    s.active = true;
    s.refreshing = false;
    s.done_ns = 0;
    s.cost_ns = 0;
    ++s.serial;
    s.cur.reset(m_, selected_, d);
}

bool Timeline::related_busy() const {
    for (const RelatedState& s : related_)
        if (s.active && (!s.cur.done() || s.refreshing)) return true;
    return false;
}

void Timeline::update_related(double budget_ms) {
    sync_related();
    for (int k = 0; k < 3; ++k)
        if (related_mask_ & (1u << k)) request_related(RelatedDirection(k));
    const uint64_t now = monotonic_ns();
    const uint64_t deadline = now + uint64_t(budget_ms * 1e6);
    for (int k = 0; k < 3; ++k) {
        RelatedState& s = related_[k];
        if (!s.active) continue;
        // Eviction / clear: chains and zones may be gone, start over now.
        if (s.cur.flow_generation() != m_.flow_generation()) {
            s.cur.reset(m_, selected_, RelatedDirection(k));
            s.refreshing = false;
            s.done_ns = 0;
            s.cost_ns = 0;
            ++s.serial;
        }
        // Live data: late zones bind more flow points. Refresh a finished result in the background, at a rate that
        // backs off with its measured cost (at most ~2% of the time), and swap it in when done.
        if (s.done_ns && !s.refreshing && s.cur.data_generation() != m_.data_generation() &&
            now - s.done_ns >= std::max<uint64_t>(1000000000ull, s.cost_ns * 50)) {
            s.next.reset(m_, selected_, RelatedDirection(k));
            s.refreshing = true;
            s.next_cost_ns = 0;
        }
        RelatedSearch& w = s.refreshing ? s.next : s.cur;
        uint64_t& cost = s.refreshing ? s.next_cost_ns : s.cost_ns;
        while (!w.done()) {
            const uint64_t t0 = monotonic_ns();
            if (t0 >= deadline) break;
            w.run(m_, 1024);
            cost += monotonic_ns() - t0;
        }
        if (!w.done()) continue;
        if (s.refreshing) {
            std::swap(s.cur, s.next);
            s.cost_ns = s.next_cost_ns;
            s.refreshing = false;
            s.done_ns = monotonic_ns();
            ++s.serial;
        } else if (!s.done_ns) {
            s.done_ns = monotonic_ns();
        }
    }
}

const std::vector<uint64_t>& Timeline::flows_of(const ZoneRef& ref) {
    // Flow points are only appended between flow_generation() changes (eviction / clear renumber them). A cached
    // entry is therefore brought up to date by checking just the points added since it was built: live data must
    // not re-run the full zone_flows() scan (every point inside a long zone) every frame.
    const auto& pts = m_.flow_points();
    if (m_.flow_generation() != flow_gen_) {
        flow_gen_ = m_.flow_generation();
        for (FlowCacheEntry& c : flow_cache_) c = FlowCacheEntry{};
    }
    const uint64_t now = monotonic_ns();
    FlowCacheEntry* e = nullptr;
    for (FlowCacheEntry& c : flow_cache_)
        if (c.ref == ref && c.points_seen <= pts.size()) e = &c;
    // A late zone can take over standalone points bound earlier (also after the last flow point arrived): refresh
    // fully now and then while the data changes, at most ~1 % of the time even when the scan is expensive.
    const bool refresh = e && (e->points_seen < pts.size() || e->data_gen != m_.data_generation()) &&
                         now - e->built_ns >= std::max<uint64_t>(5000000000ull, e->cost_ns * 100);
    if (!e || refresh) {
        if (!e) e = &flow_cache_[flow_cache_next_++ % 4];
        e->ref = ref;
        e->data_gen = m_.data_generation();
        e->ids = ref.valid() ? m_.zone_flows(ref) : std::vector<uint64_t>{};
        e->points_seen = pts.size();
        e->built_ns = monotonic_ns();
        e->cost_ns = e->built_ns - now;
        return e->ids;
    }
    if (e->points_seen < pts.size() && ref.valid()) {
        const Zone* z = m_.resolve(ref);
        bool added = false;
        if (z) {
            for (size_t i = e->points_seen; i < pts.size(); ++i) {
                const FlowPointData& fp = pts[i];
                if (fp.track != ref.track || fp.t < z->begin || fp.t > z->end) continue;
                const ResolvedFlowPoint rp = m_.resolve_flow_point(static_cast<uint32_t>(i));
                if (!rp.bound || !(rp.zone == ref)) continue;
                if (std::find(e->ids.begin(), e->ids.end(), fp.flow_id) == e->ids.end()) {
                    e->ids.push_back(fp.flow_id);
                    added = true;
                }
            }
        }
        if (added) std::sort(e->ids.begin(), e->ids.end());
    }
    e->points_seen = pts.size();
    return e->ids;
}

void Timeline::set_range(int64_t t0, int64_t t1) {
    if (t1 < t0) std::swap(t0, t1);
    range_t0_ = t0;
    range_t1_ = t1;
    range_valid_ = true;
}

void Timeline::flash_time(int64_t t) {
    flash_t_ = t;
    flash_until_ns_ = monotonic_ns() + 1500000000ull;
}

void Timeline::move_stream(uint32_t stream, int delta) {
    auto it = std::find(order_.begin(), order_.end(), stream);
    if (it == order_.end()) return;
    const ptrdiff_t i = it - order_.begin();
    const ptrdiff_t j = std::clamp<ptrdiff_t>(i + delta, 0, static_cast<ptrdiff_t>(order_.size()) - 1);
    if (i == j) return;
    const uint32_t v = order_[size_t(i)];
    order_.erase(order_.begin() + i);
    order_.insert(order_.begin() + j, v);
}

void Timeline::set_stream_visible(uint32_t s, bool v) {
    ensure_groups();
    if (s < groups_.size()) groups_[s].visible = v;
}

int64_t Timeline::stream_now(const Stream& s) const {
    if (s.live) return m_.timeline_now();
    return s.first_ns() <= s.last_ns() ? s.to_timeline(s.last_ns()) : m_.timeline_last();
}

// ---------------------------------------------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------------------------------------------
void Timeline::ensure_groups() {
    const size_t ns = m_.streams().size();
    if (ns < groups_.size() || (ns == 0 && !order_.empty())) {
        // The model was cleared.
        groups_.clear();
        order_.clear();
        track_collapsed_.clear();
        geom_.clear();
        origin_ = kTimeMax;
        have_view_ = false;
        selected_ = {};
        range_valid_ = false;
        user_navigated_ = false;
        auto_fit_ = true;
        layout_dirty_ = true;
    }
    while (groups_.size() < ns) {
        order_.push_back(static_cast<uint32_t>(groups_.size()));
        groups_.emplace_back();
    }
    if (track_collapsed_.size() < m_.tracks().size()) track_collapsed_.resize(m_.tracks().size(), 0);
    if (geom_.size() < m_.tracks().size()) geom_.resize(m_.tracks().size());
}

void Timeline::update_origin() {
    const int64_t f = m_.timeline_first(), l = m_.timeline_last();
    if (f > l) return;
    // The origin only moves earlier (labels must not shift while live data is evicted), unless it is clearly stale
    // (e.g. alignment of the only stream changed by a large amount).
    if (f < origin_ || origin_ == kTimeMax || sat_sub(f, origin_) > (int64_t(1) << 50)) origin_ = f;
}

static bool track_has_data(const Track& t) {
    return t.zone_count() > 0 || !t.instants().empty() || !t.open_zones().empty() || !t.flow_points().empty();
}

void Timeline::classify_tracks(uint32_t si, GroupState& g) {
    const auto& all = m_.stream(si).tracks();
    const uint64_t now = monotonic_ns();
    const bool full =
        g.classified > all.size() || now - g.classify_ns >= std::max<uint64_t>(1000000000ull, g.classify_cost_ns * 50);
    if (full) {
        g.thread_tracks.clear();
        g.fiber_tracks.clear();
        g.classified = 0;
        g.classify_ns = now;
    }
    for (; g.classified < all.size(); ++g.classified) {
        const uint32_t ti = all[g.classified];
        (m_.track(ti).is_fiber() ? g.fiber_tracks : g.thread_tracks).push_back(ti);
    }
    if (full) g.classify_cost_ns = monotonic_ns() - now;
}

bool Timeline::geom_of(uint32_t ti, TrackGeom& out) const {
    if (ti >= geom_.size() || ti >= m_.tracks().size()) return false;
    if (geom_[ti].frame == layout_gen_) {
        out = geom_[ti];
        return true;
    }
    const uint32_t si = m_.track(ti).stream;
    if (si >= groups_.size()) return false;
    const GroupState& g = groups_[si];
    if (g.layout_gen != layout_gen_) return false;
    out = TrackGeom{};
    out.frame = layout_gen_;
    if (g.layout_collapsed) {
        out.header_y = out.lanes_y = g.collapsed_y;
        out.collapsed = true;
        return true;
    }
    auto it = g.fiber_life.find(ti);
    if (it == g.fiber_life.end()) return false;
    if (g.layout_fibers_collapsed) {
        out.header_y = out.lanes_y = g.fibers_collapsed_y;
        out.collapsed = true;
        return true;
    }
    const uint32_t r = it->second.row;
    if (r >= g.row_y.size() || r >= g.row_lanes.size()) return false;
    out.header_y = g.row_y[r] + lane_h_ * 0.5f;
    out.lanes_y = g.row_y[r];
    out.lanes = g.row_lanes[r];
    out.collapsed = false;
    return true;
}

void Timeline::pack_fibers(uint32_t si, GroupState& g) {
    const Stream& s = m_.stream(si);
    const uint64_t nfib = g.fiber_tracks.size();
    const uint64_t sig = (nfib << 40) ^ s.zone_count() ^ (uint64_t(settings.max_fiber_rows) << 56) ^
                         (settings.show_empty_tracks ? 1ull << 39 : 0);
    if (sig == g.pack_sig) return;
    const uint64_t now = monotonic_ns();
    // New/removed fibers re-pack right away and growing extents (live data) at most twice per second - but a
    // re-pack is O(fibers log fibers), so under fiber churn with very many fibers it is spaced to keep it below
    // ~10 % of the time (new fibers then appear with a short delay instead of the UI stalling every frame).
    const bool count_changed = (g.pack_sig >> 40) != (sig >> 40) || g.pack_sig == ~0ull;
    const uint64_t min_gap =
        count_changed ? g.pack_cost_ns * 10 : std::max<uint64_t>(500000000ull, g.pack_cost_ns * 10);
    if (g.pack_sig != ~0ull && now - g.pack_ns < min_gap) return;
    g.pack_sig = sig;
    g.pack_ns = now;
    std::vector<uint32_t> fibers;
    std::vector<Interval> iv;
    fibers.reserve(g.fiber_tracks.size());
    iv.reserve(g.fiber_tracks.size());
    for (uint32_t ti : g.fiber_tracks) {
        const Track& t = m_.track(ti);
        if (!t.is_fiber()) continue;
        const bool has = track_has_data(t);
        if (!has && !settings.show_empty_tracks) continue;
        int64_t b = t.first_ns(), e = t.last_ns();
        if (t.t_create != kTimeMin) b = std::min(b, t.t_create);
        if (t.t_end != kTimeMax) e = std::max(e, t.t_end);
        if (!t.open_zones().empty()) e = std::max(e, s.last_ns());
        if (b > e) {
            if (t.t_create == kTimeMin) continue;  // nothing known about its lifetime
            e = b;
        }
        fibers.push_back(ti);
        iv.push_back(Interval{b, e});
    }
    uint32_t rows = 0;
    bool over = false;
    std::vector<uint32_t> row_of = pack_intervals(iv, std::max(1u, settings.max_fiber_rows), &rows, &over);
    g.overcommitted = over;
    g.fiber_rows.assign(rows, {});
    g.row_prefix_end.assign(rows, {});
    g.row_lanes.assign(rows, 1);
    g.fiber_life.clear();
    // Fibers are already sorted by begin within each row if we insert them in begin order.
    std::vector<uint32_t> order(fibers.size());
    for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return iv[a].begin < iv[b].begin; });
    for (uint32_t k : order) {
        const uint32_t r = row_of[k];
        const Track& t = m_.track(fibers[k]);
        g.fiber_rows[r].push_back(fibers[k]);
        const int64_t prev = g.row_prefix_end[r].empty() ? kTimeMin : g.row_prefix_end[r].back();
        g.row_prefix_end[r].push_back(std::max(prev, iv[k].end));
        uint32_t lanes = static_cast<uint32_t>(std::min<size_t>(t.lanes().size() + t.overflow_lanes().size(), 32));
        if (!t.open_zones().empty())
            lanes = std::max<uint32_t>(lanes, std::min<uint32_t>(uint32_t(t.open_zones().back().depth) + 1, 32));
        g.row_lanes[r] = std::clamp<uint32_t>(std::max(g.row_lanes[r], lanes), 1, 32);
        g.fiber_life[fibers[k]] = GroupState::FiberLife{iv[k].begin, iv[k].end, r};
    }
    g.pack_cost_ns = monotonic_ns() - now;
}

uint32_t Timeline::depth_rows(const Track& t) const {
    size_t nl = t.lanes().size();
    // Open zones are sorted by strictly increasing depth (TraceModel): the last one is the deepest. Their rows are
    // capped like closed zones (deeper ones go to the overflow rows there): a single OpenZone record at depth 65535
    // must not add 65536 rows to the layout.
    if (!t.open_zones().empty())
        nl = std::max<size_t>(nl, std::min<size_t>(size_t(t.open_zones().back().depth) + 1, m_.options().max_depth));
    if (settings.max_depth_shown > 0) nl = std::min<size_t>(nl, settings.max_depth_shown);
    return static_cast<uint32_t>(nl);
}

uint64_t Timeline::layout_signature() const {
    // Inputs of the layout that change by user action or rarely, O(streams): a change rebuilds the layout at once.
    // Data-driven changes (new tracks, deeper lanes, open zones, fiber packing) are picked up by the periodic rebuild
    // (build_layout).
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(m_.streams().size());
    mix(order_.size());
    for (uint32_t si : order_) {
        mix(si);
        if (si >= groups_.size()) continue;
        const GroupState& g = groups_[si];
        mix(uint64_t(g.visible) | uint64_t(g.collapsed) << 1 | uint64_t(g.fibers_collapsed) << 2 |
            uint64_t(g.counters_collapsed) << 3);
    }
    mix(uint64_t(settings.show_empty_tracks) | uint64_t(settings.max_depth_shown) << 1 |
        uint64_t(settings.max_fiber_rows) << 33);
    for (float f : {lane_h_, header_h_, proc_h_, frame_h_, counter_h_}) mix(uint64_t(std::lround(f * 16)));
    return h;
}

void Timeline::build_layout() {
    // The layout has a row per thread track: with hundreds of thousands of tracks (thread churn over a long run)
    // rebuilding it costs milliseconds. It is rebuilt at once when something the user controls changed, every frame
    // while that is cheap, and otherwise at most every max(100 ms, 20 x its cost) so that live data (new tracks,
    // deeper lanes) shows up shortly while idle frames stay cheap.
    const uint64_t now = monotonic_ns();
    const uint64_t sig = layout_signature();
    const bool forced = layout_dirty_ || sig != layout_sig_ || rows_.empty();
    // (Fiber packing and track classification only advance here too, so the rows always match them.)
    if (!forced && layout_cost_ns_ > 1000000ull &&
        now - layout_ns_ < std::max<uint64_t>(100000000ull, layout_cost_ns_ * 20))
        return;
    layout_dirty_ = false;
    layout_sig_ = sig;
    layout_ns_ = now;
    if (++layout_gen_ == 0) layout_gen_ = 1;
    rows_.clear();
    float y = 0;
    const float gap = std::round(lane_h_ * 0.3f);
    for (uint32_t si : order_) {
        if (si >= m_.streams().size()) continue;
        GroupState& g = groups_[si];
        const Stream& s = m_.stream(si);
        if (!g.visible) continue;
        const float proc_y = y;
        rows_.push_back(Row{RowType::ProcHeader, y, proc_h_, si, 0, 0, 0});
        y += proc_h_;
        classify_tracks(si, g);
        g.layout_gen = layout_gen_;
        g.layout_collapsed = g.collapsed;
        g.layout_fibers_collapsed = false;
        g.row_y.clear();
        if (g.collapsed) {
            // Every track of the group sits on the process header (geom_of derives it).
            g.collapsed_y = proc_y + proc_h_ * 0.5f;
            y += gap;
            continue;
        }
        for (uint32_t i = 0; i < s.frame_sets().size(); ++i) {
            rows_.push_back(Row{RowType::FrameSet, y, frame_h_, si, i, 0, 0});
            y += frame_h_;
        }
        // Thread (and custom) tracks: a header row and one row holding all their lanes (depth lanes, then the
        // overflow rows), of which only the visible lanes are drawn.
        for (uint32_t ti : g.thread_tracks) {
            const Track& t = m_.track(ti);
            if (t.is_fiber()) continue;
            if (!settings.show_empty_tracks && !track_has_data(t)) {
                geom_[ti].frame = 0;
                continue;
            }
            TrackGeom& tg = geom_[ti];
            tg.frame = layout_gen_;
            rows_.push_back(Row{RowType::TrackHeader, y, header_h_, si, ti, 0, 0});
            tg.header_y = y + header_h_ * 0.5f;
            y += header_h_;
            tg.lanes_y = y;
            if (track_collapsed_[ti]) {
                tg.lanes = 0;
                tg.overflow = 0;
                tg.collapsed = true;
                continue;
            }
            tg.collapsed = false;
            const uint32_t nl = depth_rows(t);
            // With a depth limit the overflow rows are hidden too (they are counted in the "+N deeper" hint).
            const uint32_t n_over = settings.max_depth_shown > 0 ? 0 : static_cast<uint32_t>(t.overflow_lanes().size());
            tg.lanes = nl;
            tg.overflow = n_over;
            if (nl + n_over > 0) {
                rows_.push_back(Row{RowType::Lanes, y, lane_h_ * float(nl + n_over), si, ti, int32_t(nl), nl + n_over});
                y += lane_h_ * float(nl + n_over);
            }
            rows_.push_back(Row{RowType::Gap, y, 3, si, ti, 0, 0});
            y += 3;
        }
        // Fibers, packed into a bounded number of rows.
        pack_fibers(si, g);
        if (!g.fiber_rows.empty()) {
            const float hdr_y = y;
            rows_.push_back(Row{RowType::FiberHeader, y, header_h_, si, 0, 0, 0});
            y += header_h_;
            if (g.fibers_collapsed) {
                g.layout_fibers_collapsed = true;
                g.fibers_collapsed_y = hdr_y + header_h_ * 0.5f;
            } else {
                for (uint32_t r = 0; r < g.fiber_rows.size(); ++r) {
                    const float h = lane_h_ * float(g.row_lanes[r]);
                    rows_.push_back(Row{RowType::FiberRow, y, h, si, r, 0, 0});
                    g.row_y.push_back(y);
                    y += h;
                }
                rows_.push_back(Row{RowType::Gap, y, 3, si, 0, 0, 0});
                y += 3;
            }
        }
        // Counter plots.
        if (!s.counters().empty()) {
            rows_.push_back(Row{RowType::CounterHeader, y, header_h_, si, 0, 0, 0});
            y += header_h_;
            if (!g.counters_collapsed) {
                for (uint32_t i = 0; i < s.counters().size(); ++i) {
                    rows_.push_back(Row{RowType::Counter, y, counter_h_, si, i, 0, 0});
                    y += counter_h_;
                }
            }
        }
        y += gap;
    }
    content_h_ = y;
    layout_cost_ns_ = monotonic_ns() - now;
}

// ---------------------------------------------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------------------------------------------
void Timeline::handle_input(const ImVec2& amin, const ImVec2& amax, bool hovered) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 mp = io.MousePos;
    const bool in_area = hovered && mp.x >= amin.x && mp.x < amax.x && mp.y >= amin.y && mp.y < amax.y;
    const bool in_labels = hovered && mp.x < amin.x && mp.y >= amin.y && mp.y < amax.y;

    // Wheel: zoom around the cursor; Shift/Ctrl+wheel or wheel over the labels scrolls vertically.
    if ((in_area || in_labels) && io.MouseWheel != 0.0f) {
        if (in_labels || io.KeyShift || io.KeyCtrl) {
            ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - io.MouseWheel * lane_h_ * 3.0f));
        } else {
            zoom_at(std::pow(0.8, double(io.MouseWheel)), mp.x - area_x0_);
            if (follow_live) user_navigated_ = true;
        }
    }
    if (in_area && io.MouseWheelH != 0.0f) pan_px(double(io.MouseWheelH) * 40.0);

    if (drag_button_ < 0 && in_area) {
        for (int b = 0; b < 3; ++b) {
            if (!ImGui::IsMouseClicked(b)) continue;
            drag_button_ = b;
            dragging_ = false;
            drag_start_ = mp;
            drag_start_view_ = start_;
            drag_start_scroll_ = ImGui::GetScrollY();
            offset_drag_stream_ = kNone;
            if (b == 0 && io.KeyCtrl && hover_.kind == Hover::Kind::ProcessHeader) {
                offset_drag_stream_ = hover_.stream;
                offset_drag_start_ = m_.stream(hover_.stream).user_offset_ns;
            }
            if (b == 0 && ImGui::IsMouseDoubleClicked(0)) {
                if (hover_.kind == Hover::Kind::Zone) zoom_to_zone(hover_.ref, true);
                else if (hover_.kind == Hover::Kind::Merged || hover_.kind == Hover::Kind::Frame) {
                    user_navigated_ = true;
                    follow_live = false;
                    zoom_to(hover_.t0, hover_.t1, true);
                }
            }
            break;
        }
    }
    if (drag_button_ < 0) return;
    const bool range_mode = drag_button_ == 1 || (drag_button_ == 0 && io.KeyShift);
    if (ImGui::IsMouseDown(drag_button_)) {
        const float dx = mp.x - drag_start_.x, dy = mp.y - drag_start_.y;
        if (!dragging_ && (std::fabs(dx) > 3 || std::fabs(dy) > 3)) dragging_ = true;
        if (!dragging_) return;
        if (offset_drag_stream_ != kNone && offset_drag_stream_ < m_.streams().size()) {
            m_.set_user_offset(offset_drag_stream_, sat_add(offset_drag_start_, sat_llround(double(dx) * npp_)));
            ImGui::SetTooltip("time offset %s",
                              format_duration_precise(m_.stream(offset_drag_stream_).user_offset_ns).c_str());
        } else if (range_mode) {
            set_range(t_of(drag_start_.x), t_of(std::clamp(mp.x, amin.x, amax.x)));
        } else {
            start_ = sat_sub(drag_start_view_, sat_llround(double(dx) * npp_));
            ImGui::SetScrollY(std::max(0.0f, drag_start_scroll_ - dy));
            if (std::fabs(dx) > 3) {
                user_navigated_ = true;
                follow_live = false;
                animating_ = false;
            }
        }
        return;
    }
    // Released.
    if (!dragging_) {
        if (drag_button_ == 0 && !io.KeyShift) {
            switch (hover_.kind) {
                case Hover::Kind::Zone: select(hover_.ref, false); break;
                case Hover::Kind::Merged:
                case Hover::Kind::Instants:
                case Hover::Kind::Messages: {
                    user_navigated_ = true;
                    follow_live = false;
                    const int64_t pad = sat_add(sat_sub(hover_.t1, hover_.t0) / 10, 50);
                    zoom_to(sat_sub(hover_.t0, pad), sat_add(hover_.t1, pad), true);
                    break;
                }
                case Hover::Kind::None: selected_ = {}; break;
                default: break;
            }
        } else if (drag_button_ == 1 && hover_.kind == Hover::Kind::Zone) {
            ctx_ref_ = hover_.ref;
            open_ctx_ = true;
        } else if (drag_button_ == 1) {
            range_valid_ = false;
        }
    } else if (range_mode && range_valid_ && sat_sub(range_t1_, range_t0_) < sat_llround(npp_ * 2)) {
        range_valid_ = false;  // a degenerate range is not useful
    }
    drag_button_ = -1;
    dragging_ = false;
    offset_drag_stream_ = kNone;
}

}  // namespace svkt::viewer
