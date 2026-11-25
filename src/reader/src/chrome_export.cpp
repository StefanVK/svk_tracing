// Chrome Trace Event JSON export (PROTOCOL 9). Streams events to the file through a small buffer.
#include "model_internal.hpp"

#include <svkt/reader/export.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace svkt::reader {

void json_escape_append(std::string& out, std::string_view s) {
    static const char* hex = "0123456789abcdef";
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(s[i]);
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
                        out += hex[c >> 4];
                        out += hex[c & 15];
                    } else {
                        out += static_cast<char>(c);
                    }
            }
            ++i;
            continue;
        }
        // Validate one UTF-8 sequence; replace invalid bytes with U+FFFD.
        size_t len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len != 0 && i + len <= n;
        uint32_t cp = 0;
        if (ok) {
            cp = c & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
            for (size_t k = 1; k < len; ++k) {
                unsigned char cc = static_cast<unsigned char>(s[i + k]);
                if ((cc & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
                cp = (cp << 6) | (cc & 0x3F);
            }
            // Reject overlong encodings, surrogates and out-of-range code points.
            if (ok && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
                       cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)))
                ok = false;
        }
        if (ok) {
            out.append(s.data() + i, len);
            i += len;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
}

namespace {

// PROTOCOL 9: the cat of zones / instants / open zones and args.level of messages.
const char* level_cat(uint8_t level) {
    switch (level) {
        case 0: return "detail";
        case 1: return "normal";
        case 2: return "important";
        case 3: return "critical";
        default: return "normal";
    }
}

// PROTOCOL 9: Warning / Error append ",warning" / ",error" to the cat; Info adds nothing.
const char* severity_cat_suffix(proto::Severity s) {
    return s == proto::Severity::Error ? ",error" : s == proto::Severity::Warning ? ",warning" : "";
}

class JsonOut {
public:
    explicit JsonOut(std::FILE* f) : f_(f) { buf_.reserve(1 << 20); }
    ~JsonOut() { flush(); }
    std::string& b() { return buf_; }
    void maybe_flush() {
        if (buf_.size() >= (1u << 20)) flush();
    }
    void flush() {
        if (!buf_.empty() && ok_) {
            if (std::fwrite(buf_.data(), 1, buf_.size(), f_) != buf_.size()) ok_ = false;
        }
        buf_.clear();
    }
    bool ok() const { return ok_; }
    void str(std::string_view s) {
        buf_ += '"';
        json_escape_append(buf_, s);
        buf_ += '"';
    }
    void raw(const char* s) { buf_ += s; }
    void i64(int64_t v) {
        char t[32];
        // Integers beyond 2^53 lose precision in JSON numbers: write them as strings.
        if (v > (int64_t(1) << 53) || v < -(int64_t(1) << 53)) std::snprintf(t, sizeof(t), "\"%" PRId64 "\"", v);
        else std::snprintf(t, sizeof(t), "%" PRId64, v);
        buf_ += t;
    }
    void u64(uint64_t v) {
        char t[32];
        if (v > (uint64_t(1) << 53)) std::snprintf(t, sizeof(t), "\"%" PRIu64 "\"", v);
        else std::snprintf(t, sizeof(t), "%" PRIu64, v);
        buf_ += t;
    }
    void f64(double v) {
        if (!std::isfinite(v)) {
            buf_ += std::isnan(v) ? "\"NaN\"" : (v > 0 ? "\"Infinity\"" : "\"-Infinity\"");
            return;
        }
        // std::to_chars: shortest round-trip form, independent of the C locale (snprintf would write "1,5" under
        // a comma-decimal LC_NUMERIC set by an embedding application, which is invalid JSON).
        char t[40];
        const auto r = std::to_chars(t, t + sizeof(t), v);
        buf_.append(t, r.ptr);
    }
    // Microseconds with 3 decimals from a non-negative or negative ns offset (exact integer formatting).
    void us(int64_t ns) {
        char t[48];
        bool neg = ns < 0;
        uint64_t a = neg ? uint64_t(0) - uint64_t(ns) : uint64_t(ns);
        std::snprintf(t, sizeof(t), "%s%" PRIu64 ".%03u", neg ? "-" : "", a / 1000, unsigned(a % 1000));
        buf_ += t;
    }

private:
    std::FILE* f_;
    std::string buf_;
    bool ok_ = true;
};

}  // namespace

bool ChromeJsonExporter::write(const std::string& path, const ChromeExportOptions& opt, std::string* error) {
    std::FILE* f = open_file_utf8(path, "wb");
    if (!f) {
        if (error) *error = "cannot create '" + path + "': " + std::strerror(errno);
        return false;
    }
    bool ok = write(f, opt, error);
    if (std::fclose(f) != 0 && ok) {
        ok = false;
        if (error) *error = "close failed";
    }
    return ok;
}

bool ChromeJsonExporter::write(std::FILE* f, const ChromeExportOptions& opt, std::string* error) {
    events_ = 0;
    const TraceModel& m = m_;
    std::vector<uint32_t> streams = opt.streams;
    if (streams.empty())
        for (uint32_t i = 0; i < m.streams().size(); ++i) streams.push_back(i);

    // Origin = earliest exported event on the timeline.
    int64_t origin = kTimeMax;
    for (uint32_t si : streams) {
        if (si >= m.streams().size()) continue;
        const Stream& s = m.stream(si);
        if (s.first_ns() > s.last_ns()) continue;
        origin = std::min(origin, std::max(s.to_timeline(s.first_ns()), opt.t0));
    }
    if (origin == kTimeMax) origin = 0;

    JsonOut o(f);
    o.raw("{\"traceEvents\":[\n");
    bool first = true;
    auto begin_event = [&]() {
        if (!first) o.raw(",\n");
        first = false;
        ++events_;
    };
    auto args_from_payload = [&](uint32_t stream, uint32_t ref, const char* extra_key, std::string_view extra_val) {
        Payload p = ref ? m.payload(stream, ref) : Payload{};
        if (p.args.empty() && !extra_key) return;
        o.raw(",\"args\":{");
        bool fa = true;
        for (const Arg& a : p.args) {
            if (!fa) o.raw(",");
            fa = false;
            o.str(a.key);
            o.raw(":");
            switch (a.type) {
                case proto::ArgType::I64: o.i64(a.i); break;
                case proto::ArgType::U64: o.u64(a.u); break;
                case proto::ArgType::F64: o.f64(a.f); break;
                case proto::ArgType::Bool: o.raw(a.b ? "true" : "false"); break;
                case proto::ArgType::StrInline:
                case proto::ArgType::StrId: o.str(a.s); break;
            }
        }
        if (extra_key) {
            if (!fa) o.raw(",");
            o.str(extra_key);
            o.raw(":");
            o.str(extra_val);
        }
        o.raw("}");
    };

    std::unordered_map<uint32_t, uint32_t> tid_of;  // global track index -> synthetic tid
    uint32_t pid = 0;
    for (uint32_t si : streams) {
        if (si >= m.streams().size()) continue;
        const Stream& s = m.stream(si);
        ++pid;
        const int64_t off = s.display_offset();  // timeline = local + off
        const int64_t l0 = opt.t0 == kTimeMin ? kTimeMin : sat_sub(opt.t0, off);
        const int64_t l1 = opt.t1 == kTimeMax ? kTimeMax : sat_sub(opt.t1, off);
        auto ts = [&](int64_t local) { o.us(sat_sub(sat_add(local, off), origin)); };
        auto head = [&](const char* ph, uint32_t tid) {
            o.raw("{\"ph\":\"");
            o.raw(ph);
            o.raw("\",\"pid\":");
            o.u64(pid);
            o.raw(",\"tid\":");
            o.u64(tid);
        };

        // Process metadata.
        begin_event();
        head("M", 0);
        o.raw(",\"name\":\"process_name\",\"args\":{\"name\":");
        o.str(s.info.process_name.empty() ? std::string("process ") + std::to_string(pid) : s.info.process_name);
        o.raw("}}");
        begin_event();
        head("M", 0);
        o.raw(",\"name\":\"process_sort_index\",\"args\":{\"sort_index\":");
        o.u64(pid);
        o.raw("}}");
        begin_event();
        head("M", 0);
        o.raw(",\"name\":\"process_labels\",\"args\":{\"labels\":");
        char lbl[64];
        std::snprintf(lbl, sizeof(lbl), "pid %u", s.info.pid);
        o.str(lbl);
        o.raw(",\"pid\":");
        o.u64(s.info.pid);
        o.raw(",\"instance_id\":");
        char iid[24];
        std::snprintf(iid, sizeof(iid), "0x%016" PRIx64, s.info.instance_id);
        o.str(iid);
        o.raw(",\"host\":");
        o.str(s.info.host_name);
        o.raw(",\"svkt_origin_realtime_ns\":");
        // Realtime of the exported origin: origin (timeline) -> local -> realtime via the stream's clock log.
        // Always above 2^53: a string (PROTOCOL 9), so JavaScript tools do not round it.
        char rt[32];
        std::snprintf(rt, sizeof(rt), "%" PRId64, sat_add(sat_sub(origin, off), s.clock.realtime_offset_ns()));
        o.str(rt);
        o.raw(",\"svkt_origin_monotonic_ns\":");
        o.i64(sat_sub(origin, off));  // origin in the stream's own monotonic clock (local ns)
        o.raw(",\"svkt_alignment\":");
        o.str(align_method_name(s.alignment.method));
        if (!s.info.system.empty()) {  // PROTOCOL 9 (the model keeps each key once)
            o.raw(",\"system\":{");
            bool first_key = true;
            for (const auto& [k, v] : s.info.system) {
                if (!first_key) o.raw(",");
                first_key = false;
                o.str(k);
                o.raw(":");
                o.str(v);
            }
            o.raw("}");
        }
        o.raw("}}");

        uint32_t next_tid = 1;
        for (uint32_t ti : s.tracks()) tid_of[ti] = next_tid++;
        for (uint32_t ti : s.tracks()) {
            const Track& t = m.track(ti);
            uint32_t tid = tid_of[ti];
            begin_event();
            head("M", tid);
            o.raw(",\"name\":\"thread_name\",\"args\":{\"name\":");
            o.str(t.is_async() ? "async: " + t.name : t.is_fiber() ? "fiber: " + t.name : t.name);
            // Keys as PROTOCOL 9 names them (same set as the C++ library and Python exporters).
            char tidb[24];
            std::snprintf(tidb, sizeof(tidb), "0x%016" PRIx64, t.id);
            o.raw(",\"track_id\":");
            o.str(tidb);
            o.raw(",\"track_kind\":");
            o.str(t.kind == proto::TrackKind::Thread  ? "thread"
                  : t.kind == proto::TrackKind::Fiber ? "fiber"
                  : t.kind == proto::TrackKind::Async ? "async"
                                                      : "custom");
            o.raw(",\"os_thread_id\":");
            o.u64(t.is_fiber() ? 0 : t.os_thread_id);
            if (t.is_fiber() && t.parent_track) {
                std::snprintf(tidb, sizeof(tidb), "0x%016" PRIx64, t.parent_track);
                o.raw(",\"parent_track\":");
                o.str(tidb);
            }
            o.raw("}}");
            begin_event();
            head("M", tid);
            o.raw(",\"name\":\"thread_sort_index\",\"args\":{\"sort_index\":");
            o.u64(tid + (t.is_fiber() ? 100000u : 0u));
            o.raw("}}");

            auto zone_event = [&](const Zone& z) {
                if (z.end < l0 || z.begin > l1) return;
                const bool fiber = (z.flags & zflags::FiberSlice) != 0;
                if (fiber && !opt.fiber_slices) return;
                begin_event();
                head("X", tid);
                o.raw(",\"name\":");
                o.str(m.zone_name(z));
                o.raw(",\"cat\":\"");
                o.raw(fiber ? "fiber" : level_cat(z.level));
                o.raw(severity_cat_suffix(z.severity()));
                o.raw("\",\"ts\":");
                ts(z.begin);
                o.raw(",\"dur\":");
                o.us(z.duration());
                if (fiber && z.loc < m.tracks().size()) {
                    char fb[24];
                    std::snprintf(fb, sizeof(fb), "0x%016" PRIx64, m.track(z.loc).id);
                    args_from_payload(si, z.payload, "fiber_track", fb);
                } else {
                    args_from_payload(si, z.payload, nullptr, {});
                }
                o.raw("}");
                o.maybe_flush();
            };
            for (const ZoneLane& l : t.lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) zone_event(z);
            for (const ZoneLane& l : t.overflow_lanes())
                for (const auto& blk : l.blocks())
                    for (const Zone& z : blk.z) zone_event(z);
            if (opt.open_zones) {
                for (const Zone& z : t.open_zones()) {
                    if (z.begin > l1) continue;
                    begin_event();
                    head("B", tid);
                    o.raw(",\"name\":");
                    o.str(m.zone_name(z));
                    o.raw(",\"cat\":\"");
                    o.raw(level_cat(z.level));
                    o.raw("\",\"ts\":");
                    ts(z.begin);
                    o.raw(",\"args\":{\"svkt_open\":true}}");
                }
            }
            if (opt.instants) {
                t.instants().for_range(l0, l1, [&](const Instant& e) {
                    begin_event();
                    head("i", tid);
                    o.raw(",\"s\":\"t\",\"cat\":\"");
                    o.raw(level_cat(e.level));
                    o.raw(severity_cat_suffix(e.severity()));
                    o.raw("\",\"name\":");
                    o.str(e.name ? m.str(e.name) : m.str(m.loc(e.loc).name));
                    o.raw(",\"ts\":");
                    ts(e.t);
                    args_from_payload(si, e.payload, nullptr, {});
                    o.raw("}");
                    o.maybe_flush();
                });
            }
        }
        if (opt.counters) {
            for (const CounterSeries& c : s.counters()) {
                c.samples().for_range(l0, l1, [&](const CounterSample& cs) {
                    begin_event();
                    head("C", tid_of[cs.track]);
                    // No severity suffix: importers key counter series by cat + name (PROTOCOL 9).
                    o.raw(",\"cat\":\"counter\",\"name\":");
                    o.str(m.str(c.name));
                    o.raw(",\"ts\":");
                    ts(cs.t);
                    o.raw(",\"args\":{");
                    o.str(m.str(c.name));
                    o.raw(":");
                    o.f64(cs.v);
                    o.raw("}}");
                    o.maybe_flush();
                });
            }
        }
        if (opt.messages) {
            s.messages().for_range(l0, l1, [&](const LogMessage& lm) {
                std::string_view text = m.message_text(si, lm);
                begin_event();
                head("i", tid_of[lm.track]);
                o.raw(",\"s\":\"t\",\"cat\":\"message");
                o.raw(severity_cat_suffix(lm.severity()));
                o.raw("\",\"name\":");
                o.str(text.substr(0, proto::Writer::utf8_truncate_len(text, 80)));
                o.raw(",\"ts\":");
                ts(lm.t);
                o.raw(",\"args\":{\"text\":");
                o.str(text);
                o.raw(",\"level\":\"");
                o.raw(level_cat(lm.level));
                o.raw("\"}}");
                o.maybe_flush();
            });
        }
        if (opt.frames) {
            for (const FrameSet& fs : s.frame_sets()) {
                fs.marks.for_range(l0, l1, [&](const FrameMark& fm) {
                    begin_event();
                    head("i", tid_of[fm.track]);
                    o.raw(",\"s\":\"p\",\"cat\":\"frame");
                    o.raw(severity_cat_suffix(fm.severity()));
                    o.raw("\",\"name\":");
                    o.str(m.str(fs.name));
                    o.raw(",\"ts\":");
                    ts(fm.t);
                    o.raw("}");
                });
            }
        }
    }

    if (opt.flows) {
        // One s/t/f event per flow point of the exported streams; ids as 16-digit hex strings.
        std::vector<uint8_t> in_export(m.streams().size(), 0);
        for (uint32_t si : streams)
            if (si < in_export.size()) in_export[si] = 1;
        std::unordered_map<uint64_t, bool> seen;
        m.for_each_flow_point([&](uint32_t, const FlowPointData& fp) {
            if (!in_export[m.track(fp.track).stream]) return;
            if (seen.count(fp.flow_id)) return;
            seen.emplace(fp.flow_id, true);
            for (const ResolvedFlowPoint& rp : m.flow_chain(fp.flow_id)) {
                if (!in_export[rp.stream]) continue;
                if (rp.t_timeline < opt.t0 || rp.t_timeline > opt.t1) continue;
                const char* ph = rp.phase == uint8_t(proto::FlowPhase::Begin) ? "s"
                                 : rp.phase == uint8_t(proto::FlowPhase::End) ? "f"
                                                                              : "t";
                // pid of the stream in this export
                uint32_t ppid = 0;
                for (size_t k = 0; k < streams.size(); ++k)
                    if (streams[k] == rp.stream) ppid = static_cast<uint32_t>(k + 1);
                int64_t t =
                    (rp.phase == uint8_t(proto::FlowPhase::Begin) && rp.bound) ? rp.zone_begin_timeline : rp.t_timeline;
                begin_event();
                o.raw("{\"ph\":\"");
                o.raw(ph);
                // No severity suffix: importers key flow events by id + cat + name (PROTOCOL 9).
                o.raw("\",\"cat\":\"svkt.flow\",\"name\":\"flow\",\"id\":");
                char idb[24];
                std::snprintf(idb, sizeof(idb), "0x%016" PRIx64, rp.flow_id);
                o.str(idb);
                o.raw(",\"pid\":");
                o.u64(ppid);
                o.raw(",\"tid\":");
                o.u64(tid_of.count(rp.track) ? tid_of[rp.track] : 0);
                o.raw(",\"ts\":");
                o.us(sat_sub(t, origin));
                if (*ph != 's') o.raw(",\"bp\":\"e\"");
                const FlowPointData* d = m.flow_point(rp.point);
                if (d && d->name) {
                    o.raw(",\"args\":{\"name\":");
                    o.str(m.str(d->name));
                    o.raw("}");
                }
                o.raw("}");
                o.maybe_flush();
            }
        });
    }
    o.raw("\n],\"displayTimeUnit\":\"ns\",\"otherData\":{\"generator\":\"svkt_reader\",\"version\":\"1\"}}\n");
    o.flush();
    if (!o.ok()) {
        if (error) *error = "write failed";
        return false;
    }
    return true;
}

}  // namespace svkt::reader
