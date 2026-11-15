// SVKT viewer: small colour / naming helpers shared by the timeline and the panels.
#pragma once

#include <imgui.h>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace svkt::viewer {

// HSV (h in [0, 360), s, v in [0, 1]) -> 0xRRGGBB.
inline uint32_t hsv_rgb(double h, double s, double v) {
    const double c = v * s, hp = std::fmod(h, 360.0) / 60.0;
    const double x = c * (1 - std::fabs(std::fmod(hp, 2.0) - 1));
    double r = 0, g = 0, b = 0;
    if (hp < 1) r = c, g = x;
    else if (hp < 2) r = x, g = c;
    else if (hp < 3) g = c, b = x;
    else if (hp < 4) g = x, b = c;
    else if (hp < 5) r = x, b = c;
    else r = c, b = x;
    const double m = v - c;
    auto to8 = [](double f) { return static_cast<uint32_t>(std::clamp(f, 0.0, 1.0) * 255.0 + 0.5); };
    return (to8(r + m) << 16) | (to8(g + m) << 8) | to8(b + m);
}

// Stable colour from a hash.
inline uint32_t hash_color(uint64_t h, double s = 0.6, double v = 0.9) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return hsv_rgb(double(h % 360), s, v);
}

inline ImU32 col32(uint32_t rgb, int alpha = 255) {
    return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, alpha);
}

inline uint32_t scale_rgb(uint32_t rgb, float f) {
    auto c = [&](int sh) { return static_cast<uint32_t>(std::clamp(float((rgb >> sh) & 255) * f, 0.0f, 255.0f)); };
    return (c(16) << 16) | (c(8) << 8) | c(0);
}

inline uint32_t mix_rgb(uint32_t a, uint32_t b, float t) {
    auto c = [&](int sh) {
        const float x = float((a >> sh) & 255), y = float((b >> sh) & 255);
        return static_cast<uint32_t>(std::clamp(x + (y - x) * t, 0.0f, 255.0f));
    };
    return (c(16) << 16) | (c(8) << 8) | c(0);
}

inline float luminance(uint32_t rgb) {
    return (0.299f * float((rgb >> 16) & 255) + 0.587f * float((rgb >> 8) & 255) + 0.114f * float(rgb & 255)) / 255.0f;
}

inline const char* level_name(uint8_t l) {
    static const char* names[] = {"Detail", "Normal", "Important", "Critical"};
    return l < 4 ? names[l] : "?";
}

inline uint32_t level_color(uint8_t l) {
    static const uint32_t c[] = {0x9e9e9e, 0x64b5f6, 0xffb74d, 0xef5350};
    return l < 4 ? c[l] : 0xffffff;
}

// Name of an instant (runtime name, else its source location's name).
inline std::string_view instant_name(const reader::TraceModel& m, const reader::Instant& i) {
    if (i.name) return m.str(i.name);
    return m.str(m.loc(i.loc).name);
}

}  // namespace svkt::viewer
