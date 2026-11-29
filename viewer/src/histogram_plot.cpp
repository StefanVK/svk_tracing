#include "histogram_plot.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace svkt::viewer {

using reader::DurationHistogram;

double LogBins::max_count() const {
    double m = 0;
    for (double c : counts) m = std::max(m, c);
    return m;
}

double log_x(double ns) { return std::log2(std::max(ns, 0.5)); }

LogBins log_bins(const DurationHistogram& h, int max_bins) {
    LogBins out;
    if (h.empty()) {
        out.counts.assign(size_t(std::max(max_bins, 1)), 0.0);
        return out;
    }
    // The values lie in [min, max]; a value v covers [v, v + 1).
    const double vmin = double(h.min_value()), vend = double(h.max_value()) + 1.0;
    out.x0 = log_x(vmin);
    out.x1 = log_x(vend);
    const bool narrow = out.x1 - out.x0 < 1.0;  // then an axis one power of two wide around it (a narrow peak)
    const double span = narrow ? 1.0 : out.x1 - out.x0;
    // No bin narrower than a bucket (log2(17/16) of a power of two at most, from 32 ns up): finer bins could only
    // show a bucket as a block over several of them (one sample as a wide plateau) or as a comb.
    const int n = std::clamp(int(span / std::log2(17.0 / 16.0)), 1, std::max(max_bins, 1));
    out.counts.assign(size_t(n), 0.0);
    if (narrow) {  // centred on the middle of the middle bin, not on the edge between two
        const double c = (out.x0 + out.x1) / 2;
        out.x0 = c - (double(n / 2) + 0.5) / double(n);
        out.x1 = out.x0 + 1.0;
    }
    const double scale = double(n) / (out.x1 - out.x0);
    // Few zones: each bucket wholly in the bin of its midpoint, so a zone is one bar, never split over two.
    const bool whole = h.count() < kWholeBucketsBelow;
    for (uint32_t b = h.first_bucket(); b < h.end_bucket(); ++b) {
        const uint64_t c = h.at(b);
        if (c == 0) continue;
        const double lo = std::max(double(DurationHistogram::bucket_lo(b)), vmin);
        const double hi = std::min(double(DurationHistogram::bucket_lo(b) + DurationHistogram::bucket_width(b)), vend);
        const double f0 = (log_x(lo) - out.x0) * scale, f1 = (log_x(hi) - out.x0) * scale;
        if (whole) {
            const double mid = std::clamp((lo + hi) / 2, vmin + 0.5, vend - 0.5);
            out.counts[size_t(std::clamp(int((log_x(mid) - out.x0) * scale), 0, n - 1))] += double(c);
            continue;
        }
        if (!(f1 > f0)) {
            out.counts[size_t(std::clamp(int(f0), 0, n - 1))] += double(c);
            continue;
        }
        const int i0 = std::max(0, int(std::floor(f0))), i1 = std::min(n, int(std::ceil(f1)));
        for (int i = i0; i < i1; ++i) {
            const double overlap = std::min(f1, double(i + 1)) - std::max(f0, double(i));
            if (overlap > 0) out.counts[size_t(i)] += double(c) * overlap / (f1 - f0);
        }
    }
    return out;
}

std::vector<double> log_ticks(double x0, double x1) {
    std::vector<double> out;
    const double l0 = x0 * std::log10(2.0), l1 = x1 * std::log10(2.0);
    const int k_end = int(std::floor(l1));
    for (int k = std::max(0, int(std::ceil(l0))); k <= k_end; ++k) out.push_back(std::pow(10.0, k));
    if (out.size() >= 2) return out;
    out.clear();
    for (int k = std::max(0, int(std::floor(l0))); k <= k_end; ++k)
        for (double m : {1.0, 2.0, 5.0}) {
            const double v = m * std::pow(10.0, k), x = std::log2(v);
            if (x >= x0 && x <= x1) out.push_back(v);
        }
    return out;
}

std::string format_tick(double ns) {
    char buf[32];
    if (ns >= 1e9) std::snprintf(buf, sizeof buf, "%g s", ns / 1e9);
    else if (ns >= 1e6) std::snprintf(buf, sizeof buf, "%g ms", ns / 1e6);
    else if (ns >= 1e3) std::snprintf(buf, sizeof buf, "%g \xC2\xB5s", ns / 1e3);
    else std::snprintf(buf, sizeof buf, "%g ns", ns);
    return buf;
}

unsigned histogram_solid_color() { return ImGui::GetColorU32(ImGuiCol_PlotHistogram); }
unsigned histogram_pale_color() { return ImGui::GetColorU32(ImGuiCol_PlotHistogram, 0.3f); }

void draw_duration_histogram(const DurationHistogram& h, float width, float plot_height,
                             const std::vector<HistogramMarker>& markers) {
    const float fs = ImGui::GetFontSize();
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float label_h = fs + 2;
    ImGui::Dummy(ImVec2(width, label_h + plot_height + 3 + label_h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p(top.x, top.y + label_h);  // the plot's top left
    const float bottom = p.y + plot_height;
    // Neutral grey (the theme's FrameBg is blue, as is the p50 marker).
    dl->AddRectFilled(p, ImVec2(p.x + width, bottom), IM_COL32(255, 255, 255, 16));
    // Bars at least about 3 px wide with a 1 px gap (wider when the buckets are: a narrow distribution).
    const LogBins lb = log_bins(h, std::max(8, int(width / 3)));
    const int n = int(lb.counts.size());
    const double maxc = lb.max_count();
    if (maxc <= 0) return;
    const double log_max = std::log1p(maxc);
    const float bw = width / float(n);
    const float gap = bw >= 3 ? 1.0f : 0.0f;
    const ImU32 pale = histogram_pale_color(), solid = histogram_solid_color();
    for (int i = 0; i < n; ++i) {
        const double c = lb.counts[size_t(i)];
        if (c <= 0) continue;
        const float x0 = p.x + float(i) * bw, x1 = x0 + bw - gap;
        const float hl = std::max(1.0f, float(std::log1p(c) / log_max) * plot_height);
        const float hs = float(c / maxc) * plot_height;
        dl->AddRectFilled(ImVec2(x0, bottom - hl), ImVec2(x1, bottom), pale);
        if (hs >= 0.5f) dl->AddRectFilled(ImVec2(x0, bottom - hs), ImVec2(x1, bottom), solid);
    }
    auto x_at = [&](double ns) { return p.x + float((log_x(ns) - lb.x0) / (lb.x1 - lb.x0)) * width; };
    // Marker lines, and their names above the plot (so they need not be told apart by color alone).
    std::vector<std::pair<float, float>> taken;  // label extents drawn so far
    for (const HistogramMarker& m : markers) {
        // (std::clamp needs lo <= hi: in a very narrow plot, lines and labels start at its left edge.)
        const float x = std::round(std::clamp(x_at(double(m.ns) + 0.5), p.x, std::max(p.x, p.x + width - 1)));
        dl->AddLine(ImVec2(x + 0.5f, p.y - 3), ImVec2(x + 0.5f, bottom), m.color);
        if (!m.label) continue;
        const float tw = ImGui::CalcTextSize(m.label).x;
        const float lx = std::clamp(x + 0.5f - tw / 2, p.x, std::max(p.x, p.x + width - tw));
        const float pad = fs * 0.3f;
        const bool overlaps = std::any_of(taken.begin(), taken.end(), [&](const std::pair<float, float>& t) {
            return lx < t.second + pad && lx + tw + pad > t.first;
        });
        if (overlaps) continue;
        dl->AddText(ImVec2(lx, top.y), m.color, m.label);
        taken.emplace_back(lx, lx + tw);
    }
    // Ticks and their labels below the plot; a label that would overlap the previous one is left out.
    const ImU32 tick_col = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    float last_right = -1e9f;
    for (double v : log_ticks(lb.x0, lb.x1)) {
        const float x = std::round(x_at(v));
        dl->AddLine(ImVec2(x + 0.5f, bottom), ImVec2(x + 0.5f, bottom + 3), tick_col);
        const std::string s = format_tick(v);
        const float tw = ImGui::CalcTextSize(s.c_str()).x;
        const float lx = std::clamp(x - tw / 2, p.x, std::max(p.x, p.x + width - tw));
        if (lx < last_right + fs * 0.5f) continue;
        dl->AddText(ImVec2(lx, bottom + 3), tick_col, s.c_str());
        last_right = lx + tw;
    }
}

}  // namespace svkt::viewer
