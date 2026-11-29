// Streaming server internals (DESIGN 1.7, PROTOCOL 3/6/7). The public entry points are in
// server_hook.hpp (server_start / server_stop / server_status, called by init/shutdown/stats).
//
// Threads
//  * "svkt-server": listening socket, the consumer connections (one slot each, up to
//    Config::max_consumers), lingering rejected connections, one Streamer per slot (history + live
//    passes), periodic ClockSync / OpenZone sets / track maintenance, Ping/Pong, request handling
//    and discovery. Only this thread does socket I/O; all sockets are non-blocking and multiplexed
//    with poll()/WSAPoll().
//  * "svkt-save": executes SaveRequests (snapshot + file write can take seconds) so streaming
//    never stalls; one job in flight, results handed back to the server thread.
//
// Connection rules (PROTOCOL 3): up to max_consumers connections at a time (a connection holds its
// slot from accept, also before its stream header arrives). One more gets the stream header +
// Error{Busy} and is closed, unless a connection has been silent for more than 5 s: the one silent
// the longest is then replaced. Each connection has its own Streamer (snapshot at its handshake,
// its own cursors and backpressure), so a slow consumer never holds back the others. No inbound
// bytes for 10 s -> close. Pending output that makes no progress for 5 s -> close. TCP keepalive
// on. On shutdown: Goodbye to each consumer (best effort, bounded).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace svkt::detail {

// Timeouts / limits; tests shorten them through server_set_test_hooks().
struct ServerTestHooks {
    bool force_remote_peer = false;         // treat every peer as non-loopback (SaveRequest policy)
    uint32_t save_min_interval_ms = 5000;   // PROTOCOL 6: >= 5 s between saves
    uint32_t heartbeat_timeout_ms = 10000;  // no inbound bytes -> close
    uint32_t replace_silence_ms = 5000;     // a silent consumer may be replaced by a new one
    uint32_t send_deadline_ms = 5000;       // pending output without progress -> close
    bool throw_in_handshake = false;        // simulate an allocation failure on the server thread
    bool throw_in_save_job = false;         // simulate an allocation failure while a SaveRequest's job is built
    uint32_t save_delay_ms = 0;             // simulate a slow save (the save worker sleeps first)
    uint32_t handshake_delay_ms = 0;        // simulate a slow handshake snapshot (the server thread sleeps)
};
// Applies to subsequently started servers and to the running one (read on every use).
void server_set_test_hooks(const ServerTestHooks& h);
ServerTestHooks server_test_hooks();

// ---- SaveRequest helpers (exposed for tests) ----
// Tag sanitised to [A-Za-z0-9_-]{0,48} (other characters become '_').
std::string sanitize_save_tag(std::string_view tag);
// File-name-safe process name: [A-Za-z0-9_.-] (others '_'), at most 64 bytes, never empty/"."/"..".
std::string sanitize_process_name(std::string_view name);
// <process>_<pid>_<UTC yyyymmdd-hhmmss>[_<tag>].svkt / .json (format 0 native, 1 Chrome JSON).
std::string make_save_file_name(std::string_view process, uint32_t pid, uint64_t realtime_ns, std::string_view tag,
                                uint8_t format);
// Windows: %TEMP%\svkt (per-user). POSIX: <TMPDIR or /tmp>/svkt-<euid> (a shared /tmp/svkt could be
// pre-created or symlinked by another local user).
std::string default_save_directory();
// Creates `dir` if needed. With `private_dir` (the default directory on POSIX) it must be a real
// directory (not a symlink) owned by the effective user; group/other permissions are removed.
// Returns false with a message if the directory cannot be used.
bool prepare_save_directory(const std::string& dir, bool private_dir, std::string* err);
struct SaveDirUsage {
    uint32_t files = 0;  // regular *.svkt / *.json files
    uint64_t bytes = 0;
};
SaveDirUsage save_directory_usage(const std::string& dir);

// More detailed status than ServerStatus (tests, diagnostics).
struct ServerDetails {
    bool running = false;
    uint16_t port = 0;
    uint32_t max_consumers = 0;  // slots (Config::max_consumers, clamped)
    uint32_t consumers = 0;      // connections streaming now (handshake done)
    uint64_t connections_accepted = 0;
    uint64_t connections_rejected_busy = 0;
    uint64_t connections_replaced = 0;
    uint64_t heartbeat_timeouts = 0;
    uint64_t send_timeouts = 0;
    uint64_t records_sent = 0;
    uint64_t records_lost = 0;
    uint64_t records_recovered = 0;
    uint64_t recovery_scans = 0;
    uint64_t saves_ok = 0;
    uint64_t saves_refused = 0;
    uint64_t saves_failed = 0;
    uint64_t loop_iterations = 0;          // server thread poll/service iterations
    uint64_t out_buffer_peak = 0;          // largest output buffer of a connection since the last handshake
                                           // that found no other consumer
    uint64_t control_replies_dropped = 0;  // Pong/Response not queued: the consumer stopped reading
    uint64_t exceptions = 0;               // exceptions caught on the server thread (connection dropped)
    uint64_t accept_errors = 0;            // accept() failures other than "no pending connection"
    std::string registry_path;
};
ServerDetails server_details();

}  // namespace svkt::detail
