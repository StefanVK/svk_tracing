// SVKT viewer: text formatting and small numeric helpers (pure functions, unit tested).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace svkt::viewer {

// "12.3 ms", "4.56 µs", "789 ns", "1.234 s", "2 h 03 min". Picks the unit from the magnitude.
std::string format_duration(int64_t ns);
// Duration with a fixed number of significant digits (default 4), e.g. for tooltips.
std::string format_duration_precise(int64_t ns);
// Time position relative to an origin for axis labels: the precision is chosen so that labels `step_ns` apart
// differ. Seconds-based ("12.345 678 s") with digit groups of three after the decimal point; negative values allowed.
std::string format_axis_time(int64_t rel_ns, int64_t step_ns);
// Absolute-ish time display used in tables (relative to the origin, microsecond precision): "12.345678 s".
std::string format_timestamp(int64_t rel_ns);
// "1.23M", "456k", "789".
std::string format_count(uint64_t n);
// "12.3 MiB".
std::string format_bytes(uint64_t bytes);
// Wall clock "2026-11-14 10:12:33.123" (UTC) from Unix-epoch ns.
std::string format_wallclock_utc(int64_t realtime_ns);

// Axis tick step (1, 2 or 5 x 10^k ns) so that ticks are at least `min_px` pixels apart.
int64_t nice_time_step(double ns_per_px, double min_px);
// Wall-clock axis: steps that fall on clock boundaries (1/2/5 x 10^k below a second, then 1 2 5 10 15 30 s,
// 1 2 5 10 15 30 min, 1 2 3 6 12 h, 1 2 5 10 ... days) at least `min_px` pixels apart, and the minor step for one.
int64_t nice_wall_step(double ns_per_px, double min_px);
int64_t wall_minor_step(int64_t step_ns);
// Wall-clock axis label of a tick at `local_ns` (ns since 1970-01-01 in the displayed time zone, i.e. the zone
// offset already added): a date at midnight and for day steps, "14:05" for minute steps, "14:05:30" for second
// steps; below a second, "14:05:31" on whole seconds and only the fraction (".250", ".482 315") elsewhere.
std::string format_wall_tick(int64_t local_ns, int64_t step_ns);
// Same for value axes (doubles): 1, 2, 5 x 10^k.
double nice_value_step(double range, int target_ticks);
// Compact number for counter values: "1.25k", "3.5", "-0.002", "1.2e+09".
std::string format_value(double v);

// Case-insensitive ASCII substring test (empty needle matches everything).
bool icontains(std::string_view haystack, std::string_view needle_lower);
std::string to_lower_ascii(std::string_view s);

// Parses a duration typed by the user: "12.5ms", "-3 us", "100", "1.5 s", "250ns" (default unit: `default_unit_ns`).
// Returns false on syntax error.
bool parse_duration(std::string_view text, int64_t& out_ns, double default_unit_ns = 1e6);

// Interval packing used for fiber rows: intervals (any order) are assigned to rows so that intervals in one row do
// not overlap (greedy interval colouring by begin time; optimal = maximum overlap). At most max_rows rows are used;
// once they are exhausted an interval is put into the row that frees up first (overlapping it; reported through
// *overcommitted). Returns the row of each input interval (same order as the input).
struct Interval {
    int64_t begin = 0, end = 0;
};
std::vector<uint32_t> pack_intervals(const std::vector<Interval>& in, uint32_t max_rows, uint32_t* rows_used,
                                     bool* overcommitted = nullptr);

// Short name of a fiber for labels: for a C++ function signature (__PRETTY_FUNCTION__ / __FUNCSIG__ style, also when
// cut off) the qualified function name without return type, calling convention and parameters
// ("async::Task<bool> Net::Gateway::fetchJson(std::string)" -> "Net::Gateway::fetchJson"); any other
// name unchanged ("conn 17"). Same function as the client uses to name TracedPromise coroutines
// (svkt::short_function_name).
std::string fiber_short_name(std::string_view name);
// Grouping key of a fiber: its short name with numeric ids replaced by '#' ("conn 17" / "conn 0x1f" -> "conn #"), so
// that fibers running the same coroutine function or doing the same kind of work share a group. The line in the
// client's name of a lambda coroutine ("fn::<lambda:31>") stays: each lambda of a function is a group.
std::string fiber_group_key(std::string_view name);

}  // namespace svkt::viewer
