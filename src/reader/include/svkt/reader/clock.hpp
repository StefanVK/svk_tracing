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
// Samples are kept sorted by ticks; samples that would make the mapping non-monotonic are rejected.
// Not thread-safe (has a mutable last-segment cache); owned by the single model thread.
class ClockMap {
public:
    void set_ns_per_tick(double v);
    double ns_per_tick() const { return ns_per_tick_; }
    // Adds a sample. Returns true if it was inserted (false for duplicates / inconsistent samples).
    bool add(const ClockSample& s);
    int64_t to_ns(uint64_t ticks) const;
    // Inverse mapping (approximate; used when re-encoding).
    uint64_t to_ticks(int64_t ns) const;
    bool synchronized() const { return samples_.size() >= 2; }
    const std::vector<ClockSample>& samples() const { return samples_; }
    bool empty() const { return samples_.empty(); }
    // realtime_ns - monotonic_ns of the most recent sample (0 if none).
    int64_t realtime_offset_ns() const;
    void clear();

private:
    void rebuild_slopes();
    std::vector<ClockSample> samples_;
    std::vector<double> slope_;  // slope_[i]: ns per tick between samples i and i+1
    double ns_per_tick_ = 1.0;
    mutable size_t cache_seg_ = 0;
};

// How a stream is placed on the timeline.
struct Alignment {
    proto::AlignMethod method = proto::AlignMethod::Realtime;
    int64_t offset_ns = 0;      // stream_mono - timeline (see top of file)
    uint64_t rtt_ns = 0;        // Ping: round-trip of the sample used
    bool approximate = true;    // Realtime fallback or not yet settled
    bool from_file = false;     // came from a StreamAlignment record
    bool final = false;         // will not be recomputed automatically any more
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
    Sample best() const { return best_; }      // best sample so far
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
