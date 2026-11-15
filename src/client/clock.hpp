// Producer clocks (DESIGN 1.6, PROTOCOL 2): ticks, monotonic/realtime ns, bracketed
// ClockSync samples, TSC calibration and the retained clock log.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define SVKT_HAVE_RDTSC 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <x86intrin.h>
#define SVKT_HAVE_RDTSC 1
#else
#define SVKT_HAVE_RDTSC 0
#endif

namespace svkt::detail::clk {

// System-wide monotonic clock in ns: QPC with the exact integer formula on Windows,
// CLOCK_MONOTONIC on Linux.
uint64_t monotonic_ns() noexcept;
// Wall clock, ns since the Unix epoch.
uint64_t realtime_ns() noexcept;
// CPUID 0x80000007 EDX bit 8.
bool invariant_tsc() noexcept;

// Set once by init() before recording is enabled; read on every event.
extern std::atomic<bool> g_use_tsc;

inline uint64_t ticks() noexcept {
#if SVKT_HAVE_RDTSC
    if (g_use_tsc.load(std::memory_order_relaxed)) return __rdtsc();
#endif
    return monotonic_ns();
}

inline uint64_t raw_tsc() noexcept {
#if SVKT_HAVE_RDTSC
    return __rdtsc();
#else
    return monotonic_ns();
#endif
}

struct Sample {
    uint64_t ticks = 0;
    uint64_t mono_ns = 0;
    uint64_t real_ns = 0;
};

// Tightly bracketed sample: minimum-latency of `tries` (tick, clocks, tick) reads; the tick is
// the midpoint of the best bracket.
Sample take_sample(int tries = 7) noexcept;

// Measures ns_per_tick over ~duration_ms using bracketed samples of the raw TSC.
double calibrate_tsc(int duration_ms) noexcept;

// Retained samples (PROTOCOL 2.2): the init sample + one per 100 ms for the last 60 s + one per 10 s for the last
// hour + one per minute in a 1024-entry ring (~17 h). Consumers interpolate linearly between samples, so the spacing
// bounds the mapping error when the tick rate drifts against CLOCK_MONOTONIC (NTP slewing; WSL2 was measured
// changing the rate by ~5 % in steps, which 1 s spacing turned into ~0.5 ms errors). At most ~2000 samples (48 KB).
// Thread-safe (small mutex).
class ClockLog {
public:
    static constexpr uint32_t kFine = 600;               // 100 ms spacing, 60 s
    static constexpr uint32_t kMedium = 360;             // 10 s spacing, 1 h
    static constexpr uint32_t kCoarse = 1024;            // 60 s spacing, ~17 h
    static constexpr uint64_t kPeriodNs = 100000000ull;  // add_periodic cadence expected from the service thread

    void set_init(const Sample& s);
    // Called about every kPeriodNs by the service thread.
    void add_periodic(const Sample& s);
    // All retained samples sorted by ticks (duplicates removed).
    std::vector<Sample> all() const;
    Sample latest() const;
    // fork() handling (POSIX): held across fork() so the child inherits it unlocked.
    std::mutex& fork_mutex() const noexcept { return mu_; }

private:
    struct Ring {
        Sample* buf;
        uint32_t cap, count = 0, head = 0;
        void push(const Sample& s) {
            buf[head] = s;
            head = (head + 1) % cap;
            if (count < cap) ++count;
        }
        const Sample& at(uint32_t i) const { return buf[(head + cap - count + i) % cap]; }  // oldest first
    };
    mutable std::mutex mu_;
    Sample init_{};
    bool has_init_ = false;
    Sample fine_buf_[kFine];
    Sample medium_buf_[kMedium];
    Sample coarse_buf_[kCoarse];
    Ring fine_{fine_buf_, kFine};
    Ring medium_{medium_buf_, kMedium};
    Ring coarse_{coarse_buf_, kCoarse};
    uint64_t last_medium_mono_ = 0, last_coarse_mono_ = 0;
    Sample latest_{};
};

// Piecewise-linear ticks -> monotonic ns mapping (PROTOCOL 2.2 consumer mapping).
class Mapper {
public:
    Mapper() = default;
    Mapper(std::vector<Sample> samples, double ns_per_tick);
    int64_t to_ns(uint64_t ticks) const;
    // realtime ns corresponding to a monotonic ns value (nearest sample's offset).
    int64_t mono_to_real(int64_t mono_ns) const;

private:
    std::vector<Sample> s_;
    double npt_ = 1.0;
};

}  // namespace svkt::detail::clk
