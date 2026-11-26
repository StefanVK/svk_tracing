// SVKT viewer: in-memory synthetic trace generator (used by --selftest, --synth and --demo).
//
// Produces framed wire messages for several producer "processes" exactly as a live connection or a .svkt stream
// would carry them: Hello, ClockSync, StringDef/SourceLocDef/TrackDef, Events (nested zones up to depth ~11, args,
// runtime names, flows within and across processes, standalone flow steps, instants, counters, frames, messages,
// fiber slices on worker threads with short-lived fiber tracks), OpenZone sets, Dropped, TierCoverage and TrackEnd.
// Some records carry a severity (PROTOCOL 5.1), chosen deterministically without drawing random numbers: warning
// zones at depth 1 and on fibers, error zones at depth 2, warning instants, an error frame every 200 frames, warning
// memory samples, warning status messages and an error message every 250 frames.
// Batches are handed to a sink (normally TraceModel::feed of a manual source).
//
// Two pacing modes:
//   * batch    - step(budget) generates as fast as possible (selftest / --synth).
//   * realtime - timestamps follow the consumer's monotonic clock (same clock domain, so streams align 1:1 with
//                "now"); step_until(now) produces everything that has "happened" up to now (--demo, follow-live).
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace svkt::viewer {

struct SynthOptions {
    uint64_t zones = 1000000;  // target number of Zone records (approximate: whole trees are generated)
    uint32_t streams = 3;      // producer processes
    uint32_t threads = 6;      // OS threads per process (>= 1)
    uint32_t fibers = 4;       // concurrently alive fibers per process
    uint64_t seed = 1;
    bool history = false;    // wrap every stream in HistoryBegin/HistoryEnd (file-like; merged at the end)
    bool realtime = false;   // follow the consumer clock (see above); `zones` is ignored (endless)
    double gap_scale = 1.0;  // multiplies idle gaps between trees (realtime demo uses ~8 to limit the event rate)
    size_t batch_bytes = 1u << 20;  // hand batches of about this size to the sink
    // The worker threads (every other thread from the third on) share the name "worker", as a thread pool's do
    // (the viewer groups them); else each is named "worker_N".
    bool pool_names = false;
};

class SynthGenerator {
public:
    // sink(stream_id, framed messages). Must not call back into the generator.
    using Sink = std::function<void(uint32_t stream_id, std::vector<uint8_t>&& framed)>;
    SynthGenerator(const SynthOptions& opt, Sink sink);
    ~SynthGenerator();
    SynthGenerator(const SynthGenerator&) = delete;
    SynthGenerator& operator=(const SynthGenerator&) = delete;

    // Batch mode: generates about `zone_budget` more zones (whole trees). Returns false once the target was reached
    // (then call finish()).
    bool step(uint64_t zone_budget);
    // Realtime mode: generates every tree that begins before `rel_ns` (ns since construction), emits periodic clock
    // samples and OpenZone sets, and flushes everything generated so far to the sink.
    void step_until(int64_t rel_ns);
    // Emits the trailing records (open zones, TrackEnd, HistoryEnd) and flushes all buffers. Idempotent.
    void finish();
    // Flushes buffered data to the sink without finishing.
    void flush();

    bool done() const;
    uint64_t zones() const;         // Zone records generated
    uint64_t fiber_slices() const;  // FiberSlice records (stored as zones in the model)
    uint64_t events() const;        // all event records except OpenZone (provisional state)
    uint64_t bytes() const;         // framed bytes handed to the sink
    const SynthOptions& options() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace svkt::viewer
