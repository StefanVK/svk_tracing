#include "save.hpp"

#include "clock.hpp"
#include "core.hpp"
#include "encoder.hpp"
#include "fsutil.hpp"
#include "platform.hpp"
#include "snapshot.hpp"

#include <svkt/version.h>

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace svkt::detail {

namespace {

// Key of a zone instance: (track, depth, t_begin). Used to drop OpenZone entries whose Zone
// record is present in the same snapshot.
struct OpenKey {
    uint64_t track, t_begin;
    uint16_t depth;
    bool operator==(const OpenKey& o) const { return track == o.track && t_begin == o.t_begin && depth == o.depth; }
};
struct OpenKeyHash {
    size_t operator()(const OpenKey& k) const {
        uint64_t h = k.track * 0x9E3779B97F4A7C15ull ^ (k.t_begin + 0x632BE59BD9B4E019ull) ^ (uint64_t(k.depth) << 48);
        h ^= h >> 29;
        return static_cast<size_t>(h * 0xBF58476D1CE4E5B9ull);
    }
};

// Modes of FileOut: the file is never inherited by a child process the application starts during the save
// (Windows 'N', POSIX 'e' = O_CLOEXEC). An inherited Windows handle would keep the file open after the save, and a
// failed save could not remove its partial file (no FILE_SHARE_DELETE).
#if defined(_WIN32)
constexpr const char* kModeCreate = "wbxN";
constexpr const char* kModeWrite = "wbN";
#else
constexpr const char* kModeCreate = "wbxe";
constexpr const char* kModeWrite = "wbe";
#endif

class FileOut {
public:
    // exclusive: create the file, fail if it exists ("x": O_EXCL / CREATE_NEW, never follows a
    // planted symlink). Otherwise a new file is created the same way, and an existing path (a file
    // to overwrite, a symlink, a device such as /dev/null) is opened with plain "wb". *created is
    // set only when this call created a new regular file ("x" succeeded): only such a file may be
    // removed again on failure, never a path that existed before.
    FileOut(const char* path, bool exclusive, bool* created) : f_(os::fopen_utf8(path, kModeCreate)) {
        if (created) *created = f_ != nullptr;
        if (!f_ && !exclusive) f_ = os::fopen_utf8(path, kModeWrite);
    }
    ~FileOut() {
        if (f_) std::fclose(f_);
    }
    FileOut(const FileOut&) = delete;  // owns f_: a copy would close it twice
    FileOut& operator=(const FileOut&) = delete;
    bool ok() const { return f_ != nullptr && ok_; }
    void write(const void* p, size_t n) {
        if (!f_ || n == 0) return;
        if (std::fwrite(p, 1, n, f_) != n) ok_ = false;
    }
    bool close() {
        if (!f_) return false;
        if (std::fflush(f_) != 0) ok_ = false;
        if (std::fclose(f_) != 0) ok_ = false;
        f_ = nullptr;
        return ok_;
    }

private:
    FILE* f_;
    bool ok_ = true;
};

// Groups of open zones per track (snapshot lists them contiguously per context).
template <class Fn>
void for_each_open_group(const std::vector<OpenZoneInfo>& v, Fn&& fn) {
    size_t i = 0;
    while (i < v.size()) {
        size_t j = i + 1;
        while (j < v.size() && v[j].track == v[i].track) ++j;
        fn(v[i].track, &v[i], j - i);
        i = j;
    }
}

void save_test_hook() {
    if (void (*hook)() = g_save_test_hook.load(std::memory_order_acquire)) hook();
}

bool save_native_impl(const char* path, bool exclusive, bool* created) {
    Global* g = G();
    if (!g || !path) return false;
    Snapshot snap;
    if (!take_snapshot(snap)) return false;

    FileOut f(path, exclusive, created);
    if (!f.ok()) return false;
    save_test_hook();
    std::vector<uint8_t> hdr;
    proto::write_file_header(hdr);
    f.write(hdr.data(), hdr.size());

    EncoderOptions o;
    o.file_stream_prefix = true;
    o.stream_id = 0;
    WireEncoder enc(*g, o);
    // Fiber metadata (DESIGN 1.8): fiber-table captures + FiberEnd records; fibers not alive at the
    // capture end (TrackEnd after their records, below).
    enc.preload_fibers(snap);
    auto drain = [&] {
        if (!enc.out().empty()) {
            f.write(enc.out().data(), enc.out().size());
            enc.out().clear();
        }
    };
    enc.hello(proto::caps::OpenZones | proto::caps::PingPong);
    enc.clock_log(snap.clocks);
    enc.history_begin(1);
    for (const CoverageInfo& c : snap.coverage) enc.tier_coverage(c);

    std::unordered_set<OpenKey, OpenKeyHash> open;
    for (const auto& oz : snap.open_zones) open.insert({oz.track, oz.t_begin, oz.depth});
    for_each_record(snap, [&](const rec::View& v) {
        if (!open.empty() && v.kind == static_cast<uint8_t>(proto::Rec::Zone)) open.erase({v.track, v.t0, v.depth});
        enc.add(v);
        if (enc.out().size() >= (1u << 20)) drain();
    });
    enc.flush();
    drain();

    std::vector<OpenZoneInfo> group;
    for_each_open_group(snap.open_zones, [&](uint64_t track, const OpenZoneInfo* e, size_t n) {
        group.clear();
        for (size_t i = 0; i < n; ++i)
            if (open.count({e[i].track, e[i].t_begin, e[i].depth})) group.push_back(e[i]);
        enc.open_zones(track, group.data(), group.size());
    });
    for (const auto& kv : enc.tracks())
        if (kv.second.ended) enc.track_end(kv.first, kv.second.t_end);
    enc.history_end();
    drain();
    return f.close();
}

// Removes the file a save created and could not finish because of an exception (~FileOut has
// closed it during the unwind). Only for a file FileOut created itself (*created): a path that
// existed before (overwritten, a symlink, a device) is left in place.
void remove_partial(const char* path) noexcept {
    try {
        std::error_code ec;
        std::filesystem::remove(fsu::from_utf8(path), ec);
    } catch (...) {
    }
}

}  // namespace

bool save_native(const char* path, bool exclusive, bool* created) noexcept {
    bool made = false;
    if (created) *created = false;
    try {
        const bool ok = save_native_impl(path, exclusive, &made);
        if (created) *created = made;
        return ok;
    } catch (...) {
        if (made) remove_partial(path);
        if (created) *created = made;
        return false;
    }
}

// ---------------------------------------------------------------------------------------
// Chrome Trace Event JSON (PROTOCOL 9)
// ---------------------------------------------------------------------------------------
void json_escape(std::string& out, std::string_view s) {
    static const char* hex = "0123456789abcdef";
    out.push_back('"');
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    if (c < 0x20 || c == 0x7F) {
                        out += "\\u00";
                        out.push_back(hex[c >> 4]);
                        out.push_back(hex[c & 15]);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
            ++i;
            continue;
        }
        // validate one UTF-8 sequence (rejects overlongs, surrogates, > U+10FFFF)
        size_t len = 0;
        uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            cp = c & 0x07;
        }
        bool valid = len > 0 && i + len <= n;
        for (size_t k = 1; valid && k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) valid = false;
            else cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (valid) {
            if ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
                (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
                valid = false;
        }
        if (valid) {
            out.append(reinterpret_cast<const char*>(p + i), len);
            i += len;
        } else {
            out += "\\ufffd";
            ++i;
        }
    }
    out.push_back('"');
}

namespace {

class JsonOut {
public:
    explicit JsonOut(FileOut& f) : f_(f) { s.reserve(1u << 20); }
    std::string s;
    void maybe_flush() {
        if (s.size() >= (1u << 20)) flush();
    }
    void flush() {
        f_.write(s.data(), s.size());
        s.clear();
    }
    void raw(const char* t) { s += t; }
    void str(std::string_view v) { json_escape(s, v); }
    void u64(uint64_t v) {
        char b[32];
        std::snprintf(b, sizeof b, "%" PRIu64, v);
        s += b;
    }
    void i64(int64_t v) {
        char b[32];
        std::snprintf(b, sizeof b, "%" PRId64, v);
        s += b;
    }
    void hex(uint64_t v) {
        char b[32];
        std::snprintf(b, sizeof b, "\"0x%016" PRIx64 "\"", v);
        s += b;
    }
    // microseconds with 3 decimals from a non-negative ns value
    void us(int64_t ns) {
        if (ns < 0) ns = 0;
        char b[48];
        std::snprintf(b, sizeof b, "%" PRId64 ".%03" PRId64, ns / 1000, ns % 1000);
        s += b;
    }
    void f64(double v) {
        if (!std::isfinite(v)) {
            str(std::isnan(v) ? "NaN" : (v > 0 ? "Infinity" : "-Infinity"));
            return;
        }
        // std::to_chars: shortest round-trip form, independent of the C locale (printf's "%g" writes "1,5" under
        // a comma-decimal LC_NUMERIC, which the application may have set, and that is not JSON).
        char b[64];
        const std::to_chars_result r = std::to_chars(b, b + sizeof b, v);
        if (r.ec != std::errc()) {
            s += "0";  // unreachable: 64 bytes hold any double
            return;
        }
        s.append(b, r.ptr);
    }

private:
    FileOut& f_;
};

const char* level_name(uint8_t l) {
    switch (l) {
        case 0: return "detail";
        case 1: return "normal";
        case 2: return "important";
        default: return "critical";
    }
}

// PROTOCOL 9: appended to the cat of a record with severity Warning / Error (3, reserved, as Error).
const char* severity_cat_suffix(uint16_t wire_flags) {
    switch ((wire_flags & proto::flags::SeverityMask) >> proto::flags::SeverityShift) {
        case 0: return "";
        case 1: return ",warning";
        default: return ",error";
    }
}

constexpr uint64_t kTwo53 = 1ull << 53;

struct Decoded {
    std::string_view name;
    bool has_name = false;
    std::string_view text;
    std::vector<rec::Item> args;
    std::vector<std::pair<uint8_t, uint64_t>> flows;
    bool malformed = false;
    void parse(const rec::View& v) {
        has_name = false;
        name = {};
        text = {};
        args.clear();
        flows.clear();
        rec::PayloadReader pr(v.payload, v.payload_len);
        rec::Item it;
        while (pr.next(it)) {
            if (it.tag == rec::TagName) {
                name = it.str;
                has_name = true;
            } else if (it.tag == rec::TagText) {
                text = it.str;
            } else if (it.tag == rec::TagFlow) {
                if (it.phase >= 1 && it.phase <= 3) flows.push_back({it.phase, it.flow_id});
            } else if (it.tag == rec::TagArg) {
                args.push_back(it);
            }
        }
        malformed = pr.malformed();
    }
};

// PROTOCOL 9: 64-bit integers with magnitude > 2^53 are written as strings (JSON numbers are doubles).
void write_i64_safe(JsonOut& j, int64_t v) {
    const uint64_t mag = v < 0 ? (0ull - static_cast<uint64_t>(v)) : static_cast<uint64_t>(v);
    if (mag > kTwo53) {
        char b[32];
        std::snprintf(b, sizeof b, "%" PRId64, v);
        j.str(b);
    } else {
        j.i64(v);
    }
}

void write_arg_value(JsonOut& j, const rec::Item& a) {
    switch (static_cast<proto::ArgType>(a.arg_type)) {
        case proto::ArgType::I64: write_i64_safe(j, static_cast<int64_t>(a.u)); break;
        case proto::ArgType::U64:
            if (a.u > kTwo53) {
                char b[32];
                std::snprintf(b, sizeof b, "%" PRIu64, a.u);
                j.str(b);
            } else {
                j.u64(a.u);
            }
            break;
        case proto::ArgType::F64: j.f64(a.f); break;
        case proto::ArgType::Bool: j.raw(a.u ? "true" : "false"); break;
        case proto::ArgType::StrInline: j.str(a.sval); break;
        default: j.raw("null"); break;
    }
}

bool save_chrome_json_impl(const char* path, bool exclusive, bool* created) {
    Global* g = G();
    if (!g || !path) return false;
    Snapshot snap;
    if (!take_snapshot(snap)) return false;
    clk::Mapper map(snap.clocks, g->ns_per_tick);

    // Pass 1: origin and synthetic tids (in order of first appearance).
    uint64_t tmin = ~0ull;
    std::vector<uint64_t> order;
    std::unordered_map<uint64_t, uint32_t> tid;
    auto see = [&](uint64_t track) {
        if (tid.emplace(track, static_cast<uint32_t>(order.size() + 1)).second) order.push_back(track);
    };
    std::unordered_set<OpenKey, OpenKeyHash> open;
    for (const auto& oz : snap.open_zones) open.insert({oz.track, oz.t_begin, oz.depth});
    for_each_record(snap, [&](const rec::View& v) {
        if (v.kind == rec::kRecFiberEnd) return;  // metadata only (no thread_name for its thread, no event)
        tmin = std::min(tmin, v.t0);
        see(v.track);
        if (v.kind == static_cast<uint8_t>(proto::Rec::FiberSlice)) see(v.fiber);
        if (!open.empty() && v.kind == static_cast<uint8_t>(proto::Rec::Zone)) open.erase({v.track, v.t0, v.depth});
    });
    for (const auto& oz : snap.open_zones) {
        if (!open.count({oz.track, oz.t_begin, oz.depth})) continue;
        tmin = std::min(tmin, oz.t_begin);
        see(oz.track);
    }
    if (tmin == ~0ull) tmin = snap.clocks.empty() ? 0 : snap.clocks.back().ticks;
    const int64_t origin_ns = map.to_ns(tmin);
    auto ts_of = [&](uint64_t t) { return map.to_ns(t) - origin_ns; };

    FileOut f(path, exclusive, created);
    if (!f.ok()) return false;
    save_test_hook();
    JsonOut j(f);
    j.raw("{\"traceEvents\":[\n");
    bool first = true;
    auto sep = [&] {
        if (!first) j.raw(",\n");
        first = false;
    };

    // Metadata
    const uint32_t pid = os::process_id();
    sep();
    j.raw("{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\"tid\":0,\"args\":{\"name\":");
    j.str(g->process_name);
    j.raw("}}");
    sep();
    j.raw("{\"name\":\"process_sort_index\",\"ph\":\"M\",\"pid\":1,\"tid\":0,\"args\":{\"sort_index\":1}}");
    sep();
    j.raw("{\"name\":\"process_labels\",\"ph\":\"M\",\"pid\":1,\"tid\":0,\"args\":{\"labels\":");
    {
        char lbl[64];
        std::snprintf(lbl, sizeof lbl, "pid %u", pid);
        j.str(lbl);
    }
    j.raw(",\"svkt_origin_realtime_ns\":");
    write_i64_safe(j, map.mono_to_real(origin_ns));  // a string in practice (> 2^53), as PROTOCOL 9 says
    j.raw(",\"svkt_origin_monotonic_ns\":");
    write_i64_safe(j, origin_ns);
    j.raw(",\"pid\":");
    j.u64(pid);
    j.raw(",\"host\":");
    j.str(g->host_name);
    j.raw(",\"instance_id\":");
    j.hex(g->instance_id);
    j.raw(",\"clock_domain_id\":");
    j.str(g->clock_domain);
    // PROTOCOL 9: the SystemInfo entries, machine then application (no repeated keys: set_system_info keeps
    // each key once and refuses the machine's).
    if (const auto sys = system_info_entries(*g); !sys.empty()) {
        j.raw(",\"system\":{");
        for (size_t i = 0; i < sys.size(); ++i) {
            if (i) j.raw(",");
            j.str(sys[i].first);
            j.raw(":");
            j.str(sys[i].second);
        }
        j.raw("}");
    }
    j.raw("}}");
    std::unordered_map<uint64_t, std::string> fiber_names;
    // Track metadata as in a native save (fiber table captures + FiberEnd records, DESIGN 1.8).
    EncoderOptions mo;
    WireEncoder meta(*g, mo);
    meta.preload_fibers(snap);
    for (uint64_t track : order) {
        TrackInfo info = meta.resolve_track(track);
        const bool async = info.kind == proto::TrackKind::Async;
        const bool fiber = info.kind == proto::TrackKind::Fiber || async;  // fiber-like: no OS thread
        if (fiber) fiber_names[track] = info.name;
        sep();
        j.raw("{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":");
        j.u64(tid[track]);
        j.raw(",\"args\":{\"name\":");
        j.str(async ? "async: " + info.name : fiber ? "fiber: " + info.name : info.name);
        // Key names as in the TrackDef message (PROTOCOL 4) and the reader / Python exporters.
        j.raw(",\"track_id\":");
        j.hex(track);
        j.raw(",\"track_kind\":");
        j.str(async ? "async" : fiber ? "fiber" : info.kind == proto::TrackKind::Thread ? "thread" : "custom");
        j.raw(",\"os_thread_id\":");
        j.u64(fiber ? 0 : info.os_tid);
        if (fiber && info.parent) {
            j.raw(",\"parent_track\":");
            j.hex(info.parent);
        }
        j.raw("}}");
        sep();
        j.raw("{\"name\":\"thread_sort_index\",\"ph\":\"M\",\"pid\":1,\"tid\":");
        j.u64(tid[track]);
        j.raw(",\"args\":{\"sort_index\":");
        j.u64(tid[track]);
        j.raw("}}");
    }

    // Events
    Decoded d;
    LocEntry loc;
    auto loc_name = [&](uint32_t id) -> std::string_view {
        if (get_loc(*g, id, loc) && loc.name) return loc.name;
        return {};
    };
    // cat_suffix: severity_cat_suffix() of the record (records only; not flows, slices, open zones)
    auto head = [&](std::string_view name, const char* cat, const char* ph, uint64_t track, int64_t ts,
                    const char* cat_suffix = "") {
        sep();
        j.raw("{\"name\":");
        j.str(name);  // as is, also when empty (same as the reader and Python exporters)
        j.raw(",\"cat\":\"");
        j.raw(cat);
        j.raw(cat_suffix);
        j.raw("\",\"ph\":\"");
        j.raw(ph);
        j.raw("\",\"pid\":1,\"tid\":");
        j.u64(tid[track]);
        j.raw(",\"ts\":");
        j.us(ts);
    };
    // PROTOCOL 9: args map 1:1 (no extra keys that could collide with the application's own).
    auto args_obj = [&](const Decoded& dd) {
        j.raw(",\"args\":{");
        bool fa = true;
        for (const auto& a : dd.args) {
            if (!fa) j.raw(",");
            fa = false;
            j.str(a.str);
            j.raw(":");
            write_arg_value(j, a);
        }
        j.raw("}");
    };
    auto flow_ev = [&](uint8_t phase, uint64_t id, uint64_t track, int64_t ts, std::string_view name) {
        const char* ph = phase == 1 ? "s" : phase == 2 ? "t" : "f";
        sep();
        j.raw("{\"name\":\"flow\",\"cat\":\"svkt.flow\",\"ph\":\"");
        j.raw(ph);
        j.raw("\",\"id\":");
        j.hex(id);
        j.raw(",\"pid\":1,\"tid\":");
        j.u64(tid[track]);
        j.raw(",\"ts\":");
        j.us(ts);
        if (phase != 1) j.raw(",\"bp\":\"e\"");
        if (!name.empty()) {
            j.raw(",\"args\":{\"name\":");
            j.str(name);
            j.raw("}");
        }
        j.raw("}");
    };

    for_each_record(snap, [&](const rec::View& v) {
        if (v.kind == rec::kRecFiberEnd) return;  // metadata only
        d.parse(v);
        const std::string_view name = d.has_name ? d.name : loc_name(v.loc);
        const char* sev = severity_cat_suffix(v.flags);
        switch (static_cast<proto::Rec>(v.kind)) {
            case proto::Rec::Zone: {
                const int64_t b = ts_of(v.t0);
                head(name, level_name(v.level), "X", v.track, b, sev);
                j.raw(",\"dur\":");
                j.us(map.to_ns(v.t1) - map.to_ns(v.t0));
                args_obj(d);
                j.raw("}");
                for (const auto& fl : d.flows) flow_ev(fl.first, fl.second, v.track, b, {});
                break;
            }
            case proto::Rec::Instant: {
                const int64_t t = ts_of(v.t0);
                head(name, level_name(v.level), "i", v.track, t, sev);
                j.raw(",\"s\":\"t\"");
                args_obj(d);
                j.raw("}");
                for (const auto& fl : d.flows) flow_ev(fl.first, fl.second, v.track, t, {});
                break;
            }
            case proto::Rec::Counter: {
                head(name, "counter", "C", v.track, ts_of(v.t0));  // no suffix: series key is cat + name
                j.raw(",\"args\":{");
                j.str(name);
                j.raw(":");
                j.f64(v.value);
                j.raw("}}");
                break;
            }
            case proto::Rec::Message: {
                std::string_view shortname = d.text.substr(0, proto::Writer::utf8_truncate_len(d.text, 80));
                head(shortname, "message", "i", v.track, ts_of(v.t0), sev);
                j.raw(",\"s\":\"t\",\"args\":{\"text\":");
                j.str(d.text);
                j.raw(",\"level\":\"");
                j.raw(level_name(v.level));
                j.raw("\"}}");
                break;
            }
            case proto::Rec::Frame: {
                head(name, "frame", "i", v.track, ts_of(v.t0), sev);
                j.raw(",\"s\":\"p\"}");
                break;
            }
            case proto::Rec::Flow: {
                // The point's name is its loc's name (a Flow record carries no NAME item), as the wire encoder
                // sends it (PROTOCOL 5.4); a loc without a name ("" for SVKT_FLOW_* without one) writes no args.
                flow_ev(v.phase, v.flow_id, v.track, ts_of(v.t0), name);
                break;
            }
            case proto::Rec::FiberSlice: {
                auto it = fiber_names.find(v.fiber);
                std::string fname = it != fiber_names.end() ? it->second : std::string("fiber");
                const int64_t b = ts_of(v.t0);
                head(fname, "fiber", "X", v.track, b);
                j.raw(",\"dur\":");
                j.us(map.to_ns(v.t1) - map.to_ns(v.t0));
                j.raw(",\"args\":{\"fiber_track\":");
                j.hex(v.fiber);
                j.raw("}}");
                break;
            }
            default: break;
        }
        j.maybe_flush();
    });

    for (const auto& oz : snap.open_zones) {
        if (!open.count({oz.track, oz.t_begin, oz.depth})) continue;
        head(loc_name(oz.loc), level_name(oz.level), "B", oz.track, ts_of(oz.t_begin));
        j.raw(",\"args\":{\"svkt_open\":true}}");
        j.maybe_flush();
    }

    j.raw("\n],\"displayTimeUnit\":\"ns\",\"otherData\":{\"producer\":\"svkt-cpp " SVKT_VERSION_STRING
          "\",\"process_name\":");
    j.str(g->process_name);
    j.raw("}}\n");
    j.flush();
    return f.close();
}

}  // namespace

bool save_chrome_json(const char* path, bool exclusive, bool* created) noexcept {
    bool made = false;
    if (created) *created = false;
    try {
        const bool ok = save_chrome_json_impl(path, exclusive, &made);
        if (created) *created = made;
        return ok;
    } catch (...) {
        if (made) remove_partial(path);
        if (created) *created = made;
        return false;
    }
}

}  // namespace svkt::detail

namespace svkt {
bool save(const char* path) noexcept { return detail::save_native(path); }
bool export_chrome_json(const char* path) noexcept { return detail::save_chrome_json(path); }
}  // namespace svkt
