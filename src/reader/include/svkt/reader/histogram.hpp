// SVKT reader: log-bucketed duration histogram (HDR histogram style) for per-name statistics and percentiles.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace svkt::reader {

// Counts of durations (ns) in buckets whose width grows with the value: values below kSub each have a bucket of
// their own; above, every power of two [2^k, 2^(k+1)) is split into kSub equal buckets. A bucket is at most 1/kSub
// (6.25 %) of its values wide, so its midpoint is within about 3 % of any value in it. Adding is O(1) (a bit scan),
// merging adds the bucket counts, and memory grows only with the powers of two in use: durations from 1 us to 10 ms
// (14 powers of two) take 14 * kSub counters. The exact minimum and maximum are kept too: quantiles are clamped to
// them, so the 0 and 1 quantiles are exact.
class DurationHistogram {
public:
    static constexpr uint32_t kSubBits = 4;
    static constexpr uint32_t kSub = 1u << kSubBits;

    // Bucket of a value; for int64 durations (< 2^63) at most 959. Values >= kSub: shift = bit length - 1 - kSubBits,
    // bucket = (shift + 1) * kSub + (v >> shift) - kSub. Without a branch: v | kSub has the bit length of v there,
    // and gives shift 0 below kSub, where the bucket is v itself.
    static constexpr uint32_t bucket_of(uint64_t v) {
        const uint32_t shift = static_cast<uint32_t>(std::bit_width(v | kSub)) - 1 - kSubBits;
        return shift * kSub + static_cast<uint32_t>(v >> shift);
    }
    // Smallest value in bucket b, and the number of values in it (b <= 959: lo + width <= 2^63).
    static constexpr uint64_t bucket_lo(uint32_t b) {
        return b < kSub ? b : static_cast<uint64_t>(kSub + b % kSub) << (b / kSub - 1);
    }
    static constexpr uint64_t bucket_width(uint32_t b) { return b < kSub ? 1 : uint64_t(1) << (b / kSub - 1); }

    // Adds n durations of v ns (negative counts as 0).
    void add(int64_t v, uint64_t n = 1) {
        if (n == 0) return;
        v = std::max<int64_t>(v, 0);
        const uint32_t b = bucket_of(static_cast<uint64_t>(v));
        // One unsigned compare covers an empty histogram and b on either side of the range (b < first_ wraps).
        if (b - first_ >= counts_.size()) [[unlikely]]
            grow(b);
        counts_[b - first_] += n;
        count_ += n;
        min_ = std::min(min_, v);
        max_ = std::max(max_, v);
    }
    void merge(const DurationHistogram& o) {
        if (o.count_ == 0) return;
        grow(o.first_);
        grow(o.end_bucket() - 1);
        for (size_t i = 0; i < o.counts_.size(); ++i) counts_[o.first_ - first_ + i] += o.counts_[i];
        count_ += o.count_;
        min_ = std::min(min_, o.min_);
        max_ = std::max(max_, o.max_);
    }

    uint64_t count() const { return count_; }
    bool empty() const { return count_ == 0; }
    // (Not min() / max(): <windows.h> without NOMINMAX defines those as macros.)
    int64_t min_value() const { return count_ ? min_ : 0; }
    int64_t max_value() const { return max_; }
    // Buckets [first_bucket(), end_bucket()) may hold counts; at() is 0 outside.
    uint32_t first_bucket() const { return first_; }
    uint32_t end_bucket() const { return first_ + static_cast<uint32_t>(counts_.size()); }
    uint64_t at(uint32_t b) const { return b >= first_ && b < end_bucket() ? counts_[b - first_] : 0; }

    // The q-quantile (q in [0, 1]) by the nearest-rank method: the midpoint of the bucket holding the
    // ceil(q * count)-th smallest duration, clamped to [min, max]. 0 when empty.
    int64_t quantile(double q) const {
        if (count_ == 0) return 0;
        if (!(q > 0)) return min_;
        if (q >= 1) return max_;
        // The epsilon keeps q * count from rounding up past an exact integer rank (0.99 * 100 = 99.000000000000014).
        const double r = std::ceil(q * static_cast<double>(count_) - 1e-9 * static_cast<double>(count_));
        const uint64_t rank = std::clamp<uint64_t>(r < 1 ? 1 : static_cast<uint64_t>(r), 1, count_);
        uint64_t cum = 0;
        for (size_t i = 0; i < counts_.size(); ++i) {
            cum += counts_[i];
            if (cum >= rank) {
                const uint32_t b = first_ + static_cast<uint32_t>(i);
                const uint64_t mid = bucket_lo(b) + (bucket_width(b) - 1) / 2;
                return std::clamp(static_cast<int64_t>(mid), min_, max_);
            }
        }
        return max_;
    }

    // Same durations in the same buckets (however the bucket range grew).
    friend bool operator==(const DurationHistogram& a, const DurationHistogram& b) {
        if (a.count_ != b.count_ || a.min_value() != b.min_value() || a.max_ != b.max_) return false;
        const uint32_t lo = std::min(a.first_, b.first_), hi = std::max(a.end_bucket(), b.end_bucket());
        for (uint32_t i = lo; i < hi; ++i)
            if (a.at(i) != b.at(i)) return false;
        return true;
    }

private:
    // Makes bucket b addressable, growing by whole powers of two (each is added at most once per direction).
    void grow(uint32_t b) {
        const uint32_t lo = b & ~(kSub - 1), hi = (b | (kSub - 1)) + 1;
        if (counts_.empty()) {
            first_ = lo;
            counts_.assign(hi - lo, 0);
        } else if (b < first_) {
            counts_.insert(counts_.begin(), first_ - lo, 0);
            first_ = lo;
        } else if (b >= end_bucket()) {
            counts_.resize(hi - first_, 0);
        }
    }

    std::vector<uint64_t> counts_;
    uint64_t count_ = 0;
    int64_t min_ = std::numeric_limits<int64_t>::max(), max_ = 0;
    uint32_t first_ = 0;
};

}  // namespace svkt::reader
