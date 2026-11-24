#include <svkt/reader/clock.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>

namespace svkt::reader {

namespace {
int64_t clamp_to_i64(double v) {
    if (!(v == v)) return 0;  // NaN
    if (v >= 9.2e18) return std::numeric_limits<int64_t>::max();
    if (v <= -9.2e18) return std::numeric_limits<int64_t>::min();
    return static_cast<int64_t>(v);
}

// base + delta for a clock mapping. The base (a sample's monotonic ns, i.e. nanoseconds since boot) stays an
// integer and only the delta from it goes through double: summing in double would round the result to the
// precision of the base, 2 ns and more once the producer's monotonic clock passes 2^53 ns (104 days of uptime).
// A wire base beyond int64 keeps the former all-double sum (no real clock gets there; it must only not overflow).
// ClockMap::to_ns() inlines the common case (non-negative delta, base in int64) with the same result.
int64_t base_plus(uint64_t base, double delta) {
    if (base > uint64_t(std::numeric_limits<int64_t>::max())) return clamp_to_i64(static_cast<double>(base) + delta);
    // floor: the same result as the truncated double sum for every non-negative time, and monotonic across the base.
    // clamp_to_i64(std::floor(delta)) without the library call: truncate, then step down for a negative fraction.
    int64_t f;
    if (delta > -9.2e18 && delta < 9.2e18) {
        f = static_cast<int64_t>(delta);
        if (static_cast<double>(f) > delta) --f;
    } else {
        f = clamp_to_i64(delta);  // beyond int64 (whole numbers: floor changes nothing) or NaN (0 either way)
    }
    return sat_add(static_cast<int64_t>(base), f);
}
}  // namespace

void ClockMap::Segment::set_fast() {
    if (a_mono > uint64_t(kTimeMax)) return;  // the inline range stays empty
    fast_lo = lo;
    fast_hi = open_hi ? ~0ull : hi;
    base = static_cast<int64_t>(a_mono);
    room = kTimeMax - base;
}

void ClockMap::set_ns_per_tick(double v) {
    // Reject nonsense (0, negative, NaN, inf); keep 1.0 then.
    ns_per_tick_ = (std::isfinite(v) && v > 0) ? v : 1.0;
    cache_ = Segment{};  // the slope fallback depends on it
}

void ClockMap::clear() {
    samples_.clear();
    cache_ = Segment{};
}

bool ClockMap::add(const ClockSample& s) {
    auto it = samples_.lower_bound(s);                               // first sample with ticks >= s.ticks
    if (it != samples_.end() && it->ticks == s.ticks) return false;  // duplicate (e.g. re-sent on reconnect)
    // Monotonic consistency: monotonic_ns must increase with ticks.
    if (it != samples_.begin() && std::prev(it)->monotonic_ns >= s.monotonic_ns) return false;
    if (it != samples_.end() && it->monotonic_ns <= s.monotonic_ns) return false;
    samples_.insert(it, s);
    cache_ = Segment{};
    return true;
}

double ClockMap::slope_between(const ClockSample& a, const ClockSample& b) const {
    const double dt = static_cast<double>(b.ticks - a.ticks);
    const double dn = static_cast<double>(b.monotonic_ns - a.monotonic_ns);
    const double sl = dn / dt;
    return (std::isfinite(sl) && sl > 0) ? sl : ns_per_tick_;
}

ClockMap::Segment ClockMap::segment_from(Set::const_iterator a) const {
    if (std::next(a) == samples_.end()) --a;  // beyond the last sample: extrapolate the last segment
    const auto b = std::next(a);
    Segment g;
    g.valid = true;
    g.open_lo = a == samples_.begin();
    g.open_hi = std::next(b) == samples_.end();
    g.lo = a->ticks;
    g.hi = b->ticks;
    g.a_mono = a->monotonic_ns;
    g.slope = slope_between(*a, *b);
    g.set_fast();
    return g;
}

int64_t ClockMap::to_ns_slow(uint64_t ticks) const {
    const size_t n = samples_.size();
    if (n == 0) {
        if (ns_per_tick_ == 1.0) return base_plus(ticks, 0.0);  // identity: exact
        return clamp_to_i64(static_cast<double>(ticks) * ns_per_tick_);
    }
    if (n == 1) {
        // One segment around the sample, cached for the inline path (add() and clear() reset the cache).
        if (!cache_.valid) {
            const ClockSample& s = *samples_.begin();
            Segment g;
            g.valid = true;
            g.lo = g.hi = s.ticks;
            g.a_mono = s.monotonic_ns;
            g.slope = ns_per_tick_;
            g.set_fast();
            cache_ = g;
        }
    } else if (!cache_.valid || (!cache_.open_lo && ticks < cache_.lo) || (!cache_.open_hi && ticks >= cache_.hi)) {
        // Segment [samples[i].ticks, samples[i+1].ticks). Consecutive lookups are almost always in the cached one.
        auto it = samples_.upper_bound(ClockSample{ticks, 0, 0});  // first sample with ticks > t
        cache_ = segment_from(it == samples_.begin() ? it : std::prev(it));
    }
    // Doubles represent tick deltas up to 2^53 exactly, i.e. > 100 days at 1 GHz; the base stays an integer.
    const double d =
        ticks >= cache_.lo ? static_cast<double>(ticks - cache_.lo) : -static_cast<double>(cache_.lo - ticks);
    return base_plus(cache_.a_mono, d * cache_.slope);
}

uint64_t ClockMap::to_ticks(int64_t ns) const {
    const size_t n = samples_.size();
    if (n == 0) return ns <= 0 ? 0 : static_cast<uint64_t>(static_cast<double>(ns) / ns_per_tick_);
    uint64_t a_ticks = samples_.begin()->ticks, a_mono = samples_.begin()->monotonic_ns;
    double slope = ns_per_tick_;
    if (n >= 2) {
        auto it = samples_.upper_bound(MonoKey{ns});  // first sample with monotonic_ns > ns
        const Segment g = segment_from(it == samples_.begin() ? it : std::prev(it));
        a_ticks = g.lo;
        a_mono = g.a_mono;
        slope = g.slope;
    }
    // As in to_ns: the delta from the segment start in double, the base (a_ticks) in integers.
    const double dn = a_mono <= uint64_t(std::numeric_limits<int64_t>::max())
                          ? static_cast<double>(sat_sub(ns, static_cast<int64_t>(a_mono)))
                          : static_cast<double>(ns) - static_cast<double>(a_mono);
    const double dt = dn / slope;
    if (!(dt == dt)) return a_ticks;  // NaN
    if (dt >= 0) {
        if (dt >= 1.8e19) return ~0ull;
        const uint64_t u = static_cast<uint64_t>(dt);
        return u > ~0ull - a_ticks ? ~0ull : a_ticks + u;
    }
    if (-dt >= 1.8e19) return 0;
    const uint64_t u = static_cast<uint64_t>(std::ceil(-dt));  // floor(dt), as for non-negative dt
    return u >= a_ticks ? 0 : a_ticks - u;
}

int64_t ClockMap::realtime_offset_ns() const {
    if (samples_.empty()) return 0;
    // The most recent sample by ticks.
    const ClockSample& s = back();
    return sat_sub(static_cast<int64_t>(s.realtime_ns), static_cast<int64_t>(s.monotonic_ns));
}

int64_t ClockMap::realtime_offset_at(int64_t local_ns) const {
    if (samples_.empty()) return 0;
    // Samples are ordered by ticks and monotonic_ns alike (add() keeps both increasing): the first sample at or
    // after local_ns and its predecessor bracket it; take the nearer one.
    auto it = samples_.lower_bound(MonoKey{local_ns});
    if (it == samples_.end()) it = std::prev(it);
    else if (it != samples_.begin()) {
        auto p = std::prev(it);
        const int64_t dp = sat_sub(local_ns, static_cast<int64_t>(p->monotonic_ns));
        const int64_t dn = sat_sub(static_cast<int64_t>(it->monotonic_ns), local_ns);
        if (dp <= dn) it = p;
    }
    return sat_sub(static_cast<int64_t>(it->realtime_ns), static_cast<int64_t>(it->monotonic_ns));
}

const char* align_method_name(proto::AlignMethod m) {
    switch (m) {
        case proto::AlignMethod::SameDomain: return "same-domain";
        case proto::AlignMethod::Ping: return "ping";
        case proto::AlignMethod::Realtime: return "realtime";
        case proto::AlignMethod::Manual: return "manual";
    }
    return "unknown";
}

namespace {
// Splits "<prefix>-<decimal>" (the Windows "<MachineGuid>-<boot seconds>" form) at the last '-'.
bool split_boot_suffix(const std::string& id, std::string_view& prefix, int64_t& secs) {
    const size_t dash = id.rfind('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 >= id.size() || id.size() - dash > 19) return false;
    int64_t v = 0;
    for (size_t i = dash + 1; i < id.size(); ++i) {
        if (id[i] < '0' || id[i] > '9') return false;
        v = v * 10 + (id[i] - '0');
    }
    prefix = std::string_view(id).substr(0, dash);
    secs = v;
    return true;
}
}  // namespace

bool same_clock_domain(const std::string& a, int64_t rt_a, const std::string& b, int64_t rt_b) {
    if (a.empty() || b.empty()) return false;
    if (a != b) {
        // Windows ids embed the boot time rounded to whole seconds; two processes of one boot can round to
        // neighbouring seconds when (realtime - monotonic) sits near a .5 s boundary or NTP slewed the wall clock
        // between their starts. Accept a +-1 s difference with an identical machine prefix: the realtime check
        // below (50 ms) remains the decisive test, and a different boot of the same machine fails it.
        std::string_view pa, pb;
        int64_t sa = 0, sb = 0;
        if (!split_boot_suffix(a, pa, sa) || !split_boot_suffix(b, pb, sb) || pa != pb || sa - sb > 1 || sb - sa > 1)
            return false;
    }
    const int64_t d = sat_sub(rt_a, rt_b);  // wire values: must not overflow
    return d < kSameDomainRealtimeTolerance && d > -kSameDomainRealtimeTolerance;
}

// ---------------------------------------------------------------------------------------------------------------
// PingEstimator
// ---------------------------------------------------------------------------------------------------------------
void PingEstimator::add(uint64_t send_ns, uint64_t recv_ns, uint64_t producer_mono_ns) {
    if (recv_ns < send_ns) return;  // nonsense (echoed value corrupted)
    Sample s;
    s.rtt_ns = recv_ns - send_ns;
    // offset = producer_mono - (send + recv) / 2, computed without overflow.
    uint64_t mid = send_ns + s.rtt_ns / 2;
    s.offset_ns = static_cast<int64_t>(producer_mono_ns - mid);
    ++count_;
    if (history_done_) ++count_after_history_;
    if (!frozen_) {
        if (s.rtt_ns < best_.rtt_ns) best_ = s;
        if ((history_done_ && count_after_history_ >= kFreezeAfterHistory) || count_ >= kFreezeTotal) {
            frozen_ = true;
            frozen_value_ = best_;
        }
    } else {
        if (s.rtt_ns < best_after_freeze_.rtt_ns) best_after_freeze_ = s;
        if (s.rtt_ns < best_.rtt_ns) best_ = s;
    }
}

void PingEstimator::history_done() { history_done_ = true; }

bool PingEstimator::refinement_available() const {
    if (!frozen_ || best_after_freeze_.rtt_ns == ~0ull) return false;
    // Offer a refinement only if the new sample is substantially more precise and actually differs by more than
    // its own uncertainty (rtt/2).
    if (best_after_freeze_.rtt_ns * 2 > frozen_value_.rtt_ns) return false;
    // Offsets derive from Pong.monotonic_ns (wire values): take the distance in unsigned arithmetic (exact).
    const int64_t a = best_after_freeze_.offset_ns, b = frozen_value_.offset_ns;
    const uint64_t d = a >= b ? uint64_t(a) - uint64_t(b) : uint64_t(b) - uint64_t(a);
    return d > best_after_freeze_.rtt_ns / 2;
}

PingEstimator::Sample PingEstimator::apply_refinement() {
    if (refinement_available()) {
        frozen_value_ = best_after_freeze_;
        best_after_freeze_ = Sample{0, ~0ull};
    }
    return frozen_value_;
}

}  // namespace svkt::reader
