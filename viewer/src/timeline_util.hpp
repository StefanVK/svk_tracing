// SVKT viewer: small colour / naming / widget helpers shared by the timeline and the panels.
#pragma once

#include <imgui.h>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

namespace svkt::viewer {

// A draggable divider (vertical: between side-by-side panels, resizing the width *size of the one before it;
// horizontal: between stacked panels). invert: dragging towards the panel grows it (a panel after the divider).
inline void splitter(const char* id, bool vertical, float thickness, float length, float* size, float min_v,
                     float max_v, bool invert) {
    ImGui::InvisibleButton(id, vertical ? ImVec2(thickness, length) : ImVec2(length, thickness));
    const bool active = ImGui::IsItemActive();
    if (active) {
        const float d = vertical ? ImGui::GetIO().MouseDelta.x : ImGui::GetIO().MouseDelta.y;
        *size += invert ? -d : d;
    }
    *size = std::clamp(*size, min_v, std::max(min_v, max_v));
    if (active || ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(vertical ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(a, b, IM_COL32(90, 130, 200, active ? 200 : 120));
    }
}

// A thin line along the middle of the last item (a splitter), so that the divider shows where it can be dragged
// while the mouse is elsewhere.
inline void splitter_line(bool vertical) {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const ImU32 col = ImGui::GetColorU32(ImGuiCol_Separator);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (vertical) {
        const float x = std::floor((lo.x + hi.x) * 0.5f) + 0.5f;
        dl->AddLine(ImVec2(x, lo.y), ImVec2(x, hi.y), col);
    } else {
        const float y = std::floor((lo.y + hi.y) * 0.5f) + 0.5f;
        dl->AddLine(ImVec2(lo.x, y), ImVec2(hi.x, y), col);
    }
}

// What a track is, for the small pictogram in front of thread names and fiber groups.
enum class TrackIcon : uint8_t { Thread, Fiber, Custom };

inline TrackIcon track_icon_of(const reader::Track& t) {
    return t.is_fiber() ? TrackIcon::Fiber : t.kind == proto::TrackKind::Thread ? TrackIcon::Thread : TrackIcon::Custom;
}

// Width a track icon takes in a row of text (the icon and the gap to the text after it).
inline float track_icon_advance() { return std::round(ImGui::GetFontSize() * 1.15f); }

// The pictogram of a track kind, in a box of one font size at (x, y) = top left of the text line it belongs to:
//   thread: a wavy strand (one unbroken run);
//   fiber:  a stepped line, one pulse of a square wave (a fiber runs in slices: suspended and resumed);
//   custom: a small outlined square (a track the program defines itself).
inline void draw_track_icon(ImDrawList* dl, float x, float y, TrackIcon kind, ImU32 col) {
    const float fs = ImGui::GetFontSize();
    const float w = std::round(fs * 0.85f);
    const float cy = std::floor(y + fs * 0.5f) + 0.5f;
    const float thick = std::max(1.0f, std::round(fs / 9.0f));
    switch (kind) {
        case TrackIcon::Thread: {
            // One and a half periods of a sine wave.
            const float amp = fs * 0.2f;
            constexpr int kSteps = 18;
            ImVec2 pts[kSteps + 1];
            for (int i = 0; i <= kSteps; ++i) {
                const float u = float(i) / float(kSteps);
                pts[i] = ImVec2(x + u * w, cy - amp * std::sin(u * 3.0f * 3.14159265f));
            }
            dl->AddPolyline(pts, kSteps + 1, col, ImDrawFlags_None, thick);
            break;
        }
        case TrackIcon::Fiber: {
            // One pulse of a square wave: low, high, low (on whole pixels: the lines are axis-parallel).
            const float dy = std::max(2.0f, std::round(fs * 0.2f));
            const float xa = std::floor(x) + 0.5f, xb = xa + std::round(w * 0.3f), xc = xa + std::round(w * 0.7f);
            const float xd = xa + w - 1.0f, lo = cy + dy, hi = cy - dy;
            const ImVec2 pts[] = {ImVec2(xa, lo), ImVec2(xb, lo), ImVec2(xb, hi),
                                  ImVec2(xc, hi), ImVec2(xc, lo), ImVec2(xd, lo)};
            dl->AddPolyline(pts, 6, col, ImDrawFlags_None, thick);
            break;
        }
        case TrackIcon::Custom: {
            const float h = std::round(fs * 0.5f);
            const float x0 = std::round(x + (w - h) * 0.5f) + 0.5f, y0 = std::round(cy - h * 0.5f) + 0.5f;
            dl->AddRect(ImVec2(x0, y0), ImVec2(x0 + h, y0 + h), col, 0.0f, ImDrawFlags_None, thick);
            break;
        }
    }
}

// ---- whole text of a cut-off item ---------------------------------------------------------------------------------

// Whether the last item is cut off at its left or right edge by the clip rectangle it was drawn in (its window's, or
// its table column's): a text wider than its panel or column.
inline bool item_cut_off() {
    const ImDrawList* dl = ImGui::GetWindowDrawList();
    return ImGui::GetItemRectMax().x > dl->GetClipRectMax().x || ImGui::GetItemRectMin().x < dl->GetClipRectMin().x;
}

// Tooltip of the last item, after the usual delay: when the item is cut off, its whole text (wrapped) with `tip`, the
// item's own explanation, below it; otherwise `tip` alone, if given. Replaces a tooltip set earlier in the frame.
// Returns whether a tooltip is shown.
inline bool full_text_tooltip(std::string_view text, const char* tip = nullptr) {
    const bool cut = item_cut_off();
    if ((!cut && !tip) || !ImGui::BeginItemTooltip()) return false;
    if (cut) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 50);
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
        ImGui::PopTextWrapPos();
    }
    if (tip) ImGui::TextUnformatted(tip);
    ImGui::EndTooltip();
    return true;
}

// ImGui::Text / TextDisabled / TextColored with full_text_tooltip: for text that its panel or column may cut off.
void text_tip(const char* tip, const char* fmt, ...) IM_FMTARGS(2);
void text_disabled_tip(const char* tip, const char* fmt, ...) IM_FMTARGS(2);
void text_colored_tip(const ImVec4& col, const char* tip, const char* fmt, ...) IM_FMTARGS(3);

inline void text_tip_v(const ImVec4* col, const char* tip, const char* fmt, va_list args) {
    char stack[256];
    std::string heap;
    va_list again;
    va_copy(again, args);
    const int n = std::vsnprintf(stack, sizeof(stack), fmt, args);
    const size_t len = n > 0 ? size_t(n) : 0;
    const char* s = stack;
    if (len >= sizeof(stack)) {  // did not fit: format again into a buffer of the right size
        heap.resize(len + 1);
        std::vsnprintf(heap.data(), heap.size(), fmt, again);
        s = heap.data();
    }
    va_end(again);
    if (col) ImGui::PushStyleColor(ImGuiCol_Text, *col);
    ImGui::TextUnformatted(s, s + len);
    if (col) ImGui::PopStyleColor();
    full_text_tooltip(std::string_view(s, len), tip);
}

inline void text_tip(const char* tip, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    text_tip_v(nullptr, tip, fmt, args);
    va_end(args);
}

inline void text_disabled_tip(const char* tip, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    text_tip_v(&ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), tip, fmt, args);
    va_end(args);
}

inline void text_colored_tip(const ImVec4& col, const char* tip, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    text_tip_v(&col, tip, fmt, args);
    va_end(args);
}

// A qualified name that fits max_w: leading scopes are dropped first ("..GatewayClient::fetchJson"), the end of a
// function name being the part that tells fibers apart.
inline std::string elide_scopes(std::string_view name, float max_w) {
    std::string out(name);
    for (int k = 0; k < 16 && ImGui::CalcTextSize(out.c_str()).x > max_w; ++k) {
        const size_t sep = name.find("::");
        if (sep == std::string_view::npos || sep + 2 >= name.size()) break;
        name.remove_prefix(sep + 2);
        out = ".." + std::string(name);
    }
    return out;
}

// ---- overflow-safe time arithmetic -------------------------------------------------------------------------------
// Timeline values may span the whole int64 range (corrupt or hostile timestamps saturate to kTimeMin / kTimeMax), so
// spans, midpoints and pixel <-> ns conversions must never overflow (signed overflow is UB).

// llround that saturates instead of overflowing (NaN -> 0).
inline int64_t sat_llround(double v) {
    if (!(v == v)) return 0;
    if (v >= 9223372036854775807.0) return INT64_MAX;  // 2^63 as a double
    if (v <= -9223372036854775807.0) return INT64_MIN;
    return std::llround(v);
}

// floor((a + b) / 2) without overflow.
inline int64_t mid_point(int64_t a, int64_t b) { return (a & b) + ((a ^ b) >> 1); }

// b - a as a double: exact (to double precision) for any int64 inputs. Differences of large absolute times in double
// would lose up to 1 us (1e18 has a ulp of 128 ns); the int64 difference overflows for spans above INT64_MAX.
inline double span_ns(int64_t a, int64_t b) {
    const int64_t d = reader::sat_sub(b, a);
    if (d != INT64_MAX && d != INT64_MIN) return double(d);
    return double(b) - double(a);
}

// base + off (ns, rounded), saturated: exact when the offset fits in int64, otherwise (a view wider than INT64_MAX ns)
// computed in double.
inline int64_t add_ns(int64_t base, double off) {
    if (std::fabs(off) < 9.2e18) return reader::sat_add(base, sat_llround(off));
    return sat_llround(double(base) + off);
}

// a * b, saturated.
inline int64_t sat_mul(int64_t a, int64_t b) {
    const double p = double(a) * double(b);
    if (p >= 9.2e18) return INT64_MAX;
    if (p <= -9.2e18) return INT64_MIN;
    return a * b;
}

// Byte length of the longest prefix of s with at most max_chars UTF-8 characters (never splits a character).
inline size_t utf8_prefix_bytes(std::string_view s, size_t max_chars) {
    size_t chars = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) continue;  // continuation byte
        if (chars == max_chars) return i;
        ++chars;
    }
    return s.size();
}

// Hash of a name for colouring, bounded in cost: names can be 64 KiB long and are hashed per drawn item per frame.
inline size_t name_hash(std::string_view s) {
    constexpr size_t kMaxHashed = 256;
    const size_t h = std::hash<std::string_view>()(s.substr(0, kMaxHashed));
    return s.size() > kMaxHashed ? h ^ (s.size() * 0x9E3779B97F4A7C15ull) : h;
}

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
