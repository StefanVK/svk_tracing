#include "clock.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <chrono>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#if SVKT_HAVE_RDTSC && !defined(_MSC_VER)
#include <cpuid.h>
#endif

namespace svkt::detail::clk {

std::atomic<bool> g_use_tsc{false};

#if defined(_WIN32)
namespace {
uint64_t qpc_freq() noexcept {
    static const uint64_t f = [] {
        LARGE_INTEGER li;
        QueryPerformanceFrequency(&li);
        return static_cast<uint64_t>(li.QuadPart);
    }();
    return f;
}
}  // namespace

uint64_t monotonic_ns() noexcept {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    const uint64_t c = static_cast<uint64_t>(li.QuadPart);
    const uint64_t f = qpc_freq();
    // Exact integer formula from PROTOCOL 2.1 (no overflow for any realistic uptime).
    return (c / f) * 1000000000ull + (c % f) * 1000000000ull / f;
}

uint64_t realtime_ns() noexcept {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    // 100 ns intervals since 1601-01-01 -> ns since 1970-01-01
    const uint64_t kEpochDiff = 116444736000000000ull;
    return t >= kEpochDiff ? (t - kEpochDiff) * 100ull : 0;
}
#else
uint64_t monotonic_ns() noexcept {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t realtime_ns() noexcept {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
#endif

bool invariant_tsc() noexcept {
#if SVKT_HAVE_RDTSC
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, static_cast<int>(0x80000000u));
    if (static_cast<unsigned>(r[0]) < 0x80000007u) return false;
    __cpuid(r, static_cast<int>(0x80000007u));
    return (r[3] & (1 << 8)) != 0;
#else
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid(0x80000000u, &a, &b, &c, &d) || a < 0x80000007u) return false;
    if (!__get_cpuid(0x80000007u, &a, &b, &c, &d)) return false;
    return (d & (1u << 8)) != 0;
#endif
#else
    return false;
#endif
}

Sample take_sample(int tries) noexcept {
    Sample best{};
    uint64_t best_span = ~0ull;
    if (tries < 1) tries = 1;
    for (int i = 0; i < tries; ++i) {
        uint64_t a = ticks();
        uint64_t m = monotonic_ns();
        uint64_t r = realtime_ns();
        uint64_t b = ticks();
        uint64_t span = b >= a ? b - a : ~0ull;
        if (span < best_span) {
            best_span = span;
            best.ticks = a + span / 2;
            best.mono_ns = m;
            best.real_ns = r;
        }
    }
    return best;
}

namespace {
struct RawSample {
    uint64_t tsc, mono;
};
RawSample raw_sample() noexcept {
    RawSample best{};
    uint64_t best_span = ~0ull;
    for (int i = 0; i < 9; ++i) {
        uint64_t a = raw_tsc();
        uint64_t m = monotonic_ns();
        uint64_t b = raw_tsc();
        uint64_t span = b >= a ? b - a : ~0ull;
        if (span < best_span) {
            best_span = span;
            best.tsc = a + span / 2;
            best.mono = m;
        }
    }
    return best;
}
}  // namespace

double calibrate_tsc(int duration_ms) noexcept {
    RawSample s0 = raw_sample();
    // Sleep most of the interval, then spin to the target so the interval is accurate even
    // with a coarse sleep granularity.
    const uint64_t target = s0.mono + static_cast<uint64_t>(duration_ms) * 1000000ull;
    if (duration_ms > 4) std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms - 3));
    while (monotonic_ns() < target) {
    }
    RawSample s1 = raw_sample();
    if (s1.tsc <= s0.tsc || s1.mono <= s0.mono) return 0.0;
    return static_cast<double>(s1.mono - s0.mono) / static_cast<double>(s1.tsc - s0.tsc);
}

void ClockLog::set_init(const Sample& s) {
    std::lock_guard<std::mutex> lk(mu_);
    init_ = s;
    has_init_ = true;
    latest_ = s;
    last_medium_mono_ = s.mono_ns;
    last_coarse_mono_ = s.mono_ns;
}

void ClockLog::add_periodic(const Sample& s) {
    std::lock_guard<std::mutex> lk(mu_);
    fine_.push(s);
    if (s.mono_ns - last_medium_mono_ >= 10ull * 1000000000ull) {
        medium_.push(s);
        last_medium_mono_ = s.mono_ns;
    }
    if (s.mono_ns - last_coarse_mono_ >= 60ull * 1000000000ull) {
        coarse_.push(s);
        last_coarse_mono_ = s.mono_ns;
    }
    latest_ = s;
}

std::vector<Sample> ClockLog::all() const {
    std::vector<Sample> v;
    {
        std::lock_guard<std::mutex> lk(mu_);
        v.reserve(1 + fine_.count + medium_.count + coarse_.count);
        if (has_init_) v.push_back(init_);
        for (const Ring* r : {&coarse_, &medium_, &fine_})
            for (uint32_t i = 0; i < r->count; ++i) v.push_back(r->at(i));
    }
    std::sort(v.begin(), v.end(), [](const Sample& a, const Sample& b) { return a.ticks < b.ticks; });
    v.erase(std::unique(v.begin(), v.end(), [](const Sample& a, const Sample& b) { return a.ticks == b.ticks; }),
            v.end());
    return v;
}

Sample ClockLog::latest() const {
    std::lock_guard<std::mutex> lk(mu_);
    return latest_;
}

Mapper::Mapper(std::vector<Sample> samples, double ns_per_tick) : s_(std::move(samples)), npt_(ns_per_tick) {
    std::sort(s_.begin(), s_.end(), [](const Sample& a, const Sample& b) { return a.ticks < b.ticks; });
    if (!(npt_ > 0)) npt_ = 1.0;
}

namespace {
int64_t clamp_to_i64(double v) noexcept {
    if (!(v == v)) return 0;  // NaN
    if (v >= 9.2e18) return INT64_MAX;
    if (v <= -9.2e18) return INT64_MIN;
    return static_cast<int64_t>(v);
}

// Signed difference t - base as a double. Raw TSC values pass 2^53 after about 34 days at 3 GHz, so converting
// each to double before subtracting would round them; the difference itself is exact up to 2^53 ticks.
double signed_delta(uint64_t t, uint64_t base) noexcept {
    return t >= base ? static_cast<double>(t - base) : -static_cast<double>(base - t);
}

// base + delta as in the reader's ClockMap: the base (a sample's monotonic ns) stays an integer, floor keeps the
// result monotonic across the base.
int64_t base_plus(uint64_t base, double delta) noexcept {
    if (base > uint64_t(INT64_MAX)) return clamp_to_i64(static_cast<double>(base) + delta);
    const int64_t d = clamp_to_i64(std::floor(delta));
    const int64_t b = static_cast<int64_t>(base);
    if (d > 0 && b > INT64_MAX - d) return INT64_MAX;
    return b + d;  // b >= 0, d >= INT64_MIN: no underflow below INT64_MIN
}
}  // namespace

int64_t Mapper::to_ns(uint64_t t) const {
    if (s_.empty()) return clamp_to_i64(static_cast<double>(t) * npt_);
    if (s_.size() == 1) {
        const Sample& a = s_[0];
        return base_plus(a.mono_ns, signed_delta(t, a.ticks) * npt_);
    }
    // find segment [i, i+1] bracketing t (extrapolate from the nearest segment beyond the ends)
    auto it = std::upper_bound(s_.begin(), s_.end(), t, [](uint64_t v, const Sample& s) { return v < s.ticks; });
    size_t i;
    if (it == s_.begin()) i = 0;
    else if (it == s_.end()) i = s_.size() - 2;
    else i = static_cast<size_t>(it - s_.begin()) - 1;
    if (i + 1 >= s_.size()) i = s_.size() - 2;
    const Sample& a = s_[i];
    const Sample& b = s_[i + 1];
    double slope = b.ticks > a.ticks
                       ? signed_delta(b.mono_ns, a.mono_ns) / static_cast<double>(b.ticks - a.ticks)
                       : npt_;
    if (!(slope > 0) || !std::isfinite(slope)) slope = npt_;
    return base_plus(a.mono_ns, signed_delta(t, a.ticks) * slope);
}

int64_t Mapper::mono_to_real(int64_t mono) const {
    if (s_.empty()) return 0;
    const Sample* best = &s_[0];
    int64_t bd = INT64_MAX;
    for (const Sample& s : s_) {
        int64_t d = static_cast<int64_t>(s.mono_ns) - mono;
        if (d < 0) d = -d;
        if (d < bd) {
            bd = d;
            best = &s;
        }
    }
    return static_cast<int64_t>(best->real_ns) + (mono - static_cast<int64_t>(best->mono_ns));
}

}  // namespace svkt::detail::clk
