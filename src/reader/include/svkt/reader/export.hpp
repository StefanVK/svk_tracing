// SVKT reader: exporting a TraceModel.
//   * save_svkt          - native multi-stream .svkt (one stream per model stream, with StreamAlignment and
//                          TimeOffset records so the session re-opens with the same alignment).
//   * ChromeJsonExporter - Chrome Trace Event JSON (PROTOCOL 9), streaming writer (no DOM, constant extra memory).
#pragma once

#include <svkt/reader/model.hpp>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace svkt::reader {

struct SaveOptions {
    std::vector<uint32_t> streams;  // stream indices to save; empty = all
};

// Re-encodes the model: ticks are the stored stream-local ns (Hello.ns_per_tick = 1; the stream's clock log is
// written as identity ClockSync samples with their realtime_ns, thinned to the samples where the realtime offset
// moved by more than 100 us, so wall-clock steps and drift survive), ids are the model's global ids. Returns false
// on I/O error.
bool save_svkt(const TraceModel& model, const std::string& path, std::string* error = nullptr,
               const SaveOptions& opt = {});

struct ChromeExportOptions {
    std::vector<uint32_t> streams;  // stream indices; empty = all
    int64_t t0 = kTimeMin;          // timeline range filter (events intersecting [t0, t1])
    int64_t t1 = kTimeMax;
    bool flows = true;
    bool counters = true;
    bool messages = true;
    bool frames = true;
    bool instants = true;
    bool open_zones = true;
    bool fiber_slices = true;
};

class ChromeJsonExporter {
public:
    explicit ChromeJsonExporter(const TraceModel& model) : m_(model) {}
    bool write(const std::string& path, const ChromeExportOptions& opt = {}, std::string* error = nullptr);
    bool write(std::FILE* f, const ChromeExportOptions& opt = {}, std::string* error = nullptr);
    uint64_t events_written() const { return events_; }

private:
    const TraceModel& m_;
    uint64_t events_ = 0;
};

// JSON string escaping used by the exporter (exposed for tests). Invalid UTF-8 is replaced by U+FFFD.
void json_escape_append(std::string& out, std::string_view s);

}  // namespace svkt::reader
