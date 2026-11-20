#include "format.hpp"

#include <svkt/reader/wall_clock.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <queue>
#include <string_view>

namespace svkt::viewer {

namespace {

const char* kMicro = "\xC2\xB5s";  // "µs" in UTF-8

std::string fmt(const char* f, double v, const char* unit) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), f, v);
    std::string s(buf);
    s += ' ';
    s += unit;
    return s;
}

// Three significant digits.
std::string sig3(double v, const char* unit) {
    double a = std::fabs(v);
    if (a < 10) return fmt("%.2f", v, unit);
    if (a < 100) return fmt("%.1f", v, unit);
    return fmt("%.0f", v, unit);
}

uint64_t uabs(int64_t v) { return v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v); }

}  // namespace

std::string format_duration(int64_t ns) {
    const uint64_t a = uabs(ns);
    const double v = double(ns);
    char buf[64];
    if (a < 1000) {
        std::snprintf(buf, sizeof(buf), "%lld ns", static_cast<long long>(ns));
        return buf;
    }
    // Round first so that 999.96 us is shown as "1.00 ms" rather than "1000 us".
    if (a < 999500) return sig3(v / 1e3, kMicro);
    if (a < 999500000) return sig3(v / 1e6, "ms");
    if (a < 60000000000ull) return sig3(v / 1e9, "s");
    const char* sign = ns < 0 ? "-" : "";
    if (a < 3600000000000ull) {
        uint64_t s = a / 1000000000ull;
        std::snprintf(buf, sizeof(buf), "%s%llu min %02llu s", sign, static_cast<unsigned long long>(s / 60),
                      static_cast<unsigned long long>(s % 60));
        return buf;
    }
    uint64_t m = a / 60000000000ull;
    std::snprintf(buf, sizeof(buf), "%s%llu h %02llu min", sign, static_cast<unsigned long long>(m / 60),
                  static_cast<unsigned long long>(m % 60));
    return buf;
}

std::string format_duration_precise(int64_t ns) {
    const uint64_t a = uabs(ns);
    const double v = double(ns);
    char buf[64];
    if (a < 1000) {
        std::snprintf(buf, sizeof(buf), "%lld ns", static_cast<long long>(ns));
        return buf;
    }
    if (a < 1000000) return fmt("%.3f", v / 1e3, kMicro);
    if (a < 1000000000) return fmt("%.3f", v / 1e6, "ms");
    if (a < 600000000000ull) return fmt("%.6f", v / 1e9, "s");
    return format_duration(ns);
}

std::string format_axis_time(int64_t rel_ns, int64_t step_ns) {
    if (step_ns < 1) step_ns = 1;
    int digits = 9;
    for (int64_t p = 1; p <= step_ns / 10 && digits > 0; p *= 10) --digits;
    // digits = decimals of seconds needed so that consecutive ticks differ.
    const uint64_t a = uabs(rel_ns);
    const uint64_t sec = a / 1000000000ull;
    uint64_t frac = a % 1000000000ull;
    std::string out;
    if (rel_ns < 0) out += '-';
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(sec));
    out += buf;
    if (digits > 0) {
        for (int i = digits; i < 9; ++i) frac /= 10;
        char fb[16];
        std::snprintf(fb, sizeof(fb), "%0*llu", digits, static_cast<unsigned long long>(frac));
        out += '.';
        // Digit groups only for long fractions ("12.345 678 901 s"); short ones stay compact ("0.2065 s").
        for (int i = 0; i < digits; ++i) {
            if (digits > 6 && i > 0 && i % 3 == 0) out += ' ';
            out += fb[i];
        }
    }
    out += " s";
    return out;
}

std::string format_timestamp(int64_t rel_ns) {
    const uint64_t a = uabs(rel_ns);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s%llu.%06llu s", rel_ns < 0 ? "-" : "",
                  static_cast<unsigned long long>(a / 1000000000ull),
                  static_cast<unsigned long long>((a % 1000000000ull) / 1000ull));
    return buf;
}

std::string format_count(uint64_t n) {
    char buf[32];
    if (n < 1000) std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(n));
    else if (n < 100000) std::snprintf(buf, sizeof(buf), "%.1fk", double(n) / 1e3);
    else if (n < 999500) std::snprintf(buf, sizeof(buf), "%.0fk", double(n) / 1e3);
    else if (n < 99950000) std::snprintf(buf, sizeof(buf), "%.2fM", double(n) / 1e6);
    else if (n < 999500000) std::snprintf(buf, sizeof(buf), "%.0fM", double(n) / 1e6);
    else std::snprintf(buf, sizeof(buf), "%.2fG", double(n) / 1e9);
    return buf;
}

std::string format_bytes(uint64_t b) {
    char buf[32];
    if (b < 1024) std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
    else if (b < (1ull << 20)) std::snprintf(buf, sizeof(buf), "%.1f KiB", double(b) / 1024.0);
    else if (b < (1ull << 30)) std::snprintf(buf, sizeof(buf), "%.1f MiB", double(b) / 1048576.0);
    else std::snprintf(buf, sizeof(buf), "%.2f GiB", double(b) / 1073741824.0);
    return buf;
}

std::string format_wallclock_utc(int64_t realtime_ns) { return reader::format_wall_clock(realtime_ns, 0, 3); }

int64_t nice_time_step(double ns_per_px, double min_px) {
    const double target = std::max(1.0, ns_per_px * min_px);
    int64_t p = 1;
    for (int k = 0; k < 18; ++k) {
        for (int64_t m : {1, 2, 5})
            if (double(m * p) >= target) return m * p;
        p *= 10;
    }
    return p;
}

namespace {
constexpr int64_t kSec = 1000000000ll, kMin = 60 * kSec, kHour = 60 * kMin, kDay = 24 * kHour;
}  // namespace

int64_t nice_wall_step(double ns_per_px, double min_px) {
    const double target = std::max(1.0, ns_per_px * min_px);
    if (target <= 5e8) return nice_time_step(ns_per_px, min_px);
    static const int64_t kSteps[] = {kSec,  2 * kSec,  5 * kSec,  10 * kSec, 15 * kSec, 30 * kSec,
                                     kMin,  2 * kMin,  5 * kMin,  10 * kMin, 15 * kMin, 30 * kMin,
                                     kHour, 2 * kHour, 3 * kHour, 6 * kHour, 12 * kHour};
    for (int64_t s : kSteps)
        if (double(s) >= target) return s;
    // Days: 1, 2, 5 x 10^k, up to the largest that fits int64 (10^5 days = 8.64e18 ns; 2 x 10^5 days would overflow).
    // Beyond that (the deepest zoom-out) the step stays there: the tick loop draws the few ticks that exist.
    int64_t step = kDay;
    for (int64_t p = 1; p <= 100000; p *= 10) {
        for (int64_t m : {1, 2, 5}) {
            if (double(m) * double(p) * double(kDay) > 9.2e18) return step;
            step = m * p * kDay;
            if (double(step) >= target) return step;
        }
    }
    return step;
}

int64_t wall_minor_step(int64_t step) {
    auto decimal_minor = [](int64_t unit, int64_t n) {  // n units, n = 1/2/5 x 10^k
        int64_t mantissa = n;
        while (mantissa >= 10) mantissa /= 10;
        return mantissa == 2 ? n * unit / 4 : n * unit / 5;
    };
    if (step < kSec) return decimal_minor(1, step);
    if (step >= kDay) return step == kDay ? 6 * kHour : decimal_minor(kDay, step / kDay);
    switch (step / kSec) {
        case 1: return kSec / 5;
        case 2: return kSec / 2;
        case 5: return kSec;
        case 10: return 2 * kSec;
        case 15: return 5 * kSec;
        case 30: return 10 * kSec;
        case 60: return 10 * kSec;
        case 120: return 30 * kSec;
        case 300: return kMin;
        case 600: return 2 * kMin;
        case 900: return 5 * kMin;
        case 1800: return 10 * kMin;
        case 3600: return 10 * kMin;
        case 7200: return 30 * kMin;
        case 10800: return kHour;
        case 21600: return kHour;
        case 43200: return 2 * kHour;
        default: return step / 5;
    }
}

std::string format_wall_tick(int64_t local_ns, int64_t step) {
    const int64_t in_day = ((local_ns % kDay) + kDay) % kDay;
    if (step >= kDay || (in_day == 0 && step >= kSec))
        return reader::format_wall_clock(local_ns, 0, 0, reader::kWallDate);
    if (step >= kMin) return reader::format_wall_clock(local_ns, 0, 0, reader::kWallTime).substr(0, 5);
    if (step >= kSec || in_day % kSec == 0) return reader::format_wall_clock(local_ns, 0, 0, reader::kWallTime);
    const std::string t =
        reader::format_wall_clock(local_ns, 0, reader::time_decimals_for_step(step), reader::kWallTime);
    return t.substr(t.find('.'));
}

double nice_value_step(double range, int target_ticks) {
    if (!(range > 0) || target_ticks < 1 || !std::isfinite(range)) return 1.0;
    const double raw = range / target_ticks;
    const double mag = std::pow(10.0, std::floor(std::log10(raw)));
    const double norm = raw / mag;
    const double m = norm < 1.5 ? 1 : norm < 3.5 ? 2 : norm < 7.5 ? 5 : 10;
    return m * mag;
}

std::string format_value(double v) {
    char buf[48];
    const double a = std::fabs(v);
    if (v == 0) return "0";
    if (!std::isfinite(v)) std::snprintf(buf, sizeof(buf), "%g", v);
    else if (a >= 1e9 || a < 1e-3) std::snprintf(buf, sizeof(buf), "%.3g", v);
    else if (a >= 1e6) std::snprintf(buf, sizeof(buf), "%.2fM", v / 1e6);
    else if (a >= 1e4) std::snprintf(buf, sizeof(buf), "%.1fk", v / 1e3);
    else if (a >= 100) std::snprintf(buf, sizeof(buf), "%.0f", v);
    else if (a >= 10) std::snprintf(buf, sizeof(buf), "%.1f", v);
    else if (a >= 1) std::snprintf(buf, sizeof(buf), "%.2f", v);
    else std::snprintf(buf, sizeof(buf), "%.3g", v);
    return buf;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool icontains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    const size_t last = hay.size() - needle.size();
    for (size_t i = 0; i <= last; ++i) {
        size_t k = 0;
        while (k < needle.size() &&
               static_cast<char>(std::tolower(static_cast<unsigned char>(hay[i + k]))) == needle[k])
            ++k;
        if (k == needle.size()) return true;
    }
    return false;
}

bool parse_duration(std::string_view text, int64_t& out_ns, double default_unit_ns) {
    std::string s(text);
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return false;
    s = s.substr(b);
    const char* start = s.c_str();
    char* end = nullptr;
    double v = std::strtod(start, &end);
    if (end == start || !std::isfinite(v)) return false;
    std::string unit(end);
    unit.erase(0, unit.find_first_not_of(" \t"));
    while (!unit.empty() && (unit.back() == ' ' || unit.back() == '\t')) unit.pop_back();
    double mul = default_unit_ns;
    if (unit.empty()) mul = default_unit_ns;
    else if (unit == "ns") mul = 1;
    else if (unit == "us" || unit == kMicro || unit == "\xCE\xBCs") mul = 1e3;
    else if (unit == "ms") mul = 1e6;
    else if (unit == "s") mul = 1e9;
    else if (unit == "min") mul = 60e9;
    else if (unit == "h") mul = 3600e9;
    else return false;
    const double ns = v * mul;
    if (!(std::fabs(ns) < 9.0e18)) return false;
    out_ns = static_cast<int64_t>(std::llround(ns));
    return true;
}

std::vector<uint32_t> pack_intervals(const std::vector<Interval>& in, uint32_t max_rows, uint32_t* rows_used,
                                     bool* overcommitted) {
    if (max_rows == 0) max_rows = 1;
    std::vector<uint32_t> order(in.size());
    for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return in[a].begin < in[b].begin; });
    // Min-heap of (row end, row): the row that frees up first is on top.
    using Item = std::pair<int64_t, uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> heap;
    std::vector<uint32_t> row(in.size(), 0);
    uint32_t rows = 0;
    bool over = false;
    for (uint32_t i : order) {
        const Interval& iv = in[i];
        const int64_t end = std::max(iv.begin, iv.end);
        uint32_t r;
        if (!heap.empty() && heap.top().first <= iv.begin) {
            r = heap.top().second;
            heap.pop();
            heap.emplace(end, r);
        } else if (rows < max_rows) {
            r = rows++;
            heap.emplace(end, r);
        } else {
            // Out of rows: share the row that frees up first (intervals overlap there).
            Item top = heap.top();
            heap.pop();
            r = top.second;
            heap.emplace(std::max(top.first, end), r);
            over = true;
        }
        row[i] = r;
    }
    if (rows_used) *rows_used = rows;
    if (overcommitted) *overcommitted = over;
    return row;
}

namespace {

bool ident_char(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_' || (u & 0x80);  // (UTF-8 continuation / lead bytes: part of a name)
}

bool is_operator_at(std::string_view s, size_t i) {
    return s.compare(i, 8, "operator") == 0 && (i == 0 || !ident_char(s[i - 1])) &&
           (i + 8 >= s.size() || !ident_char(s[i + 8]));
}

// Last token outside template brackets (the space in "operator ()" does not split).
size_t last_token_start(std::string_view s) {
    int angle = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '<') ++angle;
        else if (c == '>' && angle > 0) --angle;
        else if (c == ' ' && angle == 0 && !(i >= 8 && s.compare(i - 8, 8, "operator") == 0)) start = i + 1;
    }
    return start;
}

}  // namespace

std::string fiber_short_name(std::string_view s) {
    // The parameter list: the first '(' outside template brackets that directly follows a name ("f(", "f<T>(",
    // "operator()(", "operator<("). A plain name such as "conn (retry)" has none.
    int angle = 0;
    size_t paren = std::string_view::npos;
    for (size_t i = 0; i < s.size(); ++i) {
        if (is_operator_at(s, i)) {
            // operator<, operator(), operator-> ...: the symbol belongs to the name.
            i += 8;
            while (i < s.size() && s[i] == ' ') ++i;
            if (s.compare(i, 2, "()") == 0) i += 2;
            while (i < s.size() && std::string_view("<>=!+-*/%&|^~[],").find(s[i]) != std::string_view::npos) ++i;
            if (i < s.size() && s[i] == '(' && angle == 0) {
                paren = i;
                break;
            }
            --i;
            continue;
        }
        const char c = s[i];
        if (c == '<') ++angle;
        else if (c == '>' && angle > 0) --angle;
        else if (c == '(' && angle == 0) {
            if (i > 0 && (ident_char(s[i - 1]) || s[i - 1] == '>')) paren = i;
            break;
        }
    }
    std::string_view head = paren == std::string_view::npos ? s : s.substr(0, paren);
    const size_t start = last_token_start(head);
    std::string_view tok = head.substr(start);
    while (!tok.empty() && (tok.front() == '*' || tok.front() == '&')) tok.remove_prefix(1);
    if (paren == std::string_view::npos) {
        // Not a signature, unless one was cut off ("async::Task<bool> Media::PreviewRenderer::rende"): a return type
        // followed by a qualified name.
        if (start == 0 || tok.find("::") == std::string_view::npos) return std::string(s);
    }
    if (tok.empty()) return std::string(s);
    return std::string(tok);
}

std::string fiber_group_key(std::string_view name) {
    const std::string s = fiber_short_name(name);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const auto u = static_cast<unsigned char>(s[i]);
        if (std::isdigit(u) && (i == 0 || !ident_char(s[i - 1]))) {
            // A number that is a token of its own (decimal, or 0x hex): an id.
            size_t j = i;
            if (s[i] == '0' && i + 1 < s.size() && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
                j = i + 2;
                while (j < s.size() && std::isxdigit(static_cast<unsigned char>(s[j]))) ++j;
            } else {
                while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
            }
            if (j == s.size() || !ident_char(s[j])) {
                if (out.empty() || out.back() != '#') out += '#';
                i = j;
                continue;
            }
        }
        out += s[i++];
    }
    if (out.empty()) out = "(unnamed)";
    return out;
}

}  // namespace svkt::viewer
