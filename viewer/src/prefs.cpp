#include "prefs.hpp"

#include "file_dialog.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace svkt::viewer {

namespace {

// One persisted field: its key, its value as text, and the parse of that text (false: malformed, s unchanged). A key
// that is only read (an older version's, taken over into a newer one) has no `get` and is not written.
struct Field {
    const char* key;
    std::string (*get)(const TimelineSettings&);
    bool (*set)(TimelineSettings&, std::string_view);
};

int hex_digit(char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                  : -1;
}

// A list of names as one value (list_field): false if malformed.
bool parse_list(std::string_view v, std::vector<std::string>& names) {
    names.clear();
    std::string cur;
    for (size_t i = 0; i <= v.size(); ++i) {
        if (i == v.size() || v[i] == ',') {
            // (No empty names, no duplicates.)
            if (!cur.empty() && std::find(names.begin(), names.end(), cur) == names.end()) names.push_back(cur);
            cur.clear();
        } else if (v[i] == '%') {
            if (i + 2 >= v.size() || hex_digit(v[i + 1]) < 0 || hex_digit(v[i + 2]) < 0) return false;
            cur += static_cast<char>(hex_digit(v[i + 1]) * 16 + hex_digit(v[i + 2]));
            i += 2;
        } else {
            cur += v[i];
        }
    }
    return true;
}

template <bool TimelineSettings::* M>
constexpr Field bool_field(const char* key) {
    return {key, [](const TimelineSettings& s) { return std::string(s.*M ? "1" : "0"); },
            [](TimelineSettings& s, std::string_view v) {
                if (v == "1" || v == "true") s.*M = true;
                else if (v == "0" || v == "false") s.*M = false;
                else return false;
                return true;
            }};
}

template <uint32_t TimelineSettings::* M, uint32_t Lo, uint32_t Hi>
constexpr Field u32_field(const char* key) {
    return {key, [](const TimelineSettings& s) { return std::to_string(s.*M); },
            [](TimelineSettings& s, std::string_view v) {
                uint64_t u = 0;
                const auto r = std::from_chars(v.data(), v.data() + v.size(), u);
                if (r.ec == std::errc::result_out_of_range) u = Hi;
                else if (r.ec != std::errc() || r.ptr != v.data() + v.size()) return false;
                s.*M = uint32_t(std::clamp<uint64_t>(u, Lo, Hi));
                return true;
            }};
}

// A list of names as one value: comma-separated, with '%', ',', spaces and control characters as %XX (names keep
// any other byte, UTF-8 included). An empty value is an empty list.
template <std::vector<std::string> TimelineSettings::* M>
constexpr Field list_field(const char* key) {
    return {key,
            [](const TimelineSettings& s) {
                static constexpr char kHex[] = "0123456789ABCDEF";
                std::string out;
                for (const std::string& name : s.*M) {
                    if (!out.empty()) out += ',';
                    for (const char ch : name) {
                        const auto u = static_cast<unsigned char>(ch);
                        if (u <= 0x20 || u == 0x7f || ch == '%' || ch == ',') {
                            out += '%';
                            out += kHex[u >> 4];
                            out += kHex[u & 15];
                        } else {
                            out += ch;
                        }
                    }
                }
                return out;
            },
            [](TimelineSettings& s, std::string_view v) {
                std::vector<std::string> names;
                if (!parse_list(v, names)) return false;
                s.*M = std::move(names);
                return true;
            }};
}

// One text as a value (a file path): '%', control characters and spaces at either end as %XX (the line is trimmed),
// any other byte as it is. A '%' without two hex digits makes it malformed.
template <std::string TimelineSettings::* M>
constexpr Field text_field(const char* key) {
    return {key,
            [](const TimelineSettings& s) {
                static constexpr char kHex[] = "0123456789ABCDEF";
                const std::string& v = s.*M;
                std::string out;
                for (size_t i = 0; i < v.size(); ++i) {
                    const auto u = static_cast<unsigned char>(v[i]);
                    if (u < 0x20 || u == 0x7f || u == '%' || (u == ' ' && (i == 0 || i + 1 == v.size()))) {
                        out += '%';
                        out += kHex[u >> 4];
                        out += kHex[u & 15];
                    } else {
                        out += v[i];
                    }
                }
                return out;
            },
            [](TimelineSettings& s, std::string_view v) {
                std::string out;
                for (size_t i = 0; i < v.size(); ++i) {
                    if (v[i] != '%') {
                        out += v[i];
                    } else if (i + 2 >= v.size() || hex_digit(v[i + 1]) < 0 || hex_digit(v[i + 2]) < 0) {
                        return false;
                    } else {
                        out += static_cast<char>(hex_digit(v[i + 1]) * 16 + hex_digit(v[i + 2]));
                        i += 2;
                    }
                }
                s.*M = std::move(out);
                return true;
            }};
}

std::string_view axis_name(TimeAxis a) {
    switch (a) {
        case TimeAxis::LocalTime: return "local";
        case TimeAxis::Utc: return "utc";
        case TimeAxis::Relative: break;
    }
    return "seconds";
}

// Keys as the command line and the menus name them; ranges as the Settings window's (wider where Ctrl+click typing
// can go beyond a slider's end).
const Field kFields[] = {
    bool_field<&TimelineSettings::flow_labels>("flow_names"),
    bool_field<&TimelineSettings::all_flows_in_view>("all_flows_in_view"),
    bool_field<&TimelineSettings::hide_idle_tracks>("hide_idle_tracks"),
    bool_field<&TimelineSettings::show_empty_tracks>("show_empty_tracks"),
    bool_field<&TimelineSettings::show_fiber_slices>("fiber_slices_on_threads"),
    bool_field<&TimelineSettings::animate_highlights>("animate_highlights"),
    bool_field<&TimelineSettings::problems_errors_only>("problems_errors_only"),
    bool_field<&TimelineSettings::problems_this_track>("problems_this_track"),
    bool_field<&TimelineSettings::sticky_process_headers>("sticky_process_headers"),
    {"time_axis", [](const TimelineSettings& s) { return std::string(axis_name(s.time_axis)); },
     [](TimelineSettings& s, std::string_view v) {
         for (TimeAxis a : {TimeAxis::Relative, TimeAxis::LocalTime, TimeAxis::Utc})
             if (v == axis_name(a)) {
                 s.time_axis = a;
                 return true;
             }
         return false;
     }},
    {"merge_zones_below_px",
     [](const TimelineSettings& s) {
         char buf[32];
         const auto r = std::to_chars(buf, buf + sizeof buf, s.lod_px);
         return std::string(buf, r.ptr);
     },
     [](TimelineSettings& s, std::string_view v) {
         float f = 0;
         const auto r = std::from_chars(v.data(), v.data() + v.size(), f);
         if (r.ec != std::errc() || r.ptr != v.data() + v.size() || !std::isfinite(f)) return false;
         s.lod_px = std::clamp(f, 1.0f, 6.0f);
         return true;
     }},
    {"idle_tracks_linger_s",
     [](const TimelineSettings& s) {
         char buf[32];
         const auto r = std::to_chars(buf, buf + sizeof buf, s.idle_linger_s);
         return std::string(buf, r.ptr);
     },
     [](TimelineSettings& s, std::string_view v) {
         float f = 0;
         const auto r = std::from_chars(v.data(), v.data() + v.size(), f);
         if (r.ec != std::errc() || r.ptr != v.data() + v.size() || !std::isfinite(f)) return false;
         s.idle_linger_s = std::clamp(f, 0.0f, 10.0f);
         return true;
     }},
    u32_field<&TimelineSettings::fiber_group_auto_open, 0, 1000000>("expand_fiber_groups_up_to"),
    u32_field<&TimelineSettings::max_depth_shown, 0, 4096>("max_depth_shown"),
    u32_field<&TimelineSettings::max_flows_in_view, 10, 1000000>("max_flows_in_view"),
    list_field<&TimelineSettings::pinned>("pinned"),
    {"pinned_band_share",
     [](const TimelineSettings& s) {
         char buf[32];
         const auto r = std::to_chars(buf, buf + sizeof buf, s.pinned_band_share);
         return std::string(buf, r.ptr);
     },
     [](TimelineSettings& s, std::string_view v) {
         float f = 0;
         const auto r = std::from_chars(v.data(), v.data() + v.size(), f);
         if (r.ec != std::errc() || r.ptr != v.data() + v.size() || !std::isfinite(f)) return false;
         s.pinned_band_share = std::clamp(f, 0.05f, 0.95f);
         return true;
     }},
    list_field<&TimelineSettings::hidden_counters>("hidden_counters"),
    list_field<&TimelineSettings::remote_hosts>("remote_hosts"),
    // (Ranges as the command line's --ingest-budget-ms and --memory-budget-mb.)
    {"ingest_budget_ms",
     [](const TimelineSettings& s) {
         char buf[32];
         const auto r = std::to_chars(buf, buf + sizeof buf, s.ingest_budget_ms);
         return std::string(buf, r.ptr);
     },
     [](TimelineSettings& s, std::string_view v) {
         float f = 0;
         const auto r = std::from_chars(v.data(), v.data() + v.size(), f);
         if (r.ec != std::errc() || r.ptr != v.data() + v.size() || !std::isfinite(f)) return false;
         s.ingest_budget_ms = std::clamp(f, 0.5f, 100.0f);
         return true;
     }},
    {"memory_budget_mib",
     [](const TimelineSettings& s) {
         char buf[32];
         const auto r = std::to_chars(buf, buf + sizeof buf, s.memory_budget_mib);
         return std::string(buf, r.ptr);
     },
     [](TimelineSettings& s, std::string_view v) {
         float f = 0;
         const auto r = std::from_chars(v.data(), v.data() + v.size(), f);
         if (r.ec != std::errc() || r.ptr != v.data() + v.size() || !std::isfinite(f)) return false;
         s.memory_budget_mib = std::clamp(f, 0.0f, float(SIZE_MAX >> 20));
         return true;
     }},
    text_field<&TimelineSettings::auth_key_file>("auth_key_file"),
    // Read only: counter plots pinned in all processes, from before threads and fiber groups could be pinned too.
    // Taken over into "pinned" (after its entries, unless there already); the next write has only "pinned".
    {"pinned_counters", nullptr,
     [](TimelineSettings& s, std::string_view v) {
         std::vector<std::string> names;
         if (!parse_list(v, names)) return false;
         for (const std::string& n : names) {
             std::string e = Timeline::pin_text(Timeline::PinKind::Counter, n);
             if (std::find(s.pinned.begin(), s.pinned.end(), e) == s.pinned.end()) s.pinned.push_back(std::move(e));
         }
         return true;
     }},
};
static_assert(std::size(kFields) <= 64, "PrefsFile::changed_ has a bit per field");

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

}  // namespace

std::filesystem::path default_prefs_path() {
    // (The directory of the CLI's and the viewer's default key file too: reader::default_key_path.)
    const std::string dir = reader::config_directory();
    if (dir.empty()) return {};
    return FileDialog::from_utf8(dir) / "viewer.ini";
}

std::string format_prefs(const TimelineSettings& s) {
    std::string out;
    for (const Field& f : kFields) {
        if (!f.get) continue;  // (read only)
        out += f.key;
        out += '=';
        out += f.get(s);
        out += '\n';
    }
    return out;
}

size_t parse_prefs(std::string_view text, TimelineSettings& s, std::string* unknown) {
    size_t applied = 0;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        if (line.empty() || line.front() == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        const auto it =
            std::find_if(std::begin(kFields), std::end(kFields), [&](const Field& f) { return key == f.key; });
        if (it == std::end(kFields)) {
            if (unknown && !key.empty()) {
                *unknown += line;
                *unknown += '\n';
            }
            continue;
        }
        if (it->set(s, value)) ++applied;
    }
    return applied;
}

PrefsFile::Read PrefsFile::read(std::string& text) const {
    std::error_code ec;
    if (path_.empty() || !std::filesystem::exists(path_, ec)) return Read::Missing;
    if (!std::filesystem::is_regular_file(path_, ec)) return Read::Failed;  // (a directory opens on POSIX)
    std::ifstream in(path_, std::ios::binary);
    if (!in) return Read::Failed;
    text.assign(kMaxBytes + 1, '\0');
    in.read(text.data(), std::streamsize(kMaxBytes + 1));  // a short read sets eof / fail, not bad
    if (in.bad()) return Read::Failed;
    text.resize(size_t(in.gcount()));
    // Longer: not a settings file this version wrote. Not cut off and written back without its end.
    return text.size() > kMaxBytes ? Read::Failed : Read::Ok;
}

bool PrefsFile::load(TimelineSettings& s) {
    // saved_ is what the file holds, the defaults for the keys it lacks: never a value the caller set before (the
    // command line's), which would be saved with the first change.
    saved_ = TimelineSettings{};
    unknown_.clear();
    changed_ = 0;
    std::string text;
    const Read r = read(text);
    read_only_ = r == Read::Failed;
    if (r != Read::Ok) return r == Read::Missing;
    std::string unknown;
    parse_prefs(text, saved_, &unknown);
    parse_prefs(text, s);
    unknown_ = std::move(unknown);
    return true;
}

void PrefsFile::start(const TimelineSettings& s) { seen_ = s; }

void PrefsFile::update(const TimelineSettings& s, uint64_t now_ns) {
    if (!(s == seen_)) {
        for (size_t i = 0; i < std::size(kFields); ++i) {
            const Field& f = kFields[i];
            if (!f.get) continue;
            const std::string v = f.get(s);
            if (v == f.get(seen_)) continue;
            f.set(saved_, v);
            changed_ |= uint64_t(1) << i;
        }
        seen_ = s;
        dirty_ = true;
    }
    if (dirty_ && now_ns - last_write_ns_ >= 1000000000ull) {
        last_write_ns_ = now_ns;
        write();
    }
}

void PrefsFile::flush() {
    if (dirty_) write();
}

std::string PrefsFile::take_error() { return std::exchange(error_, std::string()); }

bool PrefsFile::write() {
    // A failed write is not retried until the next change (no attempt every second).
    dirty_ = false;
    if (path_.empty()) return false;
    if (read_only_) {
        // Unreadable at the start: writing would replace what it holds with the defaults. Said once.
        if (!read_only_said_) error_ = "not saved: " + FileDialog::to_utf8(path_) + " could not be read at the start";
        read_only_said_ = true;
        return false;
    }
    // Another viewer may have written it since this one read it: what the file holds now, with the changes made here
    // on top (per key; a list such as the remote hosts is one key).
    if (std::string text; read(text) == Read::Ok) {
        TimelineSettings now = saved_;
        std::string unknown;
        parse_prefs(text, now, &unknown);
        for (size_t i = 0; i < std::size(kFields); ++i)
            if (((changed_ >> i) & 1) != 0 && kFields[i].get) kFields[i].set(now, kFields[i].get(saved_));
        saved_ = std::move(now);
        unknown_ = std::move(unknown);
    }
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    // Written next to it and renamed over it, so that a crash or a full disk never leaves half a file. The name is
    // the process's own: two viewers writing at once do not share one.
    std::filesystem::path tmp = path_;
    tmp += "." + std::to_string(reader::current_pid()) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << "# svkt_viewer settings: rewritten by the viewer when a setting changes\n"
            << format_prefs(saved_) << unknown_;
        out.flush();
        if (!out) {
            error_ = "cannot write " + FileDialog::to_utf8(tmp);
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        error_ = "cannot replace " + FileDialog::to_utf8(path_) + ": " + ec.message();
        std::filesystem::remove(tmp, ec);
        return false;
    }
    error_.clear();
    return true;
}

}  // namespace svkt::viewer
