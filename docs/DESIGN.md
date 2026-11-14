# SVKT — design

SVKT is a low-overhead, instrumentation-based tracing framework for latency
sensitive applications (e.g. industrial computer vision). Goals, in priority order:

1. **Never stall the traced application** while collecting. No heap allocation,
   no syscalls, no I/O and only short, bounded critical sections on the hot path.
   Slow work (allocation, file/network I/O) happens at init, on the server thread,
   or during explicit save/export.
2. Always-on **ring-buffer-style** recording (shared chunk pool, oldest data recycled) with on-demand save of whatever is retained.
3. **Multi-tier retention**: detailed short-term history + less detailed long-term history.
4. **Live streaming** to a GUI over TCP, Tracy-style, from **several processes at once**,
   displayed on one shared timeline.
5. Viewer scales to **tens of millions** of events.
6. Windows + Linux. Language-agnostic wire protocol (C++ and pure-Python clients in v1).
7. Chrome-tracing-style runtime names + key/value args, program-flow arrows across
   threads/processes, coroutine support.
8. Interoperability where cheap: Chrome Trace Event JSON export (Perfetto UI /
   chrome://tracing).

Normative protocol: `docs/PROTOCOL.md`. This document describes the components.

## Repository layout

```
CMakeLists.txt              top-level; options SVKT_BUILD_{VIEWER,TOOLS,TESTS,EXAMPLES,BENCH}, SVKT_ONLY
docs/PROTOCOL.md            normative wire/file format
docs/DESIGN.md              this file
src/common/svkt/protocol.hpp  wire constants + Writer/Reader + flow id fn (shared, header-only)
include/svkt/svkt.hpp       public C++ instrumentation API (macros + classes)
include/svkt/coro.hpp       C++20 coroutine helpers (fiber tracks)
include/svkt/svkt_c.h       C API for bindings
src/client/                 instrumentation library (static library target: svkt, alias svkt::svkt)
src/reader/                 decoding, connections, discovery, trace model, Chrome export (svkt_reader)
tools/cli/                  `svkt` CLI: discover / capture / convert / info / gen
viewer/                     Dear ImGui + GLFW + OpenGL3 viewer (svkt_viewer)
python/svkt/                pure-Python producer client (+ python/tests, python/examples)
examples/                   C++ example apps (CV pipeline sim, coroutines, multi-process)
tests/{client,reader,integration}/  doctest-based tests registered with ctest
bench/                      overhead micro-benchmarks
docker/                     Linux build/test container + CI script
```

C++20 everywhere. Third-party via FetchContent pinned tags: doctest 2.4.11,
imgui v1.91.5, glfw 3.4. The instrumentation library has **no** dependencies
beyond the OS (ws2_32 on Windows, pthread on Linux) and is built as a **static**
library by default (avoids general-dynamic TLS costs).

---

## 1. Instrumentation library (`svkt`)

### 1.1 Public API (include/svkt/svkt.hpp)

```cpp
namespace svkt {
enum class Level : uint8_t { Detail = 0, Normal = 1, Important = 2, Critical = 3 };

struct TierConfig { uint64_t bytes; Level min_level; };   // shared budget of the tier (multiple of chunk_size)

struct Config {
    std::string process_name;                 // default: executable name
    uint32_t chunk_size = 32 * 1024;          // all trace memory is one pool of chunks of this size
    std::vector<TierConfig> tiers = {         // SHARED by all threads; tier 0 receives everything ≥ min_level
        {64ull << 20, Level::Detail},         // short term, full detail
        {16ull << 20, Level::Normal},         // medium term
        {8ull << 20, Level::Important}};      // long term
    uint32_t reserve_chunks = 16;             // server thread keeps this many free chunks (background demotion)
    uint32_t max_threads = 1024;              // fixed-size thread metadata table (no per-thread buffers)
    uint32_t max_fibers = 4096;               // fixed-size fiber metadata table
    bool     lock_memory = false;             // VirtualLock / mlock the chunk pool
    bool     enable_server = true;
    std::string bind_address = "0.0.0.0";
    uint16_t port = 47474;                    // tries port..port+port_range-1; 0 = ephemeral (tests)
    uint16_t port_range = 16;
    bool     enable_discovery = true;         // multicast announce + local registry file
    uint32_t stream_interval_ms = 2;          // streamer poll period
    bool     use_tsc = true;                  // rdtsc when an invariant TSC is available
    bool     allow_remote_save = true;        // SaveRequest from loopback peers
    bool     allow_remote_save_from_network = false;  // SaveRequest from non-loopback peers
    std::string save_directory;               // default: <temp>/svkt
    uint32_t save_max_files = 50;
    uint64_t save_max_bytes = 2ull << 30;
    Level    min_level = Level::Detail;       // runtime recording filter
};

bool init(const Config& cfg = {});
void shutdown();                     // stops server thread; memory is never freed (safe w.r.t. late events)
bool is_active();
void set_min_level(Level);
void set_thread_name(std::string_view);
void register_thread(std::string_view name = {});   // optional: claim thread slot + chunk now

// Snapshot of all retained data (all tiers, all threads, open zones, clock log).
// Runs on the calling thread; may be slow; never blocks application threads beyond
// the per-buffer chunk-copy critical sections.
bool save(const char* path);                // native .svkt
bool export_chrome_json(const char* path);  // Chrome Trace Event JSON (PROTOCOL §9)
uint64_t new_flow_id();                     // PROTOCOL §5.4
uint64_t now_ticks();

struct Stats { uint64_t events_written, events_demoted, events_discarded, events_streamed,
               events_dropped_stream, events_dropped_no_chunk, events_dropped_reentrant;
               uint64_t chunks_total, chunks_free;
               uint32_t threads, fibers; bool client_connected; uint16_t port; bool memory_locked; };
Stats stats();
}
```

Macros (compile to nothing when `SVKT_ENABLED` is 0; `SVKT_MIN_COMPILE_LEVEL`
strips lower-level zones at compile time). Each macro call site defines a
`static constinit svkt::SourceLoc` (name, function, file, line, color, level and an
`std::atomic<uint32_t> id{0}`); the first execution registers it (slow path: short
mutex, strings copied into a preallocated arena); afterwards one relaxed load.

| Macro | Purpose |
|-------|---------|
| `SVKT_ZONE("name")`, `SVKT_ZONE_L("name", level)`, `SVKT_ZONE_C("name", level, 0xRRGGBB)` | static-named scoped zone (light object, no payload buffer) |
| `SVKT_FUNCTION()`, `SVKT_FUNCTION_L(level)` | zone named after the enclosing function |
| `SVKT_ZONE_DYN(name_sv)`, `SVKT_ZONE_DYN_L(name_sv, level)` | runtime-named zone |
| `SVKT_ZONE_NAMED(var, "name")`, `SVKT_ZONE_NAMED_L(var, "name", level)`, `SVKT_ZONE_NAMED_DYN(var, name_sv)` | zone bound to a variable for `var.arg(k, v)`, `var.name(sv)`, `var.flow_begin/step/end(id)` |
| `SVKT_ZONE_ARGS("name", "k1", v1, "k2", v2, ...)` | zone with args at begin |
| `SVKT_INSTANT("name")`, `SVKT_INSTANT_L`, `SVKT_INSTANT_ARGS("name", "k", v, ...)` | point event |
| `SVKT_PLOT("name", value)`, `SVKT_PLOT_DYN(name_sv, value)` | counter sample |
| `SVKT_MESSAGE(level, "text")`, `SVKT_MESSAGEF(level, fmt, ...)` | log message (snprintf into a stack buffer, ≤ 4096 bytes... truncated to payload limit) |
| `SVKT_FRAME("camera0")` | frame boundary on a named frame set |
| `SVKT_FLOW_BEGIN(id)`, `SVKT_FLOW_STEP(id)`, `SVKT_FLOW_END(id)` | standalone flow point bound to the innermost zone of the current context |
| `SVKT_THREAD_NAME("name")` | name the current thread |
| `SVKT_FIBER_ZONE(fiber, "name")`, `SVKT_FIBER_ZONE_NAMED(var, fiber, "name")` | zone recorded on an explicit fiber track (coroutines; see 1.8) |

Args: `zone.arg(key, value)` — key is any string (copied into the payload; the
server interns it), value is any integer, floating point, bool, or string-like
(copied). Nothing in trace memory is a pointer (so unloading a plugin DLL/.so can never
make the streamer dereference freed memory).

Typical "post a task" flow:

```cpp
// producer thread
{ SVKT_ZONE_NAMED(z, "enqueue"); uint64_t fid = svkt::new_flow_id(); z.flow_begin(fid); queue.push({img, fid}); }
// worker thread (or another process: send fid in the IPC message)
{ SVKT_ZONE_NAMED(z, "process"); z.flow_end(task.fid).arg("image_id", task.img.id); ... }
```

### 1.2 Shared chunk pool, threads, registry

Memory model (similar to Perfetto's shared-memory buffer / LTTng sub-buffers):

* At `init()` the library allocates **one pool** of `sum(tiers.bytes) + reserve`
  bytes, split into chunks of `chunk_size`, write-touches every page (optionally
  `VirtualLock`/`mlock`). No further allocation of trace memory ever happens.
* Each tier is a **FIFO of chunks** with a byte budget. Tier 0 is fed by
  application threads; tier k+1 is fed by demotion out of tier k.
* Per-thread state is tiny: a slot in a fixed-size **thread table** (`max_threads`
  entries: track id, OS tid, `char name[64]`, per-thread counters, record `seq`
  counter, thread track context = depth counter + open-zone stack) plus a pointer to
  the thread's **current tier-0 chunk**. Idle threads therefore cost at most one
  partially filled chunk; busy threads simply consume more chunks — memory follows
  activity.
* `thread_local` state is a **trivially constructible/destructible** pointer +
  state enum `{uninit, active, dead}`. First event on a thread: claim a thread-table
  slot and a free chunk (short global lock, no allocation). Thread exit is detected
  with `pthread_key_create` destructor (Linux) / `FlsAlloc` callback (Windows),
  registered on first use: the current chunk is closed (pushed onto the tier-0
  FIFO, keeping its data), the table slot is marked exited (kept until its records
  are gone so names resolve; then reusable with a new track id), state = `dead`:
  later instrumentation on that thread (e.g. in thread_local destructors) is a no-op.
* Global state is allocated once and **never destroyed** (no static destructor
  races with detached threads at exit). `shutdown()` / an `atexit` handler stop the
  server thread.

### 1.3 Chunks and records

* **Chunk header**: owner thread slot, tier, state (writing / closed / pinned
  reader count / free), `std::atomic<uint32_t> committed` (bytes), first/last
  timestamps, completion sequence (FIFO order).
* **Hot path (no lock)**: the owning thread appends a variable-length record at
  `committed`, then publishes with `committed.store(new, release)` (a plain store on
  x86). Records never span chunks. Only the owner writes a chunk while it is
  `writing`; nobody overwrites a chunk while a reader has it pinned. Readers copy
  `[0, committed.load(acquire))` — consistent by construction, no torn records.
* **Chunk switch (short global lock)**: when the record doesn't fit, the thread
  takes the global mutex, closes its chunk (append to tier-0 FIFO) and pops a free
  chunk from the reserve — O(1), no allocation, no syscalls, held for well under a
  microsecond. If the reserve is empty (burst faster than the server thread refills)
  the thread recycles the oldest unpinned tier-0 chunk itself (demotion, 1.5) —
  bounded work (one chunk, µs), never ms. If nothing can be recycled (pathological)
  the event is dropped and counted.
* **Reentrancy**: a per-thread `in_write` flag (with signal fence) guards record
  appends; a re-entrant call (signal handler, APC) drops its event
  (`events_dropped_reentrant`).
* **Record** (variable length, 8-byte aligned): `u16 size` · `u8 kind` · `u8 level`
  · `u16 flags` · `u16 depth` · `u32 seq` (per-thread record sequence number,
  preserved through demotion) · `u32 loc_id` · track (omitted when it is the owning
  thread's own track, flagged) · timestamps / counter value / flow id · payload.
  A static zone is ~32–40 bytes.
* **Payload** (runtime name, args, flows, message text) is encoded in a compact TLV
  form close to the wire encoding (strings inline, no pointers). The per-record
  payload limit is the in-object buffer size of `ZoneEx` (see 1.4); messages up to
  1 KiB. Excess is truncated and flagged `TRUNCATED`.

### 1.4 Zones

* Recorded **once, at scope end**, as a complete record (t_begin, t_end, depth).
  No dangling begin/end halves after chunk recycling.
* `svkt::Zone` (static name, used by `SVKT_ZONE`, `SVKT_FUNCTION`): stores loc id,
  t_begin, context pointer, depth — no payload buffer.
* `svkt::ZoneEx` (used by `_NAMED`, `_DYN`, `_ARGS`): additionally a fixed inline
  payload buffer (256 bytes, uninitialized; mark with `[[gnu::uninitialized]]` /
  `__declspec(no_init_all)` where available). That buffer size is the per-zone
  payload limit.
* **Context and depth rules**:
  * At begin the zone captures the current context (thread context, or the fiber
    context entered on this thread) and `depth = ctx->depth++`, and writes the
    open-zone stack entry `ctx->open[depth] = {loc_id, t_begin, level}`.
  * At end: if the zone ends on a thread that is allowed to mutate `ctx` (the owning
    thread for a thread context; the thread currently holding the fiber) it restores
    `ctx->depth = depth` (**assignment**, so non-LIFO ends self-heal) and writes the
    record on `ctx`'s track. Otherwise (thread-context zone that crossed a `co_await`
    and ended elsewhere) it does **not** touch `ctx`, and writes the record into the
    current thread's chunk on the original track with flag `CROSS_CONTEXT`.
  * Rule (documented): a thread-context zone must not stay alive across `co_await`;
    use fiber zones (1.8).
* **Open zones**: each context keeps a fixed open-zone stack (64 entries;
  deeper zones are not tracked as open). It is read by snapshots and by the streamer
  (≈10 Hz) under the context's lock/seq-check and emitted as `OpenZone` records with
  the static loc name. This makes hung zones and long-running outer loops visible
  in saves and live view.

### 1.5 Multi-tier demotion

Recycling a chunk from tier *k* (when tier *k* exceeds its budget or the free
reserve is low) **demotes** it: every record with level ≥ `tiers[k+1].min_level`
is appended to tier *k+1*'s current "demotion chunk" (a per-tier chunk guarded by a
per-tier mutex); if that tier is over budget, its oldest chunk is recycled the
same way — cascading. Records that don't qualify for any further tier are discarded
(`events_discarded`; per thread and tier, first/last timestamps and discard counts
are kept for `TierCoverage`). The last tier simply drops its oldest chunk.

* Normally the **server thread** does this in the background, keeping
  `reserve_chunks` free chunks, so application threads almost never demote.
* The recycler takes the oldest **unpinned** closed chunk (readers pin chunks while
  copying); work per chunk is bounded (scan ≤ chunk_size bytes, copy qualifying
  records) and the global mutex is not held while scanning/copying.

Result: tier 0 = most recent, full detail, shared by all threads; tier 1 = older
Normal+; tier 2 = oldest Important+. Per thread, the tiers are (nearly)
time-disjoint. Snapshots emit `TierCoverage` so the viewer can show "Normal+ only
before t".

### 1.6 Timestamps and clock log

* Ticks: `rdtsc` if invariant TSC (CPUID 0x80000007 EDX bit 8) and `use_tsc`;
  else the monotonic clock in ns. Monotonic clock: QPC (exact integer ns formula)
  on Windows, `clock_gettime(CLOCK_MONOTONIC)` on Linux (PROTOCOL §2.1).
* `ns_per_tick` calibrated at init (≈ 20–50 ms, bracketed reads).
* **Clock log** (PROTOCOL §2.2): the init sample + one sample per second for the
  last 60 s + one per minute in a 1024-entry ring; maintained by the server thread
  whether or not a consumer is connected; small mutex. Every connect and every
  saved file includes the full log.
* `clock_domain_id`: Linux boot_id; Windows MachineGuid + boot time.

### 1.7 Streaming server

One background thread (`svkt-server`); a second worker thread executes saves /
exports so they never stall streaming.

* Binds TCP (Windows `SO_EXCLUSIVEADDRUSE`; port probing over `port_range`;
  `port = 0` → ephemeral for tests), multicast announcements every 1 s + registry
  file (PROTOCOL §7), keeps the free-chunk reserve filled (background demotion),
  records clock samples.
* Accepts one consumer (busy/replace rules, heartbeat timeout, non-blocking sends
  with progress deadline, keepalive — PROTOCOL §3).
* On connect: Hello, clock log, HistoryBegin, TierCoverage, then all chunks of
  tier N-1 … 0 plus every thread's current (partial) chunk — each pinned, copied
  (up to `committed`), unpinned — open zones, HistoryEnd. It remembers, per thread,
  the last sent `seq`, and per chunk how far it has been streamed.
* Live loop every `stream_interval_ms`: reads newly committed bytes of current
  chunks and chunks closed since the last pass (FIFO completion sequence). Per
  thread, records with `seq` ≤ cursor are skipped. If a chunk was recycled before it
  was streamed (slow consumer), records with `seq > cursor` are recovered from the
  tiers they were demoted into, and only truly lost records are reported in
  `Dropped` (count from seq gaps, with time range). Converts records to wire
  records: assigns StringDef ids for runtime
  names/keys (bounded intern table, e.g. 64k entries / 8 MiB, cleared when full),
  SourceLocDef for loc ids, TrackDef for new threads/fibers (from the registry /
  fiber table — not from trace memory). Splits `Events` at ~256 KiB.
* Every 1 s: ClockSync; ≈10 Hz: OpenZone sets for tracks whose open stack changed.
* Handles Ping (Pong), SaveRequest (forward to save worker; producer-generated
  name, exclusive create, quota, rate limit), SetStreamLevel (connection-scoped
  streaming filter), Bye.
* Application threads never block on the network; a slow consumer only causes
  chunks to be recycled before they are streamed → `Dropped`.

### 1.8 Fibers / coroutines (include/svkt/coro.hpp)

**Baseline (works with any coroutine library — asio, cppcoro, folly, custom):**

* `svkt::Fiber f{"conn 17"};` — a virtual track. Construction allocates a track id
  from per-thread id blocks (no shared counter on the hot path) and writes
  `{track_id, name (copied, ≤ 47 chars), parent_track, t_create, alive}` into a
  **process-wide fixed-size fiber table** (slot = id mod N; short mutex or
  seqlock; no allocation). Destruction marks it ended (TrackEnd). Fiber metadata is
  **never** stored in trace memory; the streamer/snapshot emit TrackDef lazily the
  first time a record references a fiber (fallback name `"fiber <id>"` if the table
  slot was reused).
* The `Fiber` object owns its own context (depth counter, open-zone stack).
  `SVKT_FIBER_ZONE(f, "read")` records on f's track using f's depth and never
  touches TLS — correct across any suspension and thread hop. Declare the Fiber as
  a local in the coroutine body (it lives in the coroutine frame).
* A fiber may be entered by at most one thread at a time (atomic owner CAS); a
  concurrent second entrant records on its own thread track instead.

**Optional automatic mode (for coroutine types you own):**

* `svkt::coro::TracedPromise<Derived>` mixin: holds a `Fiber`; implements
  `await_transform` (wraps **every** awaited expression), and wraps the awaiters of
  `initial_suspend`, `yield_value` and `final_suspend`, so the fiber is entered on
  every resumption and left at every suspension. While entered, ordinary
  `SVKT_ZONE`s inside the coroutine (and synchronous callees) record on the fiber.
* Leave protocol in the wrapper's `await_suspend` (normative): (1) record the
  FiberSlice end / suspend time, restore the thread's previous context from the
  **TLS context stack**, release fiber ownership, copy anything needed into locals;
  (2) only then call the inner `await_suspend(h)` and return its result unchanged;
  (3) never touch `*this`, the promise or the frame afterwards (another thread may
  have resumed and destroyed it); (4) re-enter only in `await_resume`; (5) if the
  inner `await_suspend` throws, re-enter and rethrow.
* `svkt::FiberScope` (manual enter/leave RAII) keeps the previous-context stack in
  TLS, asserts it is destroyed on the same thread, and must not span `co_await`.
* Entering a fiber pushes a slice on the OS thread (depth = the thread's current
  depth; the thread depth counter is incremented while inside); leaving records
  `FiberSlice{fiber, depth, t_enter, t_leave}` on the thread track.
* Waker flows: `svkt::coro::note_wake(Fiber&)` — executors call it when posting a
  coroutine handle; it records a flow begin in the poster's current zone and stores
  the id in the fiber; the next resume records the matching flow end on the fiber.
* Example: a small thread-pool scheduler + task type hopping threads, plus an
  example using explicit fibers with a foreign-style task type.

### 1.9 Counters, statistics, flow ids

All counters are per thread-table slot, written by the owner, summed by `stats()`.
`new_flow_id()` uses PROTOCOL §5.4 with `counter = (thread_slot << 40) | ++local`.

### 1.10 C API (include/svkt/svkt_c.h)

Plain C mirroring the API: `svkt_init` (config struct), `svkt_shutdown`,
`svkt_loc_register(name, function, file, line, color, level)` → `uint32_t` loc id
(copied/interned once), zone begin/end via a caller-held `svkt_zone_ctx`, runtime
name/args setters, instant/plot/message/frame/flow, fibers (`svkt_fiber_create`,
`svkt_fiber_zone_begin`…), `svkt_save`, `svkt_export_chrome_json`,
`svkt_new_flow_id`. Intended for ctypes/cffi/P-Invoke bindings.

---

## 2. Reader library (`svkt_reader`)

Used by the viewer and CLI; no GUI dependency.

* `StreamDecoder` — incremental framing over arbitrary byte chunks; typed decoding
  of every message and record kind; skips unknown types/kinds/arg types; tolerates
  truncation; never crashes on malformed input (fuzz-style tests).
* `FileReader` / `FileWriter` — multi-stream `.svkt` container.
* `Connection` — TCP client: connect, handshake, receive thread → decoder; sends
  Ping every 1 s (heartbeat + offset estimation, min-RTT), SaveRequest,
  SetStreamLevel, Bye. Hands decoded batches to the model through a **bounded**
  queue: when full, the network thread stops reading the socket, so TCP backpressure
  makes the producer lap and report `Dropped` (the correct overload path).
* `Discovery` — multicast listener + local registry scanner; dedupe by instance_id.
* `TraceModel`:
  * per stream (process instance): Hello, clock log + piecewise mapping, alignment
    (method, offset, rtt; PROTOCOL §2.3), user offset, string/loc tables, tracks.
    Reconnecting to the same `instance_id` merges into the existing stream.
  * Stored times are **stream-local monotonic ns (int64)**; the per-stream offset
    is applied at query/render time.
  * per track: zone lanes per depth stored in **chunked** storage (blocks of e.g.
    16K zones, each block with min_begin / max_end), sorted by begin. Between
    HistoryBegin and HistoryEnd append unsorted and sort/merge once at HistoryEnd;
    live: append fast path, small per-lane "late" buffer merged once per frame.
    Exact duplicates (depth, begin, end, loc, name) are dropped; a zone that
    overlaps a neighbour at the same depth goes to an **overflow lane** (enforces the
    non-overlap invariant instead of trusting producers). CROSS_CONTEXT zones go to
    the overflow lane.
  * compact zone: `{int64 begin, int64 end, u32 name (global interned string id),
    u32 loc, u32 payload_ref (args/flows; 0 = none), u8 level, u8 flags}`;
    args/flows in a per-stream arena.
  * open zones per track (provisional, replaced per OpenZone set / by real Zones).
  * FiberSlices stored as zones in the OS-thread track's lanes (with fiber link).
  * instants, messages, frames: chunked arrays; counters: per series with a
    min/max/count summary pyramid (blocks of 64 and 4096 samples) for LOD.
  * flows: flat append-only array `{flow_id, t, track, depth, phase, bound_zone?}`
    + open-addressing map `flow_id → first index` with intrusive next links; binding
    lazily at query time (PROTOCOL §5.4).
  * TierCoverage and Dropped ranges per thread (for shading).
  * Per-name statistics computed over a requested time range (visible or
    selected), keyed by name text; a background-friendly incremental global table
    is a convenience, not authoritative.
  * Memory budget (configurable): when exceeded during live capture, evict whole
    oldest chunks below a level threshold first (mirrors producer tiers), then oldest.
  * LOD helpers: `visible_range(lane, t0, t1)` via binary search over blocks then
    within block; iteration that merges zones narrower than a ns-per-pixel threshold
    into collapsed runs by jumping with binary search (O(pixels · log n)).
* `ChromeJsonExporter` — model → Trace Event JSON per PROTOCOL §9; streaming
  writer (no DOM).

## 3. CLI (`svkt`)

```
svkt discover [--seconds N]                        list producers (multicast + local registry)
svkt capture HOST[:PORT]... -o out.svkt [--seconds N]   multi-producer capture (Ctrl+C stops)
svkt convert in.svkt -o out.json                   Chrome Trace Event JSON
svkt info in.svkt                                  streams, tracks, counts, time span, alignment
svkt gen -o big.svkt --zones 10000000 [--streams 3] [--threads 8]   synthetic data (viewer perf)
```

## 4. Viewer (`svkt_viewer`)

Dear ImGui v1.91.5 + GLFW 3.4 + OpenGL 3 backend (imgui's own GL loader).

* **Sources panel**: discovered producers (connect buttons), manual `host:port`,
  connected sessions (status, events/s, drops, queue fill, alignment method/offset,
  disconnect, "save on producer"), open one or several `.svkt` files (each stream
  becomes a process group), save session (all streams + StreamAlignment → one .svkt).
* **Timeline**: shared time axis (consumer monotonic). Process groups stacked
  vertically (collapsible, reorderable), each with frame-set rows, thread tracks,
  fiber tracks (grouped; packed into a bounded number of rows by interval coloring
  of fiber lifetimes), counter plots. Zoom (wheel around cursor), pan (drag),
  range select (measurement + range statistics), "follow live", double-click to zoom
  to zone, per-process time offset adjustment. Shading of Dropped ranges and
  reduced-detail (TierCoverage) ranges. Open zones drawn extending to "now" / end of
  data with a distinct style.
* **Rendering**: per lane binary-search visible range, merge sub-pixel zones into
  collapsed blocks, text only when it fits, colors from loc color or name hash,
  counters/instants via pyramids. Work per frame bounded by pixels, not event count.
  Target ≥ 60 fps with ≥ 10 M zones across ≥ 3 processes.
* **Flows**: arrows for the hovered/selected zone's flows (also across processes);
  toggle "all flows in view".
* **Details**: hover tooltip (name, duration, track, level, args, flows, file:line);
  selection panel; statistics per name over visible/selected range with filter;
  message log with filter and click-to-jump; find zone by name.
* Ingestion of queued live data is time-sliced on the UI thread (budget per frame).
* `--selftest` (headless-friendly): generate synthetic data in memory, render N
  frames while sweeping zoom/pan, print frame-time percentiles, exit non-zero on
  failure. `--open file.svkt`, `--connect host:port` command-line options.

## 5. Python client (`python/svkt`)

Pure Python ≥ 3.8, standard library only. Producer side of the protocol: server
thread (TCP, heartbeat handling, Ping/Pong, SaveRequest, SetStreamLevel), multicast
announce + registry file, tiers as `collections.deque(maxlen)` with demotion on
eviction, clock log, `ticks = time.perf_counter_ns()` (`ns_per_tick = 1`). API:

```python
svkt.init(process_name=None, port=47474, ...)
with svkt.zone("name", level=svkt.NORMAL, **args) as z: z.arg("k", v); z.flow_begin(fid)
@svkt.traced / @svkt.traced("name")          # sync and async functions
svkt.instant / svkt.plot / svkt.message / svkt.frame
svkt.flow_begin/step/end(fid); svkt.new_flow_id()
svkt.save(path); svkt.export_chrome_json(path)
svkt.wsgi_middleware(app)                    # optional, e.g. Flask: app.wsgi_app = svkt.wsgi_middleware(app.wsgi_app)
```

Depth is tracked per execution context with `contextvars` storing
`(task_id, fiber_track, depth)`; if `task_id != id(asyncio.current_task())` it resets
to the current task's own fiber with depth 0 (child tasks don't inherit). Each
asyncio task gets its own fiber track; threads get thread tracks. Exceptions inside
zones are recorded as an arg (`"exception": "ValueError: ..."`).

## 6. Performance targets

* Static zone: ≤ ~25 ns enter+exit (TSC), no lock, no allocation, no syscalls.
* Zone with runtime name + 2 args: ≤ ~60 ns.
* Chunk switch (global mutex) ≈ once per ~1000 small events, < 1 µs; worst case
  (reserve exhausted → self-demotion of one chunk) bounded at tens of µs.
* Sustain ≥ 1 M zones/s per thread; localhost streaming keeps up with ≥ 1 M events/s.
* Memory: shared budget, no per-thread rings; an idle thread costs ≤ 1 chunk.
* Viewer: interactive (≥ 60 fps target) with ≥ 10 M zones across ≥ 3 processes.
