// Snapshot -> file writers: native single-stream .svkt (PROTOCOL 8) and Chrome Trace Event
// JSON (PROTOCOL 9). Both take a snapshot on the calling thread (see snapshot.hpp) and stream
// the output to the file through a bounded buffer.
#pragma once

#include <atomic>
#include <string>
#include <string_view>

namespace svkt::detail {

// exclusive = true creates the file exclusively (fails if it exists; used for SaveRequest).
// Otherwise a path that does not exist is also created exclusively, and an existing one (a file
// to overwrite, a symlink, a device such as /dev/null) is opened with plain "wb".
// *created (optional) reports whether this call created a new file (to remove it on failure); it
// stays false for a path that existed before.
// Never throw: an exception (std::bad_alloc from the snapshot or the encoder: both copy up to the
// whole pool) makes them return false and removes the file if they had created it (*created still
// reports that); a path that existed before is never removed (an overwritten file is left
// truncated, as on a write error). So svkt::save, svkt::export_chrome_json and their C wrappers
// return failure instead of unwinding into the caller, and leave no partial file of their own.
bool save_native(const char* path, bool exclusive = false, bool* created = nullptr) noexcept;
bool save_chrome_json(const char* path, bool exclusive = false, bool* created = nullptr) noexcept;

// Test hook: called by both writers right after the output file was created. nullptr normally.
inline std::atomic<void (*)()> g_save_test_hook{nullptr};

// Appends s as a quoted JSON string (escapes quotes, backslashes, control characters; invalid
// UTF-8 bytes become U+FFFD so the output is always valid JSON).
void json_escape(std::string& out, std::string_view s);

}  // namespace svkt::detail
