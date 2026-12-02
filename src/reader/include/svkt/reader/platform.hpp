// SVKT reader: small platform helpers shared by the reader library, CLI and viewer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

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
// SVKT's per-user configuration directory (UTF-8, no trailing separator; it need not exist): %APPDATA%\svkt
// (Windows), $XDG_CONFIG_HOME/svkt when that is an absolute path, else ~/.config/svkt (Linux). "" when the
// environment names none. Reads the environment at each call. The viewer keeps viewer.ini there; the default key
// file of the CLI and the viewer is id_ed25519 in it.
std::string config_directory();
// An environment variable's value as UTF-8 (Windows: read wide, so a value outside the ANSI code page arrives
// intact); "" when it is not set.
std::string environment_utf8(const char* name);

// The program's command-line arguments as UTF-8 (what open_file_utf8 and the rest of the library expect). On
// Windows the narrow argv of main() is in the ANSI code page, so non-ASCII paths would not open: the arguments are
// re-read from the wide command line. Elsewhere argv is returned as is.
std::vector<std::string> utf8_args(int argc, char** argv);

// Initialise sockets (WSAStartup on Windows, SIGPIPE ignore on Linux). Idempotent and thread-safe.
bool net_init();

}  // namespace svkt::reader
