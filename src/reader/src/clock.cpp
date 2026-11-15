#include <svkt/reader/clock.hpp>

#include <algorithm>
#include <cmath>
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
}  // namespace

void ClockMap::set_ns_per_tick(double v) {
    // Reject nonsense (0, negative, NaN, inf); keep 1.0 then.
    ns_per_tick_ = (std::isfinite(v) && v > 0) ? v : 1.0;
}

void ClockMap::clear() {
    samples_.clear();
    slope_.clear();
    cache_seg_ = 0;
}

bool ClockMap::add(const ClockSample& s) {
    auto it = std::lower_bound(samples_.begin(), samples_.end(), s.ticks,
                               [](const ClockSample& a, uint64_t t) { return a.ticks < t; });
    if (it != samples_.end() && it->ticks == s.ticks) return false;  // duplicate (e.g. re-sent on reconnect)
    // Monotonic consistency: monotonic_ns must increase with ticks.
    if (it != samples_.begin() && std::prev(it)->monotonic_ns >= s.monotonic_ns) return false;
    if (it != samples_.end() && it->monotonic_ns <= s.monotonic_ns) return false;
    const bool append = it == samples_.end();
    samples_.insert(it, s);
    if (append && samples_.size() >= 2 && slope_.size() + 2 == samples_.size()) {
        // Common case (live ClockSync, ~10/s): only the new last segment changes. O(1) instead of a full rebuild.
        const ClockSample& a = samples_[samples_.size() - 2];
        const double dt = static_cast<double>(s.ticks - a.ticks);
        const double dn = static_cast<double>(s.monotonic_ns - a.monotonic_ns);
        const double sl = dn / dt;
        slope_.push_back((std::isfinite(sl) && sl > 0) ? sl : ns_per_tick_);
    } else {
        rebuild_slopes();
    }
    return true;
}

void ClockMap::rebuild_slopes() {
    slope_.resize(samples_.size() > 1 ? samples_.size() - 1 : 0);
    for (size_t i = 0; i + 1 < samples_.size(); ++i) {
        double dt = static_cast<double>(samples_[i + 1].ticks - samples_[i].ticks);
        double dn = static_cast<double>(samples_[i + 1].monotonic_ns - samples_[i].monotonic_ns);
        double s = dn / dt;
        slope_[i] = (std::isfinite(s) && s > 0) ? s : ns_per_tick_;
    }
    if (cache_seg_ >= slope_.size()) cache_seg_ = 0;
}

int64_t ClockMap::to_ns(uint64_t ticks) const {
    const size_t n = samples_.size();
    if (n == 0) return clamp_to_i64(static_cast<double>(ticks) * ns_per_tick_);
    if (n == 1) {
        const ClockSample& s = samples_[0];
        double d = ticks >= s.ticks ? static_cast<double>(ticks - s.ticks) : -static_cast<double>(s.ticks - ticks);
        return clamp_to_i64(static_cast<double>(s.monotonic_ns) + d * ns_per_tick_);
    }
    // Segment i covers [samples_[i].ticks, samples_[i+1].ticks). Check the cached segment first: consecutive
    // lookups are almost always in the same segment.
    size_t seg = cache_seg_;
    auto in_seg = [&](size_t i) {
        bool lo = i == 0 || ticks >= samples_[i].ticks;
        bool hi = i + 2 == n || ticks < samples_[i + 1].ticks;
        return lo && hi;
    };
    if (!in_seg(seg)) {
        auto it = std::upper_bound(samples_.begin(), samples_.end(), ticks,
                                   [](uint64_t t, const ClockSample& a) { return t < a.ticks; });
        size_t idx = static_cast<size_t>(it - samples_.begin());  // first sample with ticks > t
        seg = idx == 0 ? 0 : std::min(idx - 1, n - 2);
        cache_seg_ = seg;
    }
    const ClockSample& a = samples_[seg];
    // Exact integer path for the common ns_per_tick == 1 identity-like case is not needed: doubles represent
    // tick deltas up to 2^53 exactly, i.e. > 100 days at 1 GHz.
    double d = ticks >= a.ticks ? static_cast<double>(ticks - a.ticks) : -static_cast<double>(a.ticks - ticks);
    return clamp_to_i64(static_cast<double>(a.monotonic_ns) + d * slope_[seg]);
}

uint64_t ClockMap::to_ticks(int64_t ns) const {
    const size_t n = samples_.size();
    if (n == 0) return ns <= 0 ? 0 : static_cast<uint64_t>(static_cast<double>(ns) / ns_per_tick_);
    size_t seg = 0;
    double slope = ns_per_tick_;
    if (n >= 2) {
        auto it = std::upper_bound(samples_.begin(), samples_.end(), ns,
                                   [](int64_t t, const ClockSample& a) { return t < static_cast<int64_t>(a.monotonic_ns); });
        size_t idx = static_cast<size_t>(it - samples_.begin());
        seg = idx == 0 ? 0 : std::min(idx - 1, n - 2);
        slope = slope_[seg];
    }
    const ClockSample& a = samples_[seg];
    double t = static_cast<double>(a.ticks) + (static_cast<double>(ns) - static_cast<double>(a.monotonic_ns)) / slope;
    if (t <= 0) return 0;
    if (t >= 1.8e19) return ~0ull;
    return static_cast<uint64_t>(t);
}

int64_t ClockMap::realtime_offset_ns() const {
    if (samples_.empty()) return 0;
    // The most recent sample by ticks.
    const ClockSample& s = samples_.back();
    return sat_sub(static_cast<int64_t>(s.realtime_ns), static_cast<int64_t>(s.monotonic_ns));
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
    int64_t d = best_after_freeze_.offset_ns - frozen_value_.offset_ns;
    if (d < 0) d = -d;
    return static_cast<uint64_t>(d) > best_after_freeze_.rtt_ns / 2;
}

PingEstimator::Sample PingEstimator::apply_refinement() {
    if (refinement_available()) {
        frozen_value_ = best_after_freeze_;
        best_after_freeze_ = Sample{0, ~0ull};
    }
    return frozen_value_;
}

}  // namespace svkt::reader
