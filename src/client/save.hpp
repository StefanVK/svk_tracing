// Snapshot -> file writers: native single-stream .svkt (PROTOCOL 8) and Chrome Trace Event
// JSON (PROTOCOL 9). Both take a snapshot on the calling thread (see snapshot.hpp) and stream
// the output to the file through a bounded buffer.
#pragma once

#include <string>
#include <string_view>

namespace svkt::detail {

// exclusive = true creates the file exclusively (fails if it exists; used for SaveRequest).
// *created (optional) reports whether the output file was created (to remove it on failure).
bool save_native(const char* path, bool exclusive = false, bool* created = nullptr);
bool save_chrome_json(const char* path, bool exclusive = false, bool* created = nullptr);

// Appends s as a quoted JSON string (escapes quotes, backslashes, control characters; invalid
// UTF-8 bytes become U+FFFD so the output is always valid JSON).
void json_escape(std::string& out, std::string_view s);

}  // namespace svkt::detail
