#include <svkt/reader/wall_clock.hpp>

#include <cstdio>
#include <ctime>

namespace svkt::reader {

int32_t local_utc_offset_s(int64_t unix_ns) {
    const int64_t secs = unix_ns / 1000000000ll;
    if (secs < 0 || secs > 253402300799ll) return 0;  // 1970 .. 9999: what the C runtimes accept everywhere
    const std::time_t t = static_cast<std::time_t>(secs);
    std::tm lt{};
#ifdef _WIN32
    if (localtime_s(&lt, &t) != 0) return 0;
    const std::time_t as_utc = _mkgmtime(&lt);  // the local broken-down time read as if it were UTC
    if (as_utc == static_cast<std::time_t>(-1)) return 0;
    return static_cast<int32_t>(as_utc - t);
#else
    if (!localtime_r(&t, &lt)) return 0;
    return static_cast<int32_t>(lt.tm_gmtoff);
#endif
}

int time_decimals_for_step(int64_t step_ns) {
    if (step_ns < 1) step_ns = 1;
    int digits = 9;
    for (int64_t p = 1; p <= step_ns / 10 && digits > 0; p *= 10) --digits;
    return digits;
}

std::string format_wall_clock(int64_t unix_ns, int32_t utc_offset_s, int frac_digits, unsigned fields) {
    if (frac_digits < 0) frac_digits = 0;
    if (frac_digits > 9) frac_digits = 9;
    // Floor division so that times before 1970 (nonsense clocks, hostile files) still format consistently.
    const int64_t off = int64_t(utc_offset_s);
    int64_t secs = unix_ns / 1000000000ll;
    int64_t frac = unix_ns % 1000000000ll;
    if (frac < 0) {
        frac += 1000000000ll;
        --secs;
    }
    secs += off;
    int64_t days = secs / 86400;
    int64_t rem = secs % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    // Civil date from days since 1970-01-01 (H. Hinnant's days-from-civil inverse).
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;

    std::string out;
    char buf[64];
    if (fields & kWallDate) {
        std::snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld", static_cast<long long>(y), static_cast<long long>(m),
                      static_cast<long long>(d));
        out += buf;
    }
    if (fields & kWallTime) {
        if (!out.empty()) out += ' ';
        std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld", static_cast<long long>(rem / 3600),
                      static_cast<long long>((rem / 60) % 60), static_cast<long long>(rem % 60));
        out += buf;
        if (frac_digits > 0) {
            for (int i = frac_digits; i < 9; ++i) frac /= 10;
            std::snprintf(buf, sizeof(buf), "%0*lld", frac_digits, static_cast<long long>(frac));
            out += '.';
            // Digit groups only for long fractions, like the viewer's relative axis labels.
            for (int i = 0; i < frac_digits; ++i) {
                if (frac_digits > 6 && i > 0 && i % 3 == 0) out += ' ';
                out += buf[i];
            }
        }
    }
    if (fields & kWallZone) {
        if (!out.empty()) out += ' ';
        if (off == 0) {
            out += "UTC";
        } else {
            const int64_t a = off < 0 ? -off : off;
            std::snprintf(buf, sizeof(buf), "%c%02lld:%02lld", off < 0 ? '-' : '+', static_cast<long long>(a / 3600),
                          static_cast<long long>((a / 60) % 60));
            out += buf;
        }
    }
    return out;
}

}  // namespace svkt::reader
