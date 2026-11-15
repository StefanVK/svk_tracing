// SVKT reader: small platform helpers shared by the reader library, CLI and viewer.
#pragma once

#include <cstdint>
#include <string>

namespace svkt::reader {

// The consumer's monotonic clock, exactly as producers define it (PROTOCOL 2.1):
// Windows: QPC with the exact integer formula; Linux: CLOCK_MONOTONIC.
uint64_t monotonic_ns();
// Wall clock, ns since the Unix epoch.
uint64_t realtime_ns();
// The consumer's clock domain id (PROTOCOL 2.3): Linux boot_id; Windows "MachineGuid-<boot time seconds>".
// Empty if unknown. Computed once and cached.
const std::string& local_clock_domain_id();
// (realtime_ns - monotonic_ns) of this process, measured with a tightly bracketed read (cached at first call,
// refreshed on each call).
int64_t local_realtime_offset_ns();

uint32_t current_pid();
// True if a process with this pid exists on the local machine (permission errors count as alive).
bool process_alive(uint32_t pid);
// Temporary directory: %TEMP% on Windows, /tmp on Linux (TMPDIR is deliberately ignored to match PROTOCOL 7.2).
std::string temp_directory();
std::string local_host_name();

// Initialise sockets (WSAStartup on Windows, SIGPIPE ignore on Linux). Idempotent and thread-safe.
bool net_init();

}  // namespace svkt::reader
