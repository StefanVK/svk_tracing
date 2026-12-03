// Viewer settings that persist between runs: the display settings of the View menu and View > Settings
// (TimelineSettings), as key=value lines in a small text file in the user's configuration directory.
#pragma once

#include "timeline.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace svkt::viewer {

// viewer.ini in reader::config_directory(): %APPDATA%\svkt\viewer.ini on Windows; $XDG_CONFIG_HOME/svkt/viewer.ini
// or ~/.config/svkt/viewer.ini elsewhere. Empty when the variables are unset.
std::filesystem::path default_prefs_path();

// The settings as file text (every key, in a fixed order).
std::string format_prefs(const TimelineSettings& s);
// Applies the keys found in text to s and returns how many were applied. Blank lines and '#' comments are skipped,
// as are malformed lines and values that do not parse (that key keeps its value); numbers out of range are clamped.
// Lines with a key this version does not know are appended to *unknown (when given), so that writing the file back
// keeps them for the version that wrote them.
size_t parse_prefs(std::string_view text, TimelineSettings& s, std::string* unknown = nullptr);

// Keeps the file in step with what the user changes. Only the fields that change while the viewer runs are written
// back: a value given on the command line for one run (set in the settings before or after load(), before start())
// is not saved unless the user then changes it. Each write reads the file again and puts this run's changes on top
// of what it holds, so that several viewers running at once keep each other's changes (per key; not locked).
class PrefsFile {
public:
    static constexpr size_t kMaxBytes = 1024 * 1024;  // a longer file is not read (a settings file has a few KiB)

    explicit PrefsFile(std::filesystem::path path) : path_(std::move(path)) {}

    const std::filesystem::path& path() const { return path_; }
    // Reads the file into s (keys it lacks, or no file at all: s unchanged). False when the file exists but cannot be
    // read, or is longer than kMaxBytes: nothing is written back then (it would replace the file with the defaults).
    bool load(TimelineSettings& s);
    // The settings the UI starts from (after load() and the command-line overrides).
    void start(const TimelineSettings& s);
    // Each frame: takes the fields that changed since the last call into the saved values and writes the file, at
    // most once a second (a slider being dragged changes a value every frame).
    void update(const TimelineSettings& s, uint64_t now_ns);
    // Writes pending changes now (at exit).
    void flush();
    // The last write's failure (empty after a successful write); taken once.
    std::string take_error();

private:
    enum class Read { Ok, Missing, Failed };
    Read read(std::string& text) const;
    bool write();

    std::filesystem::path path_;
    TimelineSettings saved_{};  // what the file holds (or will, once written); the defaults for keys it lacks
    TimelineSettings seen_{};   // the UI's settings at the last update()
    std::string unknown_;       // lines of keys this version does not know, kept
    uint64_t changed_ = 0;      // a bit per field the user changed in this run
    bool read_only_ = false;    // load() failed: never written
    bool read_only_said_ = false;
    bool dirty_ = false;
    uint64_t last_write_ns_ = 0;
    std::string error_;
};

}  // namespace svkt::viewer
