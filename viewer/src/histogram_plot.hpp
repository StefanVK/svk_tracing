// SVKT viewer: a duration distribution (reader::DurationHistogram) drawn over a logarithmic time axis.
#pragma once

#include <svkt/reader/histogram.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace svkt::viewer {

// A histogram's counts in equal-width bins over log2(ns), at most max_bins and none narrower than a bucket. The
// reader's buckets are linear within each power of two, so they are not equally wide on a log axis: drawn one bar
// per bucket they would show a sawtooth. Each bucket's count is instead spread over the bins its part of
// [min, max + 1) covers, in proportion to the overlap (fractional counts; the bins sum to the count). Below
// kWholeBucketsBelow zones each bucket goes wholly into the bin of its midpoint: a single zone is one bar.
constexpr uint64_t kWholeBucketsBelow = 100;
struct LogBins {
    double x0 = 0, x1 = 1;       // log2(ns) at the left and right edge (at least one power of two apart)
    std::vector<double> counts;  // per bin, left to right
    double max_count() const;
};
// log2 position of a duration on the axis (0 counts as 0.5 ns, so it has a place left of 1 ns).
double log_x(double ns);
LogBins log_bins(const reader::DurationHistogram& h, int max_bins);
// Round durations (1, 2, 5 times a power of ten; only powers of ten when they give two or more) in [2^x0, 2^x1].
std::vector<double> log_ticks(double x0, double x1);
std::string format_tick(double ns);  // "500 ns", "2 µs", "10 ms"

// Draws the distribution at the cursor (as an item of the given width; the height includes the marker labels above
// and the tick labels below): per bin a pale bar with the count on a log scale (log(1 + count): a single zone still
// shows) behind a solid bar with the count on a linear scale, and lines at the given marker durations, each named
// above the plot (in the given order; a name that would overlap one drawn before it is left out).
struct HistogramMarker {
    int64_t ns;
    unsigned color;  // ImU32
    const char* label;
};
void draw_duration_histogram(const reader::DurationHistogram& h, float width, float plot_height,
                             const std::vector<HistogramMarker>& markers);
unsigned histogram_solid_color();
unsigned histogram_pale_color();

}  // namespace svkt::viewer
