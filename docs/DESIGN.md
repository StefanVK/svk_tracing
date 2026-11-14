# SVKT — design

SVKT is a low-overhead, instrumentation-based tracing framework for latency
sensitive applications (e.g. industrial computer vision). Goals, in priority order:

1. **Never stall the traced application** while collecting. No locks, no heap
   allocation, no syscalls, bounded work on the hot path. Allocation and slow work
   are allowed at init, at thread registration and during export/save.
2. Always-on **ring buffer** recording with on-demand save of whatever is retained.
3. **Multi-tier retention**: detailed short-term history + less detailed long-term history.
4. **Live streaming** to a GUI over TCP, Tracy-style, from **several processes at once**,
   displayed on one shared timeline.
5. Viewer that scales to **millions/tens of millions** of events.
6. Windows + Linux. Language-agnostic wire protocol (C++ and Python clients in v1).
7. Interoperability where cheap: export to Chrome Trace Event JSON (opens in
   Perfetto UI / chrome://tracing); args and flows map 1:1.

## Repository layout

```
CMakeLists.txt              top-level; options SVKT_BUILD_{VIEWER,TOOLS,TESTS,EXAMPLES,BENCH}
docs/PROTOCOL.md            normative wire/file format
docs/DESIGN.md              this file
src/common/svkt/protocol.hpp  wire constants + Writer/Reader (shared, header-only)
include/svkt/svkt.hpp       public C++ instrumentation API (macros + classes)
include/svkt/coro.hpp       C++20 coroutine helpers (fiber tracks)
include/svkt/svkt_c.h       C API for bindings
src/client/                 instrumentation library implementation (target: svkt)
src/reader/                 decoding + trace model + Chrome JSON export (target: svkt_reader)
tools/cli/                  `svkt` CLI: capture / convert / discover / info / gen
viewer/                     Dear ImGui + GLFW + OpenGL3 viewer (target: svkt_viewer)
python/svkt/                pure-Python producer client (+ tests, examples)
examples/                   C++ example apps (CV pipeline simulation, coroutines, multi-process)
tests/                      C++ unit/integration tests (doctest), ctest
bench/                      overhead micro-benchmarks
docker/                     Linux build/test container
```

Language: C++20 everywhere. Third-party via CMake FetchContent pinned tags:
doctest 2.4.11, imgui v1.91.5, glfw 3.4. The instrumentation library itself has
**no** third-party dependencies.

## 1. Instrumentation library (`svkt`)

### 1.1 Public API (include/svkt/svkt.hpp)

```cpp
namespace svkt {
enum class Level : uint8_t { Detail = 0, Normal = 1, Important = 2, Critical = 3 };

struct TierConfig { uint32_t capacity; Level min_level; };   // capacity in 64-byte slots, power of two

struct Config {
    std::string process_name;                 // default: executable name
    std::vector<TierConfig> tiers = {         // per thread; tier 0 receives everything
        {1u << 16, Level::Detail},            // 4 MiB  — short term, full detail
        {1u << 14, Level::Normal},            // 1 MiB  — medium term
        {1u << 13, Level::Important}};        // 512 KiB — long term
    uint32_t prealloc_threads = 8;            // thread buffers allocated + pre-faulted at init()
    uint32_t max_retired_threads = 64;        // buffers of exited threads kept for history
    bool     enable_server = true;
    std::string bind_address = "0.0.0.0";
    uint16_t port = 47474;                    // tries port..port+port_range-1
    uint16_t port_range = 16;
    bool     enable_discovery = true;
    uint32_t stream_interval_ms = 2;          // streamer poll period
    bool     use_tsc = true;                  // rdtsc when invariant TSC is available
    bool     allow_remote_save = true;
    std::string save_directory = ".";
    Level    min_level = Level::Detail;       // runtime filter
};

bool init(const Config& cfg = {});
void shutdown();                     // stops server; buffers stay valid until process exit
bool is_active();
void set_min_level(Level);
void set_thread_name(std::string_view);
void register_thread(std::string_view name = {});   // optional: allocate buffer now, not lazily

bool save(const char* path);              // native .svkt snapshot of all tiers/threads
bool export_chrome_json(const char* path);
uint64_t new_flow_id();                   // unique across processes (instance id mix + counter)
uint64_t now_ticks();

struct Stats { uint64_t events_written, events_demoted, events_streamed, events_dropped_stream;
               uint32_t threads, fibers; bool client_connected; uint16_t port; };
Stats stats();

struct SourceLoc { const char* name; const char* function; const char* file;
                   uint32_t line; uint32_t color; Level level; };

// Runtime key/value args (Chrome "args"). Keys: string literals (interned by pointer)
// or std::string_view (copied). Values: integers, floating point, bool, strings (copied).
class Zone {                                   // RAII; non-copyable, non-movable
public:
    explicit Zone(const SourceLoc* loc);
    Zone(const SourceLoc* loc, std::string_view runtime_name);
    ~Zone();
    template <class V> Zone& arg(Key key, V&& value);   // appended to the zone's args
    Zone& flow_begin(uint64_t id); Zone& flow_step(uint64_t id); Zone& flow_end(uint64_t id);
    Zone& name(std::string_view runtime_name);
};
// free functions used by macros: instant(), plot(), message(), frame_mark(), flow()
}
```

Macros (all compile to nothing when `SVKT_ENABLED` is 0; `SVKT_MIN_COMPILE_LEVEL`
strips lower-level zones at compile time):

| Macro | Purpose |
|-------|---------|
| `SVKT_ZONE("name")` / `SVKT_ZONE_L("name", level)` / `SVKT_ZONE_C("name", level, 0xRRGGBB)` | static-named scoped zone |
| `SVKT_FUNCTION()` | zone named after the enclosing function |
| `SVKT_ZONE_DYN(name_sv)` / `SVKT_ZONE_DYN_L(name_sv, level)` | runtime-named zone |
| `SVKT_ZONE_NAMED(var, "name")`, `SVKT_ZONE_NAMED_L(var, "name", level)`, `SVKT_ZONE_NAMED_DYN(var, name_sv)` | zone bound to a variable, for `var.arg(...)`, `var.flow_*()` |
| `SVKT_ZONE_ARGS("name", "k1", v1, "k2", v2, ...)` | zone with args at begin |
| `SVKT_INSTANT("name")`, `SVKT_INSTANT_ARGS("name", "k", v, ...)` | point event |
| `SVKT_PLOT("name", value)`, `SVKT_PLOT_DYN(name_sv, value)` | counter sample |
| `SVKT_MESSAGE(level, "text")`, `SVKT_MESSAGEF(level, fmt, ...)` | log message (snprintf into stack buffer) |
| `SVKT_FRAME("camera0")` | frame boundary on a named frame set |
| `SVKT_FLOW_BEGIN(id)`, `SVKT_FLOW_STEP(id)`, `SVKT_FLOW_END(id)` | flow points bound to the enclosing zone |
| `SVKT_THREAD_NAME("name")` | name current thread |

Typical "post a task" flow:

```cpp
// producer thread
{ SVKT_ZONE_NAMED(z, "enqueue"); uint64_t fid = svkt::new_flow_id(); z.flow_begin(fid); queue.push({img, fid}); }
// worker thread (maybe another process: send fid in the IPC message)
{ SVKT_ZONE_NAMED(z, "process"); z.flow_end(task.fid).arg("image_id", task.img.id); ... }
```

### 1.2 Hot path and memory layout

* Each OS thread owns a `ThreadBuffer` (allocated from a pre-faulted pool at
  `init()`, or allocated + pre-faulted on first use / `register_thread`). Access via
  a `thread_local` pointer. No locks on the hot path; the registry mutex is only
  taken on thread registration/exit and by the streamer.
* Each tier is a power-of-two ring of **64-byte slots** with a monotonically
  increasing `std::atomic<uint64_t> write_index` (published with release
  semantics after the slot data is written). Only the owning thread writes.
* A record = 1 head slot + 0..N continuation slots. The head slot holds the
  fixed fields (kind, level, flags, depth, track, timestamps, `SourceLoc*`,
  flow id / counter value, payload size) plus the first bytes of the payload;
  continuation slots carry the rest of the payload. Every slot's **first byte is
  its kind**, continuation slots use a dedicated kind so a reader that starts
  in the middle of a record can skip orphaned continuations.
* Payload = runtime name + args, encoded compactly (static keys/strings as
  pointers, dynamic strings inline). Max payload is bounded (e.g. 1 KiB);
  excess is truncated and flagged TRUNCATED.
* Slot memory is written/read through `std::atomic_ref<uint64_t>` relaxed word
  accesses (or an equivalent technique) so concurrent snapshot readers are not
  UB; verify that this compiles to plain moves.
* **Zones are recorded once, at scope end**, as a complete record
  (t_begin, t_end, depth). The `Zone` object holds t_begin, the depth, the
  track context and a fixed inline payload buffer (default 192 bytes,
  uninitialized; only used if names/args are set). There are never dangling
  begin/end halves after ring eviction.
* Depth: per **track context** counter (thread context by default, fiber
  context when a fiber is entered). The Zone stores the context pointer it
  started in and decrements/uses that same context at end, so zones spanning a
  coroutine suspension that resumes on another thread stay correct.
* Timestamps: `rdtsc` when an invariant TSC is detected and `use_tsc`, else
  `steady_clock` ns. TSC frequency calibrated at `init()` against steady_clock.

### 1.3 Multi-tier demotion

When the writer is about to overwrite a slot in tier *k* that is the head of a
still-valid record whose level ≥ `tiers[k+1].min_level`, it first copies the
whole record (head + continuations, which are still intact further ahead in the
ring) into tier *k+1* — recursively, which may in turn demote from *k+1* to
*k+2*. This is bounded O(tiers × record size) work on the producer, needs no
background thread, and keeps tiers time-disjoint (tier k+1 is strictly older
than tier k for one thread). Records that don't qualify are simply discarded.

Result: tier 0 = last ~65k events of full detail; tier 1 = older Normal+ events;
tier 2 = oldest Important+ events. Snapshots/connects emit tier N-1 … tier 0.

### 1.4 Consistent snapshot reading (no producer locking)

A reader of a ring copies slots `[from, w1)` where `w1 = write_index.load(acquire)`,
then issues an acquire fence and re-reads `w2 = write_index`. Slot index `j` is
valid iff `j > w2 - capacity` (the producer may be in the middle of writing
index `w2`, which overwrites `w2 - capacity`). Invalid slots are dropped
(counted as dropped when streaming). Orphaned continuation slots are skipped.

Demotion happens while the producer is writing, so a snapshot of tiers taken
one after another can miss/duplicate an event in flight between tiers; this is
acceptable (snapshot takes tier N-1 first, then down to tier 0).

### 1.5 Streaming server

A single background thread (`svkt-server`):

* binds TCP (port probing over `port_range`), sends UDP announcements every 1 s;
* accepts one consumer; does the handshake; sends Hello / ClockSync /
  definitions / HistoryBegin / all tiers of all thread buffers / HistoryEnd;
* then loops every `stream_interval_ms`: for each thread buffer, reads new
  tier-0 slots since its cursor (lapped → `Dropped`), converts records to wire
  records (interning `SourceLoc*` → SourceLocDef, dynamic names/keys →
  StringDef, `TrackDef` for new threads/fibers), batches per track into
  `Events` messages, sends with blocking `send` (only this thread blocks);
* sends ClockSync every second; answers Ping, SaveRequest, SetMinLevel;
* on disconnect, goes back to accepting. A disconnected/slow consumer can never
  block application threads — they just keep overwriting rings.

Save (`svkt::save`, `SaveRequest`) uses the same snapshot path and writes a
single-stream `.svkt` file (or Chrome JSON) — runs on the calling/server thread.

### 1.6 Fibers / coroutines (include/svkt/coro.hpp)

* `svkt::Fiber` — a virtual track (`track_kind = 1`) with its own depth counter
  and a copied name. Creation assigns a track id (atomic counter) and records a
  track definition into the current thread's ring (level Critical so it is
  demoted with priority). Destruction records TrackEnd.
* `svkt::FiberScope s(fiber)` — enter on construction, leave on destruction
  (nestable; restores the previous context). Leave records a `FiberSlice`
  (thread executed fiber from enter to leave) on the OS-thread track.
* C++20 helpers, executor-agnostic:
  * `svkt::coro::TracedPromise` mixin — give your promise type a `svkt::Fiber`
    and enter it in `initial_suspend`'s resume / leave at suspension points;
  * `co_await svkt::coro::traced(awaitable)` — leaves the fiber in
    `await_suspend` and re-enters it in `await_resume` (on whichever thread
    resumes), optionally recording a "suspended" zone and a flow from the
    suspension to the resumption.
  * An example scheduler + task type demonstrating thread hopping.

### 1.7 C API (include/svkt/svkt_c.h)

Plain C functions mirroring the API with runtime-registered source locations
(`svkt_loc_register(...)` returns a handle, copied/interned once), zone
begin/end via a caller-held `svkt_zone_ctx` struct, instant/plot/message/flow,
`svkt_save`, `svkt_export_chrome_json`. Intended for ctypes/cffi/P/Invoke bindings.

## 2. Reader library (`svkt_reader`)

Used by the viewer and the CLI tools; no GUI dependency.

* `StreamDecoder` — incremental framing over arbitrary byte chunks (TCP or file),
  yields typed messages; skips unknown types/kinds; tolerates truncation.
* `FileReader` / `FileWriter` — `.svkt` multi-stream container.
* `Connection` — TCP client: connect, handshake, receive thread → decoder,
  send Ping/SaveRequest/SetMinLevel/Bye. Decoded data is handed to the model
  via a lock-free or briefly-locked queue; the network thread never touches
  the model directly.
* `Discovery` — UDP announcement listener.
* `TraceModel` — the in-memory analysis model:
  * per stream (process): Hello info, clock mapping (ticks → unified ns),
    string/loc tables, tracks;
  * per track: `std::vector<ZoneLane>` indexed by depth; each lane is a vector of
    compact zones `{int64 begin_ns, int64 end_ns, u32 name, u32 loc, u32 args_offset, u8 level, u8 flags}`
    sorted by begin (append-fast-path; out-of-order → insert); args stored
    in a per-stream arena;
  * per track: instants, messages, flow points, fiber slices; per stream: counters
    (per name) and frame sets (per name); global flow index `flow_id → points`;
  * timeline is in **unified nanoseconds** (int64) across all streams after
    applying clock alignment + per-stream user offset;
  * aggregate per-name statistics (count/total/min/max) maintained incrementally;
  * LOD helpers: `visible_range(lane, t0, t1)` via binary search; a helper that
    iterates a lane merging zones smaller than a given ns-per-pixel threshold
    into "collapsed" runs by jumping with binary search (O(pixels·log n)).
* `ChromeJsonExporter` — model → Trace Event JSON (X/i/C/M/s/t/f events, args,
  pid per stream, tid per track, process/thread names, fiber tracks as
  separate tids); streaming writer (no full DOM in memory).

## 3. CLI (`svkt`)

```
svkt discover [--seconds N]                 list announced producers
svkt capture HOST[:PORT] [HOST[:PORT]...] -o out.svkt [--seconds N]   (Ctrl+C to stop)
svkt convert in.svkt -o out.json            Chrome Trace Event JSON
svkt info in.svkt                           streams, tracks, counts, time span
svkt gen -o big.svkt --zones 10000000 [--streams 3]   synthetic data for viewer perf tests
```

## 4. Viewer (`svkt_viewer`)

Dear ImGui (v1.91.5) + GLFW 3.4 + OpenGL 3 backend.

* **Sources panel**: discovered producers (UDP) with connect buttons, manual
  `host:port`, connected sessions (status, events/s, drops, disconnect,
  "save on producer"), open `.svkt` / multiple files (each file stream becomes a
  process group), save session (all streams → one .svkt).
* **Timeline**: shared time axis across all processes; process groups stacked
  vertically (collapsible), each with frame-set rows, thread tracks, fiber tracks
  (grouped; optionally packed into shared rows when lifetimes don't overlap),
  counter plots. Zoom (wheel, around cursor), pan (drag / right-drag), range
  select for measurement, "follow live" mode, zoom-to-zone on double click.
  Per-process time offset adjustment.
* **Rendering**: per lane, binary search visible range; merge sub-pixel zones
  into collapsed blocks; draw text only when it fits; colors from loc color
  or hash of name. Draw list per frame bounded by screen pixels, not by
  event count. Must stay interactive (≥ 60 fps target) with ≥ 10 M zones.
* **Flows**: arrows between bound zones for the hovered/selected zone's flows
  (also across processes); toggle to show all flows in view.
* **Details**: hover tooltip (name, duration, track, level, args, file:line);
  selection panel; statistics table per name (count, total, mean, min, max)
  with filter; message log with filter and click-to-jump; find zone by name.
* Ingestion of live data is time-sliced on the UI thread (bounded per frame).

## 5. Python client (`python/svkt`)

Pure Python ≥ 3.8, standard library only. Producer side of the protocol:
background server thread (TCP + UDP announce), ring = `collections.deque(maxlen)`
per tier (tiers + demotion like C++, simplified), `ticks = time.perf_counter_ns()`
with `ns_per_tick = 1`. API: `svkt.init(...)`, `with svkt.zone("name", **args)`,
`@svkt.traced` decorator, `svkt.instant`, `svkt.plot`, `svkt.message`,
`svkt.frame`, `svkt.flow_begin/step/end`, `svkt.new_flow_id()`, `svkt.save()`,
`svkt.export_chrome_json()`. Depth tracked with `contextvars`; each asyncio task
gets its own fiber track automatically. Optional Flask/WSGI middleware helper
(no hard dependency). Interoperates with the C++ viewer/CLI.

## 6. Performance targets

* Static zone: ≤ ~25 ns enter+exit with TSC on a modern x86 (excluding
  rare demotion); no allocation; no syscalls.
* Zone with runtime name + 2 args: ≤ ~60 ns.
* Sustain ≥ 1 M zones/s per thread without the producer ever blocking; with a
  connected viewer on localhost, streaming should keep up at ≥ 1 M events/s.
* Viewer: interactive with ≥ 10 M zones loaded across ≥ 3 processes.
