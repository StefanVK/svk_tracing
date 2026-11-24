// SVKT reader: clock mapping (PROTOCOL 2.2) and cross-stream alignment (PROTOCOL 2.3).
//
// Time conventions used throughout the reader library:
//   * ticks          - raw producer timestamps (u64).
//   * local ns       - a stream's monotonic_ns (int64), obtained via ClockMap. Everything stored in the model is
//                      in local ns of its stream.
//   * timeline ns    - the unified timeline (the consumer's monotonic clock, or a file's reference timeline):
//                         timeline = local - alignment.offset_ns + user_offset_ns
//                      i.e. alignment.offset_ns follows the Ping/Pong convention "producer_mono - consumer_mono"
//                      and user_offset_ns moves a stream later on the timeline when positive.
//   The same conventions are used for the file-only records StreamAlignment.offset_ns and TimeOffset.offset_ns.
#pragma once

#include <svkt/protocol.hpp>
#include <svkt/reader/series.hpp>  // sat_add / sat_sub

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace svkt::reader {

struct ClockSample {
    uint64_t ticks = 0;
    uint64_t monotonic_ns = 0;
    uint64_t realtime_ns = 0;
};

// Piecewise-linear ticks -> local monotonic ns mapping.
//  * >= 2 samples: interpolate between the bracketing samples, extrapolate from the nearest segment beyond the ends.
//  * 1 sample: anchored at the sample with Hello.ns_per_tick ("unsynchronised").
//  * 0 samples: ticks * ns_per_tick ("unsynchronised").
// Samples are kept sorted by ticks; samples that would make the mapping non-monotonic are rejected. They are held in
// a balanced tree, so samples arriving out of order (merged files, re-sent clock logs, hostile input) cost O(log n)
// each; to_ns() works from a cached segment (no tree access while consecutive ticks stay in one segment).
// Not thread-safe (has a mutable segment cache); owned by the single model thread.
class ClockMap {
public:
    void set_ns_per_tick(double v);
    double ns_per_tick() const { return ns_per_tick_; }
    // Adds a sample. Returns true if it was inserted (false for duplicates / inconsistent samples).
    bool add(const ClockSample& s);
    // The mapping: the segment start's monotonic ns (an integer) plus floor(tick delta * slope). Inline: ticks at or
    // after the start of the cached segment (twice per zone on ingest); the rest, and the first call in a segment,
    // in to_ns_slow(). Both give the same result.
    int64_t to_ns(uint64_t ticks) const {
        if (ticks >= cache_.fast_lo && ticks < cache_.fast_hi) {
            const double d = static_cast<double>(ticks - cache_.fast_lo) * cache_.slope;
            if (d < 9.2e18) {                               // false for +inf too
                const int64_t x = static_cast<int64_t>(d);  // floor: d >= 0
                return x <= cache_.room ? cache_.base + x : kTimeMax;
            }
        }
        return to_ns_slow(ticks);
    }
    // Inverse mapping (approximate; used when re-encoding).
    uint64_t to_ticks(int64_t ns) const;
    bool synchronized() const { return samples_.size() >= 2; }
    size_t size() const { return samples_.size(); }
    bool empty() const { return samples_.empty(); }
    // The sample with the largest ticks (the newest). Requires !empty().
    const ClockSample& back() const { return *samples_.rbegin(); }
    // Calls f(const ClockSample&) for every sample in tick order.
    template <class F>
    void for_each(F&& f) const {
        for (const ClockSample& s : samples_) f(s);
    }
    // realtime_ns - monotonic_ns of the most recent sample (0 if none).
    int64_t realtime_offset_ns() const;
    // realtime_ns - monotonic_ns of the sample nearest to local monotonic time `local_ns` (0 if none): the wall
    // clock the producer reported around that time is local_ns + this. Using the nearest sample (rather than one
    // offset for the whole stream) follows wall-clock steps (NTP step, resume) the way the producer saw them.
    int64_t realtime_offset_at(int64_t local_ns) const;
    size_t memory_bytes() const { return samples_.size() * (sizeof(ClockSample) + 4 * sizeof(void*)); }
    void clear();

private:
    struct MonoKey {
        int64_t ns;
    };
    // Orders samples by ticks. Lookups by monotonic ns use the same order: add() keeps monotonic_ns strictly
    // increasing with ticks.
    struct Less {
        using is_transparent = void;
        bool operator()(const ClockSample& a, const ClockSample& b) const { return a.ticks < b.ticks; }
        bool operator()(const ClockSample& a, MonoKey k) const { return k.ns >= 0 && a.monotonic_ns < uint64_t(k.ns); }
        bool operator()(MonoKey k, const ClockSample& a) const { return k.ns < 0 || uint64_t(k.ns) < a.monotonic_ns; }
    };
    using Set = std::set<ClockSample, Less>;
    // Segment [a, b) of two consecutive samples; the first segment extends to -inf, the last one to +inf. With a
    // single sample, the whole range around it. A default-constructed Segment is invalid (the cache is empty).
    struct Segment {
        bool valid = false;
        bool open_lo = true, open_hi = true;
        uint64_t lo = 0, hi = 0;  // a.ticks, b.ticks
        uint64_t a_mono = 0;
        double slope = 1.0;  // ns per tick
        // to_ns()'s inline range [fast_lo, fast_hi): from lo to the segment's end, empty while invalid or when
        // a_mono exceeds int64 (base_plus's all-double sum). base = a_mono, room = kTimeMax - base.
        uint64_t fast_lo = ~0ull, fast_hi = 0;
        int64_t base = 0, room = 0;
        void set_fast();
    };
    Segment segment_from(Set::const_iterator a) const;  // a: first sample of the segment; requires size() >= 2
    double slope_between(const ClockSample& a, const ClockSample& b) const;
    int64_t to_ns_slow(uint64_t ticks) const;
    Set samples_;
    double ns_per_tick_ = 1.0;
    mutable Segment cache_;
};

// How a stream is placed on the timeline.
struct Alignment {
    proto::AlignMethod method = proto::AlignMethod::Realtime;
    int64_t offset_ns = 0;    // stream_mono - timeline (see top of file)
    uint64_t rtt_ns = 0;      // Ping: round-trip of the sample used
    bool approximate = true;  // Realtime fallback or not yet settled
    bool from_file = false;   // came from a StreamAlignment record
    bool final = false;       // will not be recomputed automatically any more
};

const char* align_method_name(proto::AlignMethod m);

inline constexpr int64_t kSameDomainRealtimeTolerance = 50'000'000;  // 50 ms (PROTOCOL 2.3)

// Same clock domain test: non-empty equal ids AND realtime offsets agreeing within 50 ms.
bool same_clock_domain(const std::string& domain_a, int64_t realtime_offset_a, const std::string& domain_b,
                       int64_t realtime_offset_b);

// Realtime fallback offset (stream_mono - reference_mono) assuming both realtime clocks agree.
inline int64_t realtime_alignment_offset(int64_t stream_realtime_offset, int64_t reference_realtime_offset) {
    return sat_sub(reference_realtime_offset, stream_realtime_offset);  // inputs come from the wire
}

// Min-RTT Ping/Pong offset estimator (PROTOCOL 2.3).
// The estimate is "frozen" once enough samples were taken (and the producer finished sending its history, which
// otherwise inflates the RTT); afterwards better samples are only offered as a refinement that callers must apply
// explicitly (and log).
class PingEstimator {
public:
    struct Sample {
        int64_t offset_ns = 0;
        uint64_t rtt_ns = 0;
    };
    // consumer_send/recv: consumer monotonic ns; producer_mono: Pong.monotonic_ns.
    void add(uint64_t consumer_send_ns, uint64_t consumer_recv_ns, uint64_t producer_mono_ns);
    // Call when the producer's history has been fully received (HistoryEnd).
    void history_done();
    size_t count() const { return count_; }
    bool has_estimate() const { return count_ > 0; }
    bool frozen() const { return frozen_; }
    Sample best() const { return best_; }                               // best sample so far
    Sample current() const { return frozen_ ? frozen_value_ : best_; }  // the value to use
    // A refinement is available when a later sample has a much lower RTT and a noticeably different offset.
    bool refinement_available() const;
    // Applies the refinement (returns the new value).
    Sample apply_refinement();

    static constexpr size_t kFreezeAfterHistory = 4;  // pongs after HistoryEnd before freezing
    static constexpr size_t kFreezeTotal = 16;        // or this many pongs in total

private:
    size_t count_ = 0, count_after_history_ = 0;
    bool history_done_ = false, frozen_ = false;
    Sample best_{0, ~0ull};
    Sample best_after_freeze_{0, ~0ull};
    Sample frozen_value_{};
};

}  // namespace svkt::reader
