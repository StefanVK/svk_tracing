// SVKT reader: wall-clock (date and time of day) formatting for consumers (viewer, CLI).
//
// Wall-clock times come from the producers' ClockSync samples (Stream::wall_clock_ns): they are what the producer
// machine's clock said, so they are as accurate as that clock (NTP-synchronised: milliseconds; unsynchronised: can
// be off by minutes). Event-to-event precision stays that of the monotonic timeline.
#pragma once

#include <cstdint>
#include <string>

namespace svkt::reader {

// Offset of the consumer's local time zone from UTC at the given instant, in seconds (east positive; includes
// daylight saving time in effect then). 0 if the platform cannot tell.
int32_t local_utc_offset_s(int64_t unix_ns);

// Which parts format_wall_clock writes.
enum WallClockFields : unsigned {
    kWallDate = 1,  // "2026-11-17"
    kWallTime = 2,  // "14:03:21" plus `frac_digits` decimals ("14:03:21.482"; groups of three beyond six digits)
    kWallZone = 4,  // " +01:00", or " UTC" for offset 0
    kWallAll = kWallDate | kWallTime | kWallZone,
};

// Formats unix_ns shifted by utc_offset_s (pass 0 for UTC). frac_digits: 0..9 decimals of the second; the value is
// truncated, not rounded (a timestamp never shows a later second than it is in).
std::string format_wall_clock(int64_t unix_ns, int32_t utc_offset_s, int frac_digits, unsigned fields = kWallAll);

// Decimals of the second needed so that times `step_ns` apart differ (0 for steps of a second or more, 9 for 1 ns).
int time_decimals_for_step(int64_t step_ns);

}  // namespace svkt::reader
