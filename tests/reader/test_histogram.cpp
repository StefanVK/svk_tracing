// DurationHistogram: bucket layout, quantiles against exact percentiles, merging, edge values.
#include "svkt_gtest.hpp"
#include <svkt/reader/histogram.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

using namespace svkt::reader;

namespace {

using H = DurationHistogram;

// Exact nearest-rank quantile of sorted values.
int64_t exact_quantile(const std::vector<int64_t>& sorted, double q) {
    const double r = std::ceil(q * double(sorted.size()) - 1e-9 * double(sorted.size()));
    const size_t rank = std::clamp<size_t>(r < 1 ? 1 : size_t(r), 1, sorted.size());
    return sorted[rank - 1];
}

}  // namespace

// histogram: buckets tile the values without gaps, each at most 1/16 of its values wide
TEST(Histogram, BucketsTileTheValuesWithoutGapsEachAtMost116OfItsValuesWide) {
    EXPECT_EQ(H::bucket_of(0), 0);
    for (uint64_t v = 0; v < 2 * H::kSub; ++v) {  // small values are exact
        EXPECT_EQ(H::bucket_of(v), v);
        EXPECT_EQ(H::bucket_width(uint32_t(v)), 1);
    }
    const uint32_t last = H::bucket_of(uint64_t(std::numeric_limits<int64_t>::max()));
    EXPECT_EQ(last, 959);
    for (uint32_t b = 0; b < last; ++b) {
        EXPECT_EQ(H::bucket_lo(b) + H::bucket_width(b), H::bucket_lo(b + 1));
        EXPECT_EQ(H::bucket_of(H::bucket_lo(b)), b);
        EXPECT_EQ(H::bucket_of(H::bucket_lo(b) + H::bucket_width(b) - 1), b);
        if (b >= H::kSub) {
            EXPECT_LE(H::bucket_width(b) * H::kSub, H::bucket_lo(b));
        }
    }
    EXPECT_EQ(H::bucket_lo(last) + (H::bucket_width(last) - 1), uint64_t(std::numeric_limits<int64_t>::max()));
}

// histogram: quantiles are within the bucket error of the exact percentiles
TEST(Histogram, QuantilesAreWithinTheBucketErrorOfTheExactPercentiles) {
    std::mt19937_64 rng(7);
    // Log-uniform over 100 ns .. 100 ms, plus a slow second population (bimodal), plus a few exact small values.
    std::uniform_real_distribution<double> lg(2.0, 8.0);
    std::vector<int64_t> v;
    H h;
    for (int i = 0; i < 200000; ++i) {
        const int64_t d = i % 50 == 0 ? int64_t(5e7 + double(i)) : int64_t(std::pow(10.0, lg(rng)));
        v.push_back(d);
        h.add(d);
    }
    for (int64_t d : {0, 1, 7, 31}) {
        v.push_back(d);
        h.add(d);
    }
    std::sort(v.begin(), v.end());
    ASSERT_EQ(h.count(), v.size());
    EXPECT_EQ(h.min_value(), 0);
    EXPECT_EQ(h.max_value(), v.back());
    EXPECT_EQ(h.quantile(0), 0);
    EXPECT_EQ(h.quantile(1), v.back());
    for (double q : {0.00001, 0.01, 0.25, 0.5, 0.9, 0.95, 0.98, 0.99, 0.999, 0.9999}) {
        const double exact = double(exact_quantile(v, q)), got = double(h.quantile(q));
        SCOPED_TRACE(::testing::Message() << "q = " << q << " exact " << exact << " got " << got);
        EXPECT_LE(std::abs(got - exact), exact / 32.0 + 1.0);
    }
}

// histogram: nearest rank, small counts, clamping, merge
TEST(Histogram, NearestRankSmallCountsClampingMerge) {
    H h;
    EXPECT_TRUE(h.empty());
    EXPECT_EQ(h.quantile(0.5), 0);
    EXPECT_EQ(h.min_value(), 0);
    for (int64_t d = 1; d <= 100; ++d) h.add(d);  // all below 2 * kSub are exact; the rest within 1/32
    EXPECT_EQ(h.quantile(0.01), 1);
    EXPECT_EQ(h.quantile(0.2), 20);
    EXPECT_LE(std::abs(h.quantile(0.99) - 99), 2);  // rank 99 exactly (not 100 from 0.99 * 100 rounding up)
    EXPECT_EQ(h.quantile(0.999), 100);              // bucket midpoint clamped to the max
    H one;
    one.add(123456789);
    for (double q : {0.0, 0.5, 0.99, 1.0}) EXPECT_EQ(one.quantile(q), 123456789);
    H neg;
    neg.add(-5, 3);
    EXPECT_EQ(neg.count(), 3);
    EXPECT_EQ(neg.quantile(0.5), 0);
    neg.add(0, 0);
    EXPECT_EQ(neg.count(), 3);

    // Merging (in any order, with bucket ranges grown differently) equals adding everything to one histogram.
    std::mt19937_64 rng(3);
    std::uniform_int_distribution<int64_t> small(0, 3000), large(1000000, 900000000);
    H a, b, all;
    for (int i = 0; i < 5000; ++i) {
        const int64_t x = small(rng), y = large(rng);
        a.add(x);
        b.add(y);
        all.add(y);
        all.add(x);
    }
    H ab = a, ba = b;
    ab.merge(b);
    ba.merge(a);
    EXPECT_EQ(ab, all);
    EXPECT_EQ(ba, all);
    EXPECT_FALSE(a == all);
    H e;
    e.merge(H{});
    EXPECT_TRUE(e.empty());
    e.merge(a);
    EXPECT_EQ(e, a);
    EXPECT_EQ(e.quantile(0.5), a.quantile(0.5));
}
