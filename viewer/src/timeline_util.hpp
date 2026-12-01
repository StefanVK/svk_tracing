// SVKT viewer: small colour / naming / widget helpers shared by the timeline and the panels.
#pragma once

#include "severity.hpp"

#include <imgui.h>
#include <svkt/reader/model.hpp>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cfloat>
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
enum class TrackIcon : uint8_t { Thread, Fiber, Async, Custom };

inline TrackIcon track_icon_of(const reader::Track& t) {
    return t.is_async()                         ? TrackIcon::Async
           : t.is_fiber()                       ? TrackIcon::Fiber
           : t.kind == proto::TrackKind::Thread ? TrackIcon::Thread
                                                : TrackIcon::Custom;
}

// Colors of fiber and async names and icons (label column, Threads and fibers list).
inline constexpr ImU32 kFiberNameCol = IM_COL32(170, 200, 240, 255);
inline constexpr ImU32 kAsyncNameCol = IM_COL32(235, 190, 120, 255);

// Width a track icon takes in a row of text (the icon and the gap to the text after it).
inline float track_icon_advance() { return std::round(ImGui::GetFontSize() * 1.15f); }

// The pictogram of a track kind, at (x, y) = top left of the text line it belongs to: a small rounded chip, filled in
// `col` with the kind's letter cut out in a dark color ("T" thread, "F" fiber or fiber group, "A" async track or group:
// one operation such as a command each); a custom track gets the chip's outline without a letter. Letters rather than
// pictures: nothing to learn (pictures tried before: a wave for a thread, a square pulse for a fiber, which had to be
// decoded each time).
inline void draw_track_icon(ImDrawList* dl, float x, float y, TrackIcon kind, ImU32 col) {
    const float fs = ImGui::GetFontSize();
    const float s = std::round(fs * 0.8f);
    const float bx = std::floor(x) + 0.5f, by = std::round(y + (fs - s) * 0.5f) + 0.5f;
    const float rounding = fs * 0.15f;
    if (kind == TrackIcon::Custom) {
        dl->AddRect(ImVec2(bx, by), ImVec2(bx + s, by + s), col, rounding, ImDrawFlags_None, 1.0f);
        return;
    }
    dl->AddRectFilled(ImVec2(bx - 0.5f, by - 0.5f), ImVec2(bx + s, by + s), col, rounding);
    const char* letter = kind == TrackIcon::Fiber ? "F" : kind == TrackIcon::Async ? "A" : "T";
    const float ts = fs * 0.68f;
    ImFont* font = ImGui::GetFont();
    const ImVec2 tsz = font->CalcTextSizeA(ts, FLT_MAX, 0.0f, letter);
    const ImVec2 tp(std::round(bx + (s - tsz.x) * 0.5f), std::round(by + (s - tsz.y) * 0.5f));
    // The letter takes the chip's alpha (a dimmed row dims both).
    const ImU32 ink = IM_COL32(30, 30, 35, 0) | (col & IM_COL32_A_MASK);
    dl->AddText(font, ts, tp, ink, letter);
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

// The part of s before its first control character (C0, DEL or a UTF-8 encoded C1 control U+0080..U+009F, as the
// CLI's output treats them): names come from producers and files, and a newline in one would draw the rest of it as
// further lines over the rows below (ImGui breaks lines at '\n'). For text drawn into a single line of the timeline;
// tooltips and panels keep the whole text. (A byte below 0x20 or 0x7F is never part of a UTF-8 multi-byte character,
// and a C1 control starts at its lead byte 0xC2, so the prefix stays valid UTF-8.)
inline std::string_view one_line(std::string_view s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F) return s.substr(0, i);
        if (c == 0xC2 && i + 1 < s.size()) {
            const unsigned char d = static_cast<unsigned char>(s[i + 1]);
            if (d >= 0x80 && d <= 0x9F) return s.substr(0, i);
        }
    }
    return s;
}

// A qualified name that fits max_w: leading scopes are dropped first ("..GatewayClient::fetchJson"), the end of a
// function name being the part that tells fibers apart.
inline std::string elide_scopes(std::string_view name, float max_w) {
    name = one_line(name);  // (one line of the label column)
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

// A warning / error colour (severity_rgb) for ImGui text.
inline ImVec4 severity_col4(proto::Severity s) {
    const uint32_t rgb = severity_rgb(s);
    return ImVec4(float((rgb >> 16) & 255) / 255.0f, float((rgb >> 8) & 255) / 255.0f, float(rgb & 255) / 255.0f, 1);
}

// "3 errors, 12 warnings" (the parts that are not 0; empty when both are).
inline std::string problem_counts_text(uint64_t warnings, uint64_t errors) {
    std::string out;
    auto part = [&](uint64_t n, const char* one, const char* many) {
        if (!n) return;
        if (!out.empty()) out += ", ";
        out += std::to_string(n) + (n == 1 ? one : many);
    };
    part(errors, " error", " errors");
    part(warnings, " warning", " warnings");
    return out;
}

// Name of an instant (runtime name, else its source location's name).
inline std::string_view instant_name(const reader::TraceModel& m, const reader::Instant& i) {
    if (i.name) return m.str(i.name);
    return m.str(m.loc(i.loc).name);
}

}  // namespace svkt::viewer
