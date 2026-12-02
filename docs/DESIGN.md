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

Normative protocol: `docs/PROTOCOL.md`. This document describes the components; how to use
them is in `docs/USER_GUIDE.md`.

## Architecture

```
 application threads ──► shared chunk pool (tier 0 → demotion → tier 1 → tier 2)
        │ lock-free append into the thread's current chunk         ▲  service thread:
        ▼                                                          │  demotion, clock log
   svkt-server thread ── TCP (4 consumers, up to 64) ──► svkt_viewer / svkt capture
        │  history snapshot + live chunk tailing,                  (svkt_reader library:
        │  Dropped/recovery, ClockSync 10/s, OpenZone sets           decoder, connection,
        ├─ svkt-save thread: save()/SaveRequest → .svkt / JSON       model, LOD, export)
        └─ svkt-auth thread (only with authentication): consumer credential / key checks
```

* **Library** (`src/client`, target `svkt::svkt`): shared chunk pool with per-tier FIFOs,
  16-byte record headers with 40-bit per-thread sequence numbers (deduplication and gap
  detection through demotion), a fair-to-application-threads pool lock, background
  demotion, clock log (TSC with piecewise-linear mapping to the OS monotonic clock),
  streaming server with loss recovery from lower tiers, discovery, save worker (section 1).
* **Reader** (`src/reader`, target `svkt::reader`): incremental decoder, multi-stream
  `.svkt` files, TCP connection with bounded backpressure queue, discovery, the trace model
  (chunked per-depth lanes with block summaries, LOD iteration, flows, statistics, memory
  budget), Chrome JSON exporter (section 2).
* **Viewer** (`viewer/`, section 4), **CLI** (`tools/cli`, section 3), **Python client**
  (`python/`, section 5), examples, benchmarks and tests.

## Repository layout

```
CMakeLists.txt              top-level; options SVKT_BUILD_{VIEWER,TOOLS,TESTS,EXAMPLES,BENCH}, SVKT_ONLY
docs/PROTOCOL.md            normative wire/file format
docs/DESIGN.md              this file
src/common/svkt/protocol.hpp  wire constants + Writer/Reader + flow id fn (shared, header-only)
src/common/svkt/func_name.hpp short function name of a signature (client coroutine names, viewer fiber groups)
src/common/svkt/auth.hpp    consumer authentication helpers (CSPRNG, SHA-512, Ed25519, OpenSSH key lines), in both libraries
third_party/monocypher/     vendored Monocypher 4.0.2 (Ed25519 + SHA-512), compiled as C++ in namespace svkt_mc
include/svkt/svkt.hpp       public C++ instrumentation API (macros + classes)
include/svkt/coro.hpp       C++20 coroutine helpers (fiber tracks)
include/svkt/svkt_c.h       C API for bindings
include/svkt/version.h      library version macros (C and C++; included by svkt.hpp and svkt_c.h)
src/client/                 instrumentation library (static library target: svkt, alias svkt::svkt)
src/reader/                 decoding, connections, discovery, trace model, Chrome export (svkt_reader)
tools/cli/                  `svkt` CLI: discover / capture / convert / info / gen
viewer/                     Dear ImGui + GLFW + OpenGL3 viewer (svkt_viewer)
python/svkt/                pure-Python producer client (+ python/tests, python/examples)
examples/                   C++ example apps (CV pipeline sim, coroutines, multi-process)
tests/{client,reader}/      GoogleTest unit/system tests registered with ctest (tests/common: shared helpers)
tests/integration/          end-to-end scenarios (run_integration.py + svkt_integration_check)
bench/                      overhead micro-benchmarks
docker/                     Linux build/test container + CI script
```

C++20 everywhere. Third-party via FetchContent, release archives pinned by SHA-256:
GoogleTest 1.18.0 (gtest and gtest_main, no gMock), imgui v1.91.5, glfw 3.4. One library is
vendored instead, because both libraries need it and an embedded build must not download
anything: Monocypher 4.0.2 in `third_party/monocypher` (Ed25519 and SHA-512 for the optional
consumer authentication, 1.7 "Authentication"). The instrumentation library has **no** dependencies
beyond the OS (ws2_32 on Windows, pthread on Linux; the Monocypher objects are compiled into it)
and is built as a **static** library by default (avoids general-dynamic TLS costs).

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
    std::string bind_address = "127.0.0.1";   // this machine only; "0.0.0.0" / an interface address = network (1.7)
    uint16_t port = 47474;                    // tries port..port+port_range-1; 0 = ephemeral (tests)
    uint16_t port_range = 16;
    bool     enable_discovery = true;         // local registry file
    bool     discovery_multicast = true;      // also announce by multicast, where the server listens
    uint32_t stream_interval_ms = 2;          // streamer poll period
    bool     use_tsc = true;                  // rdtsc when an invariant TSC is available
    bool     allow_remote_save = true;        // SaveRequest from loopback peers
    bool     allow_remote_save_from_network = false;  // SaveRequest from non-loopback peers
    // default: Windows %TEMP%/svkt; POSIX <TMPDIR or /tmp>/svkt-<euid> (created 0700, refused unless it is
    // a real directory owned by the user). A configured directory is used as-is.
    std::string save_directory;
    uint32_t save_max_files = 50;
    uint64_t save_max_bytes = 2ull << 30;
    Level    min_level = Level::Detail;       // runtime recording filter
    uint32_t metrics_interval_ms = 100;       // process metrics ("sys.*" counters, 1.11); 0 = off
    uint32_t metrics_important_ms = 1000;     // one sample this often at Important (long-term tier)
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

Macros (compile to no code when `SVKT_ENABLED` is 0; `SVKT_MIN_COMPILE_LEVEL`
strips lower-level zones at compile time; `svkt::coro::TracedPromise` compiles out
the same way, see 1.8). Explicit API objects (`svkt::Fiber`, `svkt::FiberScope`,
`svkt::AsyncZone`) and the functions stay functional when `SVKT_ENABLED` is 0. Each macro call site defines a
`static constinit svkt::SourceLoc` (name, function, file, line, color, level and an
`std::atomic<uint32_t> id{0}`); the first execution registers it (slow path: short
mutex, strings copied into a preallocated arena); afterwards one relaxed load.

Options and chained calls. A macro takes constant options after its name, any number in
any order, later ones winning: `svkt::Level` (default Normal), `svkt::Color{0xRRGGBB}` and,
for instants and messages, `svkt::Severity`; several combine with `|`
(`svkt::Level::Detail | svkt::Severity::Warning`). They are constant expressions because the
level decides compile-time stripping and the site's static location holds level and color.
Zones, instants and `SVKT_ASYNC_BEGIN` take chained calls that are part of the macro's
statement: `.args(k, v, ...)`, `.arg(k, v)`, `.name(runtime_name)`, `.flow_begin/step/end(id)`
and `.severity(sev)` (a run-time value is fine; the level is unchanged). A plot takes only
`.name(runtime_name)`. Names are string literals (or `static const char` arrays): they belong
to the site, cost nothing per event and are the fallback of a runtime name. A Warning or
Error instant or message without a level of its own gets Level::Critical (see Severity
below); an explicit level wins. A message's severity is a constant option; a run-time
severity goes through the C API (`svkt_message_sev`).

Argument evaluation is the same for both ways of compiling a macro out: nothing is
evaluated. With `SVKT_ENABLED` 0 the macros name their arguments only inside a discarded
`if constexpr (false)` statement or the never-evaluated operand of a conditional (the
chained calls of a zone bind to it). The arguments are still compiled, so locals used only
for tracing raise no unused-variable warning, but a variable declared only under
`#if SVKT_ENABLED` cannot appear in a macro. A `co_await` / `co_yield` in an argument
compiles and is skipped. (An unevaluated operand such as `sizeof` would reject
`co_await` and make clang warn `-Wunevaluated-expression` about side-effecting
arguments.) Zone variables are declared `[[maybe_unused]]` (clang warns about an unused
variable of the trivially destructible `NullZone`, the stand-in whose calls are all
no-ops). A function with internal linkage that is called only in tracing macros still needs
`[[maybe_unused]]` for clang with `SVKT_ENABLED` 0 (`-Wunneeded-internal-declaration`;
before, when the arguments were dropped, it was `-Wunused-function`).

A level-stripped macro (constant level below `SVKT_MIN_COMPILE_LEVEL`) evaluates nothing for
instants, messages, plots, frames, flows and `SVKT_ASYNC_BEGIN` (their chained calls
included), and not the fiber of `SVKT_FIBER_ZONE*`. The chained calls of a stripped
`SVKT_ZONE` / `SVKT_FUNCTION` / `SVKT_FIBER_ZONE` ARE evaluated: they are function
arguments of a `NullZone` call, nothing is recorded or encoded, like calls on a named zone.

When compiled in, every argument is evaluated whenever the statement runs, like a function
argument. The chained calls of a zone are evaluated before the zone begins (their cost is
not inside the zone; this is a change from the former macros, where the zone began first)
and are encoded only if the zone is active (not filtered by `set_min_level()`, library
initialized). An expensive name (`std::format`...) goes in the invocable form of `.name()`,
which is called only for an active zone. Member calls on a `SVKT_ZONE_NAMED` variable
(`z.arg(k, v)`) always evaluate their arguments: guard them with `if (z.active())` or pass
an invocable to `name()`.

The zone macros and the `_NAMED` ones name their locals after `__LINE__` (`svkt_zone_<line>`,
`svkt_fzone_<line>`, `<var>_loc`), so only one of them fits on a source line (two give a
redefinition error, nested ones a C4456 / `-Wshadow` warning). `__COUNTER__` would lift that
limit but gives different local names in different translation units for the same inline
function in a header, so the rule is documented next to the macros instead. The other macros
are single statements (safe as the body of an unbraced `if` / `else`; an instant keeps its
source location in the init-statement of an `if constexpr`, which is also why its
`__FUNCTION__` is the enclosing function's) and have no such limit.

A zone macro is a declaration that lasts to the end of the scope, so it cannot be the body of
an unbraced `if` / `else` / loop. The zone macros declare their source location first and the
zone variable after it: unbraced, the location alone becomes the sub-statement and the zone
variable names an undeclared location, so `if (x) SVKT_ZONE("a");` is a compile error instead
of a zone recorded whatever `x` is (with the `static_assert` first, as before, the `if`
guarded only the assertion). With `SVKT_ENABLED=0` such a line still compiles and does nothing.

| Macro | Purpose |
|-------|---------|
| `SVKT_ZONE("name"[, options])` + chained calls | scoped zone, e.g. `SVKT_ZONE("tile", svkt::Level::Detail, svkt::Color{0xff8000}).name(tile_name).args("id", id);` With no chained call it is the light zone (32 bytes, no payload) |
| `SVKT_FUNCTION([options])` + chained calls | the same, named after the enclosing function |
| `SVKT_ZONE_NAMED(var, "name"[, options])` | zone bound to a variable, for args that are only known later: `var.arg(k, v)`, `var.args(...)`, `var.name(sv)`, `var.flow_begin/step/end(id)`, `var.severity(svkt::Severity::Error)`; fixed 256-byte payload buffer, filled in call order, cut (`TRUNCATED`) when full |
| `SVKT_INSTANT("name"[, options])` + chained calls | point event |
| `SVKT_WARN("name"[, options])`, `SVKT_ERROR("name"[, options])` + chained calls | instant with severity Warning / Error, level Critical unless an option gives one |
| `SVKT_PLOT("name", value[, options])` + `.name(runtime_name)` | counter sample |
| `SVKT_MESSAGE(options, "text")`, `SVKT_MESSAGEF(options, fmt, ...)` | log message, e.g. `SVKT_MESSAGE(svkt::Severity::Warning, "retry")` or `svkt::Level::Detail \| svkt::Severity::Error`; text ≤ 1 KiB (1024 bytes; `MESSAGEF` formats into a stack buffer of that size), longer text is cut on a UTF-8 code point boundary and flagged `TRUNCATED`. The severity is a constant option; a run-time one goes through the C API (`svkt_message_sev`) |
| `SVKT_FRAME("camera0")` | frame boundary on a named frame set |
| `SVKT_FLOW_BEGIN(id[, "point name"])`, `SVKT_FLOW_STEP(...)`, `SVKT_FLOW_END(...)` | standalone flow point bound to the innermost zone of the current context; the optional name is a literal, shown next to the point |
| `SVKT_FIBER_ZONE(fiber, "name"[, options])` + chained calls, `SVKT_FIBER_ZONE_NAMED(var, fiber, "name"[, options])` | zone recorded on an explicit fiber track (coroutines; see 1.8) |
| `SVKT_ASYNC_BEGIN(az, "group"[, options])` + chained calls | begins `svkt::AsyncZone az`: a zone that is not a scope (a command, request, job), ended by `az.end()` on any thread; overlapping ones of a group get rows of their own (1.8 "Async zones"). `.name(sv)` sets the command's name |

`SVKT_THREAD_NAME` is gone: a thread is named with `svkt::set_thread_name`.

Args: `.arg(key, value)` / `.args(k1, v1, k2, v2, ...)` — key is any string (copied into the
payload; the server interns it), value is any integer, enum, floating point, bool, or
string-like (copied). Nothing in trace memory is a pointer (so unloading a plugin DLL/.so can never
make the streamer dereference freed memory).

Severity (`svkt::Severity { Info, Warning, Error }`, PROTOCOL 5.1) says what a record is; the
level says how long it is kept. They are separate because a warning that is thrown away by
tier demotion or a stream level filter is the record one looks for later: the `WARN` / `ERROR`
macros and `svkt::Severity` options therefore default to `Level::Critical`, but a level option
overrides that, and all level filters (`SVKT_MIN_COMPILE_LEVEL`, `set_min_level`, the stream level) apply unchanged,
so a frequent, unimportant warning can be given a low level. The severity is per record, not
per source location (a `LocationDef` has no field for it, and a message site or a zone may
report either): it is stored in the record's wire flags (bits 4–5), which demotion copies and
the encoder passes through like `TRUNCATED`. Info is 0, so ordinary records carry and
compute nothing: messages with a severity have entry points of their own
(`detail::message_sev`, `messagef_sev`; the existing ones are unchanged), and an instant's
severity travels in the flags argument of `detail::instant_x`.
Zones get theirs with the chained `.severity()` (also `SVKT_ZONE_NAMED` variables and
`AsyncZone`; in the payload flags, written with the zone's end; a `Severity` option on a zone
macro is rejected at compile time by a `static_assert`). The Chrome export appends
`,warning` / `,error` to the `cat` (PROTOCOL 9).

Typical "post a task" flow (the flow ids are known when the zone begins, so a chain does it):

```cpp
// producer thread
uint64_t fid = svkt::new_flow_id();
{ SVKT_ZONE("enqueue").flow_begin(fid); queue.push({img, fid}); }
// worker thread (or another process: send fid in the IPC message)
{ SVKT_ZONE("process").flow_end(task.fid).arg("image_id", task.img.id); ... }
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
  counter and its **seq floor** (the `seq` at the thread's last chunk close, 1.3 "Chunk
  switch"; 1.7 "History on connect" reads it), thread track context = depth counter +
  open-zone stack) plus a pointer to
  the thread's **current tier-0 chunk**. Idle threads therefore cost at most one
  partially filled chunk; busy threads simply consume more chunks — memory follows
  activity.
* `thread_local` state is a **trivially constructible/destructible** pointer +
  state enum `{uninit, active, dead}`. First event on a thread: claim a thread-table
  slot (a short pool-lock hold) and pop a free chunk from
  the lock-free free stack (no allocation by svkt; the thread-exit
  hook below (`pthread_setspecific` / `FlsSetValue`, first use per thread) can make
  libc / the OS allocate per-thread key / FLS storage once per thread (glibc for key
  indices >= 32), and reading the OS thread name costs one syscall
  (`prctl`/`pthread_getname_np` / `NtQueryInformationThread`) once per thread).
  **Attach and the pool lock.** By default every attach waits for the pool lock
  (`PoolMutex::lock()`: 50 µs of spinning, then it may park): the explicit
  `register_thread()` (and the internal `current_slot()` used by tests) and the
  implicit attach at a thread's first event, `Fiber` creation / entry and
  `new_flow_id`. A thread's first event is therefore never lost to lock contention, at
  the price of a rare wait (a descheduled holder) at that one event.
  The non-parking attach is an opt-in, internal run-time switch
  (`detail::g_attach_never_waits`, default off, read only in the attach slow path):
  with it on, the implicit attach spins at most 50 µs (`try_lock_until`, announced as a
  waiter); if the lock stays busy the attach fails, the event is counted in
  `events_dropped_no_chunk` (no `seq` is consumed: the thread has no track yet, so no
  `Dropped` range reports it) and the thread backs off like rule R2 (1.3: 0.2 ms
  doubling to 2 ms; inside the window each event makes one single `try_lock`, so the
  thread attaches as soon as the lock is free again). A `Fiber` created in such a
  window gets parent 0 and an id from the global counter. Why it is not the default
  (measured): threads that start together contend for the attach, and one preempted
  inside it makes the others time out; under 16x parallel test load 40 of 192 runs of
  `many short-lived threads` (test_api) lost whole threads (0 of 192 with the waiting
  attach), and under TSan `slow consumer` (test_server) lost 12-492 records per writer
  that the stream neither delivered nor reported as `Dropped` (6 of 6 runs; 0 of 3
  with the waiting attach).
  `~Fiber`'s attach (a thread that only destroys fibers) never parks, whatever the
  switch (1.8 invariant (3)); `register_thread()` always waits.
  `set_thread_name()` on a thread that has a slot likewise spins at most 50 µs; if the
  lock stays busy the rename is deferred (`ThreadSlot::name_pending`; the newest name
  is in the thread-local pending name) and applied at the thread's next chunk switch
  (one `try_lock`) or at its exit. The slot name is read only under the pool lock
  (track lookups, the graveyard), so it is never written without it; a deferred rename
  is never wrong data, only a late TrackDef re-send.
  Thread exit is detected
  with `pthread_key_create` destructor (Linux) / `FlsAlloc` callback (Windows),
  registered on first use: the current chunk is closed (pushed onto the closed list,
  which the next pool-lock holder moves into the tier-0 FIFO, keeping its data), the
  table slot is marked exited, state = `dead`:
  later instrumentation on that thread (e.g. in thread_local destructors) is a no-op.
  **Thread exit hand-off**: the exiting thread spins at most 50 µs for the pool lock and
  marks its slot itself (t_exit, pending rename, `state = Exited`, exited-slot queue,
  `slot_epoch++`, `active_threads--`). If the lock stays busy it never waits (no
  yielding, no parking: someone may be joining it; during process teardown the holder
  may have been killed): it writes its pending name (if any) into a hand-off field of
  its slot and pushes the slot index onto a lock-free list
  (`Global::fl.exit_pending_head`, next to the closed-list head, Treiber list through
  `ThreadSlot::exit_link`, release CAS; push only, the list is taken whole, so no ABA
  tag). The pool lock's acquire hook takes the list (one relaxed load when empty, then
  an acquire exchange) **before** it drains the closed list, and retires each slot
  exactly as the owner would have, in hand-off order. `t_exit` is always sampled under
  the pool lock, by the owner after it got the lock or by the holder that retires the
  handed-off slot (then later than the real exit by at most the time to the next
  acquisition): the streamer's rule "`t_exit <= hist_start` means the exit preceded the
  connection" (1.7) needs an exit stamped in a hold after the one that read
  `hist_start` to carry a later time (likewise the attach samples `t_create` under the
  lock, after any wait, for the rule "`t_create >= hist_start` means started after the
  history snapshot"). Sequence and why it is enough: owner's last record / `seq` →
  seq floor → closed-list push of its chunk → hand-off fields → release push ⟶ (acquire exchange in
  the next holder's hook) → closed-list drain (sees that chunk: it was pushed before) →
  `Exited` mark under the lock. So every pool-lock holder sees exactly what it saw with
  the owner-side mark: a slot is `Exited` only after the owner's last write and with
  its last chunk in the tier-0 FIFO (the streamer's exit scan relies on this, 1.7). Until
  the next acquisition (the service thread acquires at least once per pass, ≤ 16 ms)
  the slot reads `Active` to lock-free readers (snapshot open zones, `stats().threads`),
  which were already racy against exits. A slot on the list is never reused (reuse needs
  `Exited`), so it cannot be pushed twice. At DLL unload the thread-exit hook is removed
  and exits after `at_exit_handler` return early (`g_process_exiting`) before any of
  this; entries left on the list are freed with the slots (`release_global`) and never
  read. In a `fork()` child the next pool-lock acquisition retires inherited entries
  (their threads do not exist there); the child records nothing.
  Slot reuse (as implemented): never-used slots are taken first; exited slots are
  reused in FIFO order afterwards, and on reuse the old slot's metadata (track id,
  name, tid, final `seq`) moves to a graveyard ring of `4 × max_threads` (min 256)
  entries so records still in the tiers keep resolving their names, and the streamer
  still learns where the thread's records end (1.7 "Exited threads"; a burial counter
  lets it read the entries added since its last scan). Thread track id =
  `(generation << 20) | slot` (never reused). Fiber track id = `bit62 | async << 61 |
  (id mod 2^39) << 22 | fiber-table slot`, where slot `2^22-1` means "no table entry"
  (untracked fiber); `max_fibers` is clamped to `2^22-2`; fiber ids wrap after 2^39
  creations (static_asserts: slot + id bits fit in 61, the async bit is none of them).
  Bit 61 marks the fiber of an `svkt::AsyncZone` (1.8 "Async zones"): the TrackDef kind
  (Async or Fiber) is derived from the track id wherever the client has one (fiber-table
  entry, FiberEnd record, snapshot merge, the encoder's live caches), so no record or table
  layout carries it separately.
  Note: `FlsAlloc` callbacks are per Win32 fiber: they also fire when a fiber
  holding the value is deleted (`DeleteFiber`), on the deleting thread. The callback
  acts only on the calling thread's own slot (TLS match) and only if the thread is
  running the fiber it armed the hook on. Otherwise the owner re-arms the hook on its
  current fiber at its next chunk switch. A thread that exits while running another
  fiber than the one holding the hook (job systems: first event in a job fiber, exit
  on the scheduler fiber or after `ConvertFiberToThread`) is retired by a backstop: a
  `thread_local` guard armed on first use, whose destructor runs at every thread exit
  whatever fiber is running (and never for `DeleteFiber`); a thread already retired
  by the FLS callback ignores it.
* **Thread table full**: a thread that finds no free slot records nothing; each of
  its events is counted in `events_dropped_no_chunk`. It retries attaching (one
  pool-lock hold) only after some slot was released since its last try (a
  slot-release epoch), so the normal case stays O(1).
* Global state is allocated once and **never destroyed** while the library is
  loaded (no static destructor races with detached threads at exit). `shutdown()` /
  an `atexit` handler stop the server thread (with its save worker and, when
  authentication is on, its auth worker: 1.7 "Authentication", *Lifecycle*). `shutdown()` and the atexit handler
  may race; exactly one of them joins or detaches the service thread. Exception:
  when the library lives in a DLL / shared object, the atexit handler (run at module
  unload) frees the FLS index / pthread key so the OS never calls into the unloaded
  module; on Windows (`FreeLibrary`: no library thread can run then, `std::thread`
  pins the module) it also frees the pool, the tables and the server instances,
  provided the service and server threads are known to have finished. An executable
  never frees. Once the state is released, `Fiber`s, zones and coroutine frames
  destroyed later in the module's teardown (static containers of a job system or
  scheduler, an open `Zone` held by a static) are inert: they find no library state
  and never touch the freed tables, and the releasing thread is detached for good
  (`TlsDead`), so nothing in a later static destructor or atexit entry attaches again
  (`tests/client/test_dll_exit.cpp`, process exit and `shutdown()` + `FreeLibrary`).
* **One tracer per module**: `svkt` is a static library. Every module that links it
  (the executable and each plugin DLL / shared object) gets an independent tracer:
  its own pool, service thread, server port and instance id; zones do not nest
  across modules. To get a single tracer, link `svkt` into one module and route the
  instrumentation of the others through it.
* **POSIX `fork()`**: every library mutex a child can reach is either held across
  `fork()` (`pthread_atfork`) or never taken in the child, so a child never blocks on
  a lock held by another parent thread (`atfork_prepare` also takes the mutex of the
  application's system-info entries, which `set_system_info()` and every copy for a
  save or a consumer take, so both still work in the child). The server's status and details paths are
  lock-free, and in a forked child they report no server (port 0, not connected),
  because the child has no server thread.
  Tracing is disabled for good in the child: no service/server thread, the parent's
  instance id; `init()` returns false and instrumentation is a no-op.

### 1.3 Chunks and records

* **Chunk header** (one 64-byte cache line, `ChunkHdr`): `committed` (bytes), reader
  `pins`, `generation` (bumped on every recycle), `link` (free stack or closed list,
  never both), `state` (free / writing / closed / recycling ...), tier, levels present,
  FIFO `prev`/`next`, record count, `owner_track` (atomic: validated by listers, see
  below), completion sequence (FIFO order), first/last end time.
* **Internal FiberEnd record** (kind `0x40`, `rec::kRecFiberEnd`; never on the wire).
  Written by `~Fiber` into the destroying thread's own source when the fiber recorded
  anything (`levels_seen != 0`) and the library is running. Body (32 B): `t_end`,
  `fiber_track`, `parent_track`, `t_create`, then a NAME TLV (<= 47 B, cut at a UTF-8
  boundary). Its level is the highest level recorded on that fiber, so it survives
  demotion exactly as long as the fiber's own data of that level does. It is an
  ordinary record for `seq`, levels, demotion, coverage and `events_written` (+1 per
  fiber with records; one that could not be written at all is counted in
  `fiber_meta_lost`). The encoder turns it into TrackDef (name, parent, t_create) plus
  TrackEnd(t_end) and never forwards it as an event; Chrome JSON skips it.
* **Hot path (no lock)**: the owning thread appends a variable-length record at
  `committed`, then publishes with `committed.store(new, release)` (a plain store on
  x86). Records never span chunks. Only the owner writes a chunk while it is
  `writing`; nobody overwrites a chunk while a reader has it pinned. Readers copy
  `[0, committed.load(acquire))` — consistent by construction, no torn records.
* **Chunk switch (no lock in the common case)**: when the record does not fit, the
  thread closes its chunk by pushing it onto a lock-free **closed list** (a Treiber
  list through `ChunkHdr::link`), then un-publishes `ThreadSlot::chunk`, and pops a
  free chunk from the lock-free **free stack** (Treiber stack, 32-bit ABA tag in the
  head word; a wrap needs a popper suspended across 2^32 stack operations). It opens
  the chunk without the lock: `owner_track`, then `state = Writing` (release), then
  `ThreadSlot::chunk` (release). No lock, no syscall, no allocation: p50 well under 1 µs.
  Every pool-lock acquisition first runs an **acquire hook** that drains the closed
  list into the tier-0 FIFO in push order, so the FIFO order is the close order and
  every holder sees exactly the closes linearized before its acquisition. The drain is
  O(L), L = chunks closed since the previous acquisition (≤ chunk rate × (service
  period + service lag) ≤ pool size; `drain_max` records the longest), charged to
  whoever acquires first, an application thread included. A chunk closed empty and
  unpinned goes straight back to the free stack. Push-before-unpublish means a chunk
  is never in neither place (no silent hole for a fiber that migrated); the resulting
  window in which a slot still names a chunk that was drained, recycled and re-opened
  by another writer is made harmless by **validated listing**: snapshot and streamer
  list a slot's chunk only if (loaded in this order) `slot.chunk` (acquire) → `state ==
  Writing` (acquire) → `owner_track ==` the slot's track; listers test the generation
  before reading other fields of a chunk that may have left its FIFO, and `pin_chunk`
  checks the generation under the lock (invariant G: a generation is bumped only under
  the pool lock, or by the chunk's exclusive owner, before it is pushed free).
  **Seq floor.** Right before the closed-list push the owner stores its `seq` (the seq of
  its last record; every record up to it was committed before) into
  `ThreadSlot::seq_floor` (release); attach resets it to 0 under the pool lock. Full
  order of a switch: last record committed → seq floor (release) → closed-list push
  (release CAS) → un-publish `slot.chunk` → pop → `owner_track` → `state = Writing` →
  `slot.chunk`. It costs one store per chunk switch (a `mov` on x86, one `stlr` on
  AArch64), nothing per record; no store on the no-chunk drop path (a floor that is low
  by trailing drops only makes those drops reported). Invariant for a reader that holds
  the pool lock and loads `F = seq_floor` (acquire): **(a)** every record of the thread
  with seq ≤ F was committed before the load, so a snapshot taken later finds it wherever
  it then is, or it left the retained history before or while that snapshot was taken
  (the snapshot's TierCoverage, read after its copies, accounts for it); **(b)** every
  record with seq > F is in the thread's writing chunk or in a chunk this hold's drain has
  not taken, so it gets a `close_seq` above `Global::close_seq` as read in this or any
  earlier hold. Proof of (b): if a chunk C' holding a record > F had been drained by this
  hold (or an earlier one), the store of its floor F' > F is sequenced before the push of
  C' (release CAS); pushes continue each other's release sequence and the drain's acquire
  exchange observed the push (as `drain_closed_locked` already relies on), so the load
  returns ≥ F'. Storing after the push instead breaks (b): an owner descheduled between
  push and store leaves a stale floor while its chunk is already drained, and the chunk's
  records would be reported lost if it is recycled before the snapshot. The streamer uses
  the floor as the cursor of a thread attached before the connection (1.7 "History on
  connect").
  **Self-recycle** happens only when the free stack is empty (a burst faster than the
  service thread refills): the thread takes the pool lock with `try_lock_until`, spinning
  at most 50 µs in total for this switch (`kAppLockSpinNs`), never parking, sleeping
  or yielding, and recycles the oldest unpinned tier-0 chunk itself: an O(1) move, or
  one demotion copy of at most 64 KiB of records (`kAppDemoteMaxBytes`; one copying
  step per switch; with larger chunk sizes such chunks are left to the service thread
  and the oldest chunk of the highest non-empty tier is dropped instead, counted in
  `events_discarded` / `chunks_dropped`). If its copy step needs the lock again and
  cannot get it, it gets one fresh 50 µs budget once per switch (so ≤ 100 µs of
  spinning per switch); a qualifying record lost mid-demotion is counted in
  `events_lost_demote` (also in `events_discarded`) and in the thread's `t_lost`.
  Application threads only ever *try* the per-tier demotion mutexes; if one is busy
  they drop the oldest chunk of the highest non-empty tier instead of waiting. If the
  pool lock cannot be had within the budget, or nothing can be recycled, the **event
  is dropped** (`events_dropped_no_chunk`, its sequence number consumed, so a live
  consumer gets a `Dropped` report; `switch_lock_timeouts`) and the thread **backs
  off** (rule R2): for 0.2 ms, doubling up to 2 ms on repeated failures, it does not
  spin for the lock. It still pops the free stack lock-free and makes **one single
  `try_lock`** per acquisition site (no spin); if that fails the event is dropped at
  once (`switch_backoff_drops`; such failed tries are not counted in
  `switch_lock_timeouts`), and a success ends the window, because the holder that made
  the spin fail has released the lock. So a descheduled lock holder cannot make every
  following event spin, and recording resumes as soon as the lock is free rather than
  when the window ends (dropping for the whole window lost up to 0.46 % of events
  under saturating 8-writer load where a brief holder had made one spin fail; with the
  single try at most 0.002 % on WSL and 0.06 % on Windows). A single try does not
  announce the thread as a waiter, so a bulk user in a run of short holds (the service
  thread demoting many chunks in one pass) can win most of them; the window then ends
  at its deadline as before, and the next switch spins announced (bulk users give
  way). Probably most residual drops above are of this kind (open item: a time-bounded
  "app in backoff" hint that bulk users honour like `app_waiting()`). Only after a
  switch inside the window has obtained the lock may its copy step use the one extra
  50 µs budget (a demotion already under way is not cut short). Bound per switch:
  ≤ 1 copy of ≤ 64 KiB, about 3 header scans of ≤ 64 KiB, O(tiers × 64) FIFO steps,
  the drain term O(L) and ≤ 100 µs of spinning; per backoff window at most one switch
  spins before it has obtained the lock. Overload therefore produces accounted drops,
  never stalls.
* **The global pool lock is a `PoolMutex`**, not a bare `std::mutex`. Measured under
  CPU oversubscription, waiting for an OS mutex costs milliseconds for three reasons: a
  holder preempted while holding it (tens of ms on a loaded machine), barging (a
  parked waiter that is woken loses the lock again and again to threads that never
  slept), and the wake-up itself (the unlocker's wake syscall hands its own CPU to the
  woken thread, preempting the waker). Hence:
  * Application threads never wait for the pool lock on the chunk-switch path (above:
    lock-free in the common case, `try_lock_until` with a spin budget otherwise).
    `set_thread_name` and thread exit spin at most 50 µs (`try_lock_until`) and then
    degrade (rename: deferred; exit: hand-off; see 1.2), and so does `~Fiber`'s attach
    (drop with backoff). The thread attach (`register_thread()`, `current_slot()` for
    tests, and by default the implicit attach at a thread's first event, `Fiber`
    creation / entry and `new_flow_id`: once per thread), `flush_current_thread` (tests)
    and `atfork_prepare` use `lock()`: announce as a waiter, pause-spin with `try_lock`
    for 50 µs, then park. The opt-in `detail::g_attach_never_waits` makes the implicit
    attach non-parking too (drop with backoff; 1.2 has why it is off by default).
  * **R1**: no thread ever parks in the kernel on the pool lock or a tier mutex in the
    bulk paths. Bulk users (service, snapshot, streamer, track lookups) take a
    `BulkLock` (`lock_bulk()`): while an application thread waits they do not take the
    lock (pause-spin, at most 100 µs), then spin with `try_lock` for 50 µs, then
    **sleep-poll** (`try_lock`, sleep 200 µs: the service thread's high-resolution
    timer, other threads `sleep_for`, about 0.25 ms on Linux and 1–15.6 ms on Windows,
    reached only when the holder has been off-CPU for > 150 µs). A snapshot that holds a
    tier mutex uses `lock_urgent()` (announces itself as a waiter so other bulk users
    give way, then spins and sleep-polls), and takes tier mutexes with `polite_lock()`
    (spin, then sleep-poll); application threads only ever `try_lock` tier mutexes.
    Consequence: every unlock by an application thread is a plain atomic release with
    no wake-up syscall, unless an attaching thread is parked in `lock()`.
  * Nobody yields in a loop: on Windows `SwitchToThread` hands the processor to any
    ready (e.g. CPU-bound application) thread for up to a whole quantum.
  * Fair acquisition does not bound hold time: bulk users walk FIFOs and tables in
    batches of at most a few hundred entries per hold and end a batch early when an
    application thread waits (`PoolMutex::app_waiting()`). Whether a demotion is still
    copying records is an O(1) counter (`recycles_in_flight`), not a scan of the chunk
    headers. (It is used only by the streamer's recovery postponement; the snapshot does
    not wait on it, see 1.5.)
* **Service thread**: refills the free stack and runs background demotion. Writers
  never wake it (no syscall on the switch path): a writer that finds the free stack
  below `reserve + headroom` only sets an atomic `svc_need` flag. The service polls on
  a high-resolution waitable timer (Windows; POSIX: a condition variable with timeout)
  with an adaptive period of 1–16 ms: 1 ms while `svc_need` is set, the free stack is
  below half its target, or the headroom is capped (below) while chunks are being
  used; doubling while idle; otherwise the time the writers need to use half the
  target at the last period's chunk rate **minus the worst wake-up lateness seen**
  (without that margin a late wake-up regularly found the free stack empty: a
  single writer at full rate self-recycled 1500–2650 chunks per 528 M events; now 0 per
  880 M events, Windows 2026-11-24, with the service on a CPU of its own: pinning the
  whole process to the writer's one CPU gives ~935 K). **Dynamic headroom**:
  from the peak chunk rate of the last ~10 s and the worst wake-up lateness seen, the
  service keeps `headroom = clamp(2 × peak rate × (16 ms + lateness) − reserve, 0,
  pool / 16)` extra free chunks, lent from tier 0's budget (tier 0's effective budget =
  budget − headroom, never below half), so bursts after idle periods rarely find the
  free stack empty; the history in tier 0 shortens by at most 1/16 of the pool while
  bursts are seen, total memory is unchanged. The service thread runs above normal
  priority (Windows `THREAD_PRIORITY_ABOVE_NORMAL`; Linux best effort `nice -5`,
  effective only with `CAP_SYS_NICE`; never a real-time class). `shutdown()` interrupts
  its wait at once (stop event / condition variable); a service thread detached by a
  stop that timed out is reused by the next `init()` rather than started twice.
  *Open item (STATUS 3):* because writers never wake the service, the first poll
  after an idle period can come up to 16 ms after a burst starts. After more than
  ~10 s of low rate the headroom target is 0 and the free stack sits at the reserve
  (16 chunks), so a burst above about 1 chunk/ms (~32 MB/s) makes application threads
  self-recycle until the service catches up (each a bounded switch, not a drop). With
  the headroom at its cap (pool / 16, 177 chunks at the defaults) the threshold is
  about 11 chunks/ms. Measured 2026-11-24 (after the CONC-2 fix, which had pinned the
  headroom at its cap for ~10 s after every `reset_slow_path_stats()`): `svkt_bench
  --quick`, 4 writers at full rate from a cold start, 0–675 self-recycles per run on
  Windows, 48–651 on Linux (Docker), 375–904 / 357–473 with a concurrent save;
  `svkt_tp5` 8 writers: 0–99 per 24 reps in 4 of 6 runs, 23–37 K in the other 2. A burst
  after a long idle period is not measured (no harness yet). Remedies, each a trade-off
  still open (STATUS decisions 2 / 4): a shorter idle period (more idle wake-ups), a larger reserve
  or headroom cap (shorter tier-0 history), or a wake-up from the writer (a syscall on
  the switch path, see above).
* **Reentrancy**: a per-thread `in_write` flag (with signal fence) guards record
  appends; a re-entrant call (signal handler, APC) drops its event
  (`events_dropped_reentrant`). The first use of a site registers its location under
  the location table's mutex (`loc_id_slow`, also `register_loc`, `coro_site`), before
  that guard: a thread-local flag (`tl_loc_reg`, `LocTableLock`) marks the thread while it
  holds the mutex, and a handler that interrupts the registration and uses a site of its
  own for the first time does not lock it again (not recursive: a hang) but records under
  the reserved location `<svkt: site first used in a signal handler>`, without caching
  it in the site (its next ordinary use registers it).
* **Record** (variable length, 8-byte aligned; `src/client/record.hpp`): 16-byte
  header `u16 size` · `u8 kind` · `u8 seq_hi` · `u16 flags` (wire flags in bits 0–7,
  among them the severity in bits 4–5; level in bits 8–9, `0x4000` HAS_SRC, `0x8000`
  HAS_TRACK) · `u16 depth` ·
  `u32 seq_lo` · `u32 loc_id`, then optional source slot / track (demoted records
  always carry both) · timestamps / counter value / flow id · payload. `seq` is a
  **40-bit** per-thread record sequence number (a 32-bit one would wrap after ~7 min
  at 10 M records/s), preserved through demotion; snapshots and the streamer
  deduplicate by (source, seq). A static zone is about 32 bytes.
* **Payload** (runtime name, args, flows, message text) is encoded in a compact TLV
  form close to the wire encoding (strings inline, no pointers). The per-record
  payload limit is the size of the zone's payload, fixed at compile time from its chained
  calls or, for `SVKT_ZONE_NAMED` and `AsyncZone`, 256 bytes (see 1.4); message text up to
  1 KiB (1024 bytes, C++ client; the Python client keeps up to the protocol's 4096
  bytes). Excess is truncated and flagged `TRUNCATED`. No payload exceeds
  `kMaxPayloadBytes` (32 KiB, `include/svkt/svkt.hpp`): a chain that needs more is a
  compile error, and `emit_w()` drops a larger one at run time (`events_dropped_no_chunk`,
  like a record larger than a chunk). The cap keeps every record within the u16 `size`
  of the record header (`rec::kMaxRecordSize`, also after demotion adds src + track) and
  its wire body within `proto::kMaxRecordBody`; checked by static_asserts in `core.cpp`.
  The check is on the fast path (one compare, folded away for constant payloads), not
  only at the chunk switch: a chunk larger than 64 KiB can have room for a record whose
  size does not fit 16 bits.

### 1.4 Zones

* Recorded **once, at scope end**, as a complete record (t_begin, t_end, depth).
  No dangling begin/end halves after chunk recycling.
* **One zone type, sized by the macro**: `svkt::detail::ZoneN<N>` holds the loc id,
  t_begin, context pointer and depth plus room for `N` payload bytes (uninitialized).
  `SVKT_ZONE` / `SVKT_FUNCTION` / `SVKT_FIBER_ZONE` compute `N` at compile time from the
  calls chained onto them: with none it is `ZoneN<0>` (32 bytes, no payload); numbers,
  flows and literal keys / values count exactly; the run-time strings of one call
  (`std::string`, `string_view`, `char*`, a char buffer, a runtime name) share a budget of
  256 bytes (`.args<1024>(...)` / `.name<B>(...)` set it for one call), filled in order
  and cut and flagged `TRUNCATED` when it runs out. The exact-size items of a call are
  reserved first, so a long string never pushes them out. That `N` is the per-zone
  payload limit (at most `kMaxPayloadBytes`, 32 KiB: static_assert in `Builder`). A zone that needs args known only later is declared with
  `SVKT_ZONE_NAMED` (and `SVKT_FIBER_ZONE_NAMED`): a `ZoneN<256>` whose calls write into
  the fixed buffer in call order. `svkt::AsyncZone` also holds a 256-byte one.
* **The chain** (`include/svkt/svkt.hpp`, `detail::Builder`, `detail::chain`). The chained
  calls encode nothing: each returns a `Builder` that holds references to its arguments
  (they live until the end of the macro's statement) and the payload size so far, a
  compile-time constant. A zone macro ends in `head ->* Builder<chain::Root>{}`; `.` binds
  tighter than `->*`, so the chain attaches to the `Builder` and `operator->*` receives the
  whole chain. It constructs the zone once, with `N` known, begins it in place
  (`zone_begin`) and then, only if the zone is active, encodes every item straight into the
  zone's buffer. An inactive zone (filtered, or the library not initialized) skips the
  encoding; the chained arguments themselves have been evaluated by then (see "Argument
  evaluation" above), except the invocable form of `.name()`.
  *Why this shape.* The first form of the prototype copied the zone state from one chain
  link to the next right after `zone_begin` (16-byte loads over 8-byte stores, and extra
  stack per link), which cost 5-20 ns per zone with args; collecting references and
  constructing once removes all copies between links. Three compiler traps were found on the
  way, all on the hot path: clang 18 did not inline the link constructor nor
  `std::apply`'s `__invoke_impl` (+8..+14 ns per zone with args at -O3), so the chain
  and its encoders are force-inlined (`SVKT_INL_`: `__forceinline` / `always_inline`) and
  the argument pack is expanded with an index sequence instead of `std::apply`; g++ fell back
  to fortified `__memcpy_chk` calls with run-time offsets when the encoder's cursor
  started from the zone's own `len` field (it assumed `zone_begin(&state)` could change it),
  so the cursor starts from a constant 0; the same happened when a literal's length
  depended on its last byte.
  Measured on an idle machine (MSVC 19.52 / g++ 13 / clang 18, ns, new minus the former
  macros): static zone +0.3 / +0.1 / +0.1 (within the A/A noise), zone + 2 numeric args
  -11.5 / -21.5 / -7.1, runtime name + 2 args -10.8 / -16.0 / -6.6, zone + 1 `std::string`
  arg -0.5 / -5.7 / -4.1. Stack per nesting level, zone + 2 numeric args: 416 -> 160, 432 ->
  128, 336 -> 112 bytes. (Details: HISTORY.md change log 2026-11-22.)
* **Instants** use the same chain with `InstantHead ->* Builder`, but as a single statement
  that records right away: the payload goes into a stack buffer sized by the chain and
  `instant_x` writes the record (no object outlives the statement).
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
    Its open-stack entry on the origin context is **marked** (a CAS of `t_begin` to
    `t_begin | 1 << 63`, which succeeds only if the entry still holds that zone):
    readers stop reporting it as open, and the owner pops marked entries off the top
    of its stack at its next zone begin (as the Python client's cross-context end
    does). Instants and flows the owner records before that next begin still see the
    old depth.
  * Rule (documented): a thread-context zone must not stay alive across `co_await`;
    use fiber zones (1.8).
* **Open zones**: each context keeps a fixed open-zone stack (64 entries;
  deeper zones are not tracked as open). It is read by snapshots and by the streamer
  (≈10 Hz) and emitted as `OpenZone` records with the static loc name. This makes
  hung zones and long-running outer loops visible in saves and live view. Each
  entry has its own seqlock (a version in bits 34–63 of its `loc_level` word, odd
  while being written): the reader validates the entries one by one from the bottom
  and stops at the first one that changed (the stack dropped below that depth
  meanwhile), so the outer zones of a busy deep stack are always reported however
  fast the inner zones churn. The context's own `seq` only covers owner resets.
  Fiber contexts: a writer claims an entry with a CAS (even → odd version).
  Concurrent `SVKT_FIBER_ZONE`s on one `Fiber` from several threads (a usage error)
  give an undefined depth, and a zone whose writer lost the claim is not reported
  as open, but the stack never becomes unreadable.

### 1.5 Multi-tier demotion

Recycling a chunk from tier *k* (when tier *k* exceeds its budget or the free
reserve is low) **demotes** it: every record with level ≥ `tiers[k+1].min_level`
is appended to tier *k+1*'s current "demotion chunk" (a per-tier chunk guarded by a
per-tier mutex); if that tier is over budget, its oldest chunk is recycled the
same way — cascading. Records that don't qualify for any further tier are discarded
(`events_discarded`; per thread and tier, first/last timestamps and discard counts
are kept for `TierCoverage`). The last tier simply drops its oldest chunk.

* Normally the **service thread** does this in the background, keeping
  `reserve_chunks` (plus the dynamic headroom, 1.3) free chunks, so application threads
  almost never demote; when they must, at most one copy of ≤ 64 KiB per chunk switch.
* Demotion (and moving whole) into tier *k+1* takes strictly the **head** of tier
  *k*'s FIFO, so every tier stays in time order. Readers pin chunks while copying;
  **nothing waits for a pin**. A pinned head may still be moved whole (bytes,
  generation and owner do not change). The service thread demotes or discards a
  pinned head at once (that only reads it): it unlinks the chunk, bumps its
  generation (no new pins) and parks it, bytes intact, in a **limbo list** until its
  pins drop to 0; limbo chunks are freed during later pool-lock holds (chunk
  allocation, service passes; O(concurrent readers)). Application threads skip a
  pinned head (fail, then fall back as in 1.3). A pure discard (no record qualifies)
  may skip a pinned head; such an out-of-order recycle is recorded per tier
  (`TierState::gap_seq`, `TierState::removed`). Work per chunk is bounded (scan ≤ chunk_size bytes, copy
  qualifying records) and the global mutex is not held while scanning/copying.
* An empty chunk is freed only if it is not pinned (checked under the pool lock,
  where pins are taken); a pinned empty chunk is closed into the FIFO like any other
  and recycled later at no cost.
* **Snapshots** (`take_snapshot()`, used by saves and by the streamer's history)
  read each tier *k ≥ 1* as one cut, in one hold of tier *k*'s mutex: a barrier for
  in-flight demotions, the FIFO listing plus the demotion chunk's identity, and a
  staleness decision. A copy taken before the cut (from tier *k−1*, or aged into tier *k*,
  below) whose source chunk had left tier *k−1* at the cut (recycled, listed in tier *k*'s
  FIFO with the copied generation, or moved whole past tier *k*; read in the same hold) is
  dropped (and un-deduplicated), so its records are taken from where they are at the cut.
  A copy taken from tier *k−1* is dropped so only if tier *k* removed chunks since before
  the copy (tier *k* may then have discarded records newer than the copy but older than
  the cut); otherwise all such copies are kept. Sources leave tier *k−1* head first, so
  the ones that left by the cut are its oldest; dropping only some of them (a chunk moved
  whole into tier *k* but not the older one demoted before it) would leave an older copy
  in tier *k−1* while a newer chunk's records sit in tier *k* only, where they can still
  vanish from the snapshot (failed copy, ageing, a later staleness decision): tier *k−1*'s
  range would span them. A copy aged into tier *k* is dropped whatever tier *k* removed: it
  stands in for records the copies of tier *k* skip as duplicates, so kept it could neither
  be aged at their real place when a tier-*k* chunk fails (they would vanish from the
  snapshot while the pool holds them) nor be re-checked at tier *k+1*'s cut (only copies
  taken from tier *k* are), and an older tier's range would span records a newer tier
  discarded. It holds only records that qualify for tier *k*; dropping it gives up records
  the pool no longer has only if its source was dropped without demotion or lost records
  mid-demotion, which is accounted (`t_lost`, pending recycles): an under-claim. (Not
  accounted per thread: a multi-source chunk larger than 64 KiB that an application thread
  drops, as for that drop itself; never with the default chunk size.) Recycling out of
  order (behind a pinned head) breaks the head-first order: kept copies of tier *k−1* older
  than a dropped one are aged instead (their sources are still in tier *k−1*), so tier
  *k−1* does not span the dropped one's records.
  Copied chunks that precede a
  recycled one (out-of-order recycle, failed copy) are **aged**: records that
  qualify for tier *k+1* are kept as tier *k+1* data, the rest are dropped (in the
  last tier all of them; `Snapshot::records_aged`). The threads' writing-chunk copies,
  taken before tier 0 is listed, are placed by where their chunk is at the listing: at its
  place when listed (aged with the chunks there); kept when it is still writing or closed
  after the listing (newer than everything listed); aged at once when it left tier 0
  before the listing (recycled, or moved whole into tier 1, while the thread's next chunks
  may have been demoted, losing their records below tier 1's level, and still newer ones
  are listed). Copies aged into tier *k ≥ 1* that survive tier *k*'s staleness decision had
  their source in tier *k−1* at the cut, so they are newer than everything listed and kept.
  Coverage ranges
  are computed from the chunks finally retained. So no tier has a silent hole. Residuals: a tier
  that turns over completely while the snapshot is still walking it (extreme rates
  only, e.g. ~20 M events/s from one thread through a 768 KiB last tier) can still
  leave a hole. A copy from tier *k−1* kept because tier *k* removed nothing also stands
  in for records that tier *k*'s copies skip, and is not re-checked at tier *k+1*'s cut;
  that is harmless while the thread's records newer than it are held by later kept copies
  (none of them is then re-taken from tier *k+1*), which a writing-chunk copy whose
  chunk's successors were demoted before tier 1's cut (tier 0 turned over completely
  during the snapshot) can break. A source that left only after the cut (its records
  entered tier *k* after it) leaves its copy kept as newer data, with the same caveat.
* O(1) shortcuts (implemented): chunk headers record the levels present, the record
  count and the end-time range. A chunk whose records **all** qualify for the next
  tier **moves whole** into that tier's FIFO (same generation, bytes and owner; the
  next tier's demotion chunk is closed first to keep order) — consumers must expect
  a tier-0 chunk to reappear in tier 1 unchanged. It is moved whole only if it is at
  least 3/4 full and the next tier's demotion chunk is empty or at least half full;
  otherwise its records are compacted into the demotion chunk, so sparse chunks
  (idle / short-lived threads) do not consume the next tier's budget. (An
  application thread that may not copy the chunk, see 1.3, still moves it.) A chunk with **no** qualifying
  record is discarded without taking the next tier's mutex. Tiers still hold only
  qualifying levels.

Result: tier 0 = most recent, full detail, shared by all threads; tier 1 = older
Normal+; tier 2 = oldest Important+. Per thread, the tiers are (nearly)
time-disjoint. Snapshots emit `TierCoverage` so the viewer can show "Normal+ only
before t". Per thread, a tier-*k* range (end times of its records retained in tier
*k* plus those discarded on entry to tier *k*) starts after the newest record that
has already left tier *k* (retained in an older tier, or discarded on entry to one)
and after the thread's newest record that left the retained history otherwise
(`ThreadSlot::t_lost`: aged out of the last tier, also out of order behind a pinned
head, or dropped from any tier under overload; conservative, it may under-claim). A
tier-*k* range also ends before the oldest record of that thread the snapshot retains
in any newer tier (ranges are clamped oldest tier first, each against the final
ranges of the tiers before it), so discards observed after the copies (a concurrent
demotion) never claim time for which more detailed data is retained. The snapshot does
**not wait** for in-flight recycles. A recycler whose bookkeeping runs outside the pool
lock (last-tier chunks, unqualified multi-source chunks, overload drops) registers it in
`Global::pending[64]` (tier, lost-or-discarded, chunk `t_last`) in the same pool-lock
hold as its take, and clears the entry with a release store once the bookkeeping is
applied. Under one `BulkLock` the snapshot reads the active entries and applies them
conservatively to every source: a pending loss clips ranges like `t_lost`; a pending
discard out of tier *j* raises the floor of tiers 1..*j* to its `t_last`. This can only
under-claim coverage, never over-claim, and a snapshot with a recycle in flight took
0.25 ms in the test. A bounded wait remains only if more than 64 such recycles are in
flight at once (`pending_overflow`, not expected). The snapshot also clamps each
discard/lost range to the slot's (atomic) `t_create`. Qualifying records that
could not be demoted (no chunk for tier *k+1* under overload) count as lost
(`t_lost`), not as discarded on entry to tier *k+1*. Ranges of different tiers are
therefore disjoint, and no range covers time whose data has left the retained
history. Discard ranges of an application thread's demotion are applied to the
per-thread coverage counters even when it cannot get the pool lock (`cov_unlocked_updates`):
skipping one would lower the floor of the next-younger tier and over-claim. Applied
without the lock they can only touch a slot that is being reused at that moment, and
only with times older than the new thread's creation; snapshots clamp each tier range
of a thread to start at or after that slot's `t_create`, so coverage can under-claim,
never over-claim. (The Python client computes the same ranges from a copy of its tiers
taken under the tier lock; its demotion never fails to append, so it needs neither the
clamp nor the lost case.)

### 1.6 Timestamps and clock log

* Ticks: `rdtsc` if invariant TSC (CPUID 0x80000007 EDX bit 8) and `use_tsc`;
  else the monotonic clock in ns. Monotonic clock: QPC (exact integer ns formula)
  on Windows, `clock_gettime(CLOCK_MONOTONIC)` on Linux (PROTOCOL §2.1).
* `ns_per_tick` calibrated at init (≈ 20–50 ms, bracketed reads).
* **Clock log** (PROTOCOL §2.2): the init sample + one sample per 100 ms for the
  last 60 s + one per 10 s for the last hour + one per minute in a 1024-entry ring
  (≤ ~2000 samples, 48 KB); sampled by the service thread whether or not a consumer
  is connected; small mutex. Every connect and every saved file includes the full
  log. The dense recent samples matter: consumers interpolate between samples, and
  the TSC→CLOCK_MONOTONIC rate is not constant (NTP slewing; on WSL2 it was measured
  changing by ~5 % in steps, which with 1 s spacing put cross-process events up to
  ~0.5 ms out of order in saved files and ~3 ms in live views).
* `clock_domain_id`: Linux boot_id; Windows `MachineGuid-<boot seconds>` (consumers
  tolerate a ±1 s difference of the suffix, PROTOCOL §2.3).

### 1.7 Streaming server

One background thread (`svkt-server`); a second worker thread executes saves /
exports so they never stall streaming; a third (`svkt-auth`) exists only when
authentication is configured and checks consumers' credentials ("Authentication" below).

* Binds TCP (Windows `SO_EXCLUSIVEADDRUSE`; port probing over `port_range`;
  `port = 0` → ephemeral for tests; an empty `bind_address` is refused, not taken as
  every interface), registry file (only when it listens on 0.0.0.0 or 127.0.0.1, where
  consumers of the file connect) and, unless `discovery_multicast` is turned off,
  multicast announcements every 1 s on the interfaces it listens on (a 127.0.0.1 bind
  announces on loopback only, another loopback address such as 127.0.0.2 not at all)
  (PROTOCOL §7), keeps the free-chunk reserve filled (background demotion), records clock
  samples.
* Network exposure: the stream has no encryption and, unless the application configures
  authentication (`Config::auth`, "Authentication" below), no authentication: a peer
  that can connect gets the whole retained history, holds a consumer slot and
  makes the server thread copy the pool for its handshake. The defaults therefore
  keep a producer off the network: it listens on 127.0.0.1 and is announced only on
  its own machine (registry file, multicast on loopback). Listening on the network
  (`bind_address`) is an explicit choice of the application; multicast announcements
  follow it there unless `discovery_multicast` is turned off. Remote viewing is meant to go through an SSH tunnel to the loopback
  port (USER_GUIDE "Remote access"): authentication and encryption are then SSH's, at no
  cost in the library; the tunnelled consumer is a loopback peer to the producer
  (`allow_remote_save` applies to it). Loopback is not private, though: another user of
  the producer's machine, and every local user of a consumer machine while a tunnel's
  local end is open, reach the port too. Authentication closes that: a peer without a
  credential gets the producer's stream header and an `AuthRequest`, nothing else (no
  Hello with process name, pid and host, no history, no live data), takes no snapshot,
  no consumer slot and replaces nobody. What it does not close: logins (not streams) can
  still be blocked by a local peer that keeps the pending table full or a method's
  throttle bucket empty, a fake producer can collect a password or token typed for it
  or relay a key challenge (the producer does not authenticate itself), and the stream,
  and with password / token the credential, still travel in clear (SECURITY.md).
* Accepts up to `max_consumers` consumers (default 4; busy/replace rules, heartbeat
  timeout, non-blocking sends with progress deadline, keepalive — PROTOCOL §3). One
  slot per consumer, each with its own `Streamer`: everything below (history
  snapshot, cursors, gap recovery, intern table, output buffer, stream level) is per
  connection, and the Streamers only read shared state (pins are counts), so a slow
  or stalled consumer only loses its own records. Without authentication a connection
  holds its slot from accept (with it, only from its successful verdict, below); the
  snapshot is taken at its handshake, after a valid consumer header.
  Each server pass accepts after it has read every connection's socket, so the
  replace rule measures silence up to that read: Pings that arrived during a long
  handshake snapshot in the previous pass count. Cost model: a free slot costs nothing; each connected consumer costs one copy of
  the retained data while its history is sent (freed as it goes out), then its live
  passes (encoding, recovery scans, pool-lock listings) on the one server thread and
  up to 8 MiB of queued output. Consumers that connect together hold their copies at
  the same time, so the limit bounds the worst case at `max_consumers` x pool size.
  (Up to 2026-11 a producer served one consumer; the limit was never a protocol
  need, only this cost bound.)
* On connect: Hello, SystemInfo, clock log, HistoryBegin, TierCoverage, then all chunks of
  tier N-1 … 0 plus every thread's current (partial) chunk — each pinned, copied
  (up to `committed`), unpinned — open zones, TrackEnd for the tracks not alive at the
  snapshot (a thread that exits after the cut is ended live, after its records),
  HistoryEnd. It remembers, per thread, the last sent `seq`, and per chunk how far it
  has been streamed. Between the hold that reads the completion counter and the
  snapshot it reads the seq floor (1.3) of every thread then attached (see "History on
  connect").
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
* Every 100 ms: ClockSync with a fresh bracketed sample (PROTOCOL only requires 1/s;
  10/s keeps consumers' hold-back of the newest records short and their
  extrapolation error small). ≈10 Hz: OpenZone sets for tracks whose open stack
  changed — including an **empty set** (an `Events` message without records) when a
  track has no open zone left, so a lost or filtered Zone record cannot leave a
  stale running zone in the viewer. 1 Hz: track maintenance (TrackDef re-sent on
  rename, TrackEnd + forget for ended threads/fibers, thread exits observed).
* History on connect is a full `take_snapshot()` (a copy of all retained data, up to
  the pool size, freed progressively while it is sent; on POSIX the snapshot's chunk
  buffers are mapped from the OS and unmapped when freed, because glibc would keep
  freed 32 KiB blocks in its arenas and every save / history would leave the process
  that much more resident memory — `malloc_trim` is not used, it holds the arena
  locks for milliseconds and would stall application `malloc`s); the live cursor per source
  thread starts after the highest snapshot `seq`; a thread attached after the cut starts
  at `seq` 0, also when it has already exited when its first record is streamed. A
  thread attached before the cut starts at max(highest snapshot `seq`, its **seq
  floor**), so it has a cursor even with no record in the history (attached but nothing
  recorded yet: pool workers registered at start-up; or its records aged out): its
  records lost from tier 0 before the live walk reached them are a gap like anyone
  else's, also when it exits before recording again. `start()` reads the floors after
  the hold that reads `hist_ck` / `hist_start` (and the number of slots in use) and
  before the snapshot, in bulk-lock batches of 256 slots (ending early when an
  application thread waits; the per-slot array is allocated before, 16 bytes per slot
  per connection): for each slot that is `Active` with `t_create < hist_start`, its
  track and floor. This partitions the threads exactly: attached before that hold and
  Active at its floor read → floor; attached at or after it → `t_create >= hist_start`,
  `seq` 0; exited by its floor read → all its records precede the snapshot (in it, or
  tier coverage). Reading after the counter hold gives invariant (b) of 1.3 with
  `ck = hist_ck` (every record above the floor gets a later `close_seq`, so the live walk
  sees it or the gap reveals its loss); reading before the snapshot gives (a) (records
  up to the floor are in the history or accounted by its TierCoverage, so they are not
  also reported as `Dropped`). Reading the floors before the counter hold would leave
  the hole for a thread attaching in between (no floor, `t_create < hist_start`). The
  floor is applied lazily when the thread's source is created (first record seen, its
  exit observed, or one of its tier-0 chunks found recycled unstreamed, which opens the
  gap at once: a thread that neither records nor exits again would otherwise never get
  its retained records recovered); a source per idle thread up front would cost track maintenance a lookup
  per thread per second. A floor can raise a cursor only up to the seq of the last close
  before its read: every record up to it is in the history or accounted by the history's
  TierCoverage. That differs from a cursor set by the snapshot alone in two ways. Records
  at or below the floor that leave the retained history between the cut and the
  snapshot's copies (ordinary recycling) are accounted by TierCoverage only, no longer
  also as `Dropped`. And one interleaving skips records the walk would otherwise stream:
  the thread's chunk closed after the counter hold (so its `close_seq` is above
  `hist_ck`, its records at or below the floor), it is the tier-0 head and pinned (by
  this snapshot or another consumer's) when a discard-only recycle skips it and takes the
  next chunk, the snapshot's copy of that next chunk fails so the snapshot ages out its
  older copies (this chunk's records leave the history, counted as tier-1 discard
  coverage), and recycling stops before it takes this chunk: its records are still in
  tier 0 but below the cursor. They are accounted (coverage), not silent; it needs a
  pinned head at exactly that point and is not handled further. The first `Dropped` range after a floor starts at
  `hist_start` unless the record at the floor is in the history (clamped to the range's
  end). Slot reuse: attach resets the floor, and the new thread has another track id, so
  the floor read for the old one never applies to it. Live
  passes walk the writing chunks and the tier-0 chunks closed since the last pass; gaps
  are recovered from D1/F1/D2/… (records demoted meanwhile) and only true losses become
  `Dropped` (t_from/t_to = end times of the records bracketing the gap). Recovery runs
  in resumable rounds: each pass scans at most ~4 MiB of lower-tier chunks and adds at
  most half the pass's output allowance, then the next pass continues where it stopped
  (still in data-flow order, so a record that moves to the next tier during the round is
  still seen), so a large gap never pushes the queued output past its bound. A tier's
  scan covers the chunks closed into it before the round reached it (later ones only
  hold records the round saw in a lower tier), so a round ends however fast the tiers
  fill meanwhile. Before that cut the round passes the tier's mutex (acquire, release;
  never parking, like a snapshot's barrier), so a demotion that took a chunk of the lower
  tier before the round could scan it has appended all of that chunk's records first. A gap that was open (end unknown) when its round began and was bounded
  by a later record during the round keeps the unrecovered rest of its range for the
  next round: records may have left tier 0 into a tier the round had already scanned.
* **Exited threads**: once per second (track maintenance, or the exit scan alone while
  maintenance waits for a history to be sent or the output queue to drain; pool-lock
  batches that end early when an application thread waits) the streamer notes threads that exited
  since the connection started and reads their final `seq` (race-free: the owner's
  last write happens before its slot is marked exited under the pool lock, by the owner
  itself or, when the lock was busy at its exit, by the next holder after the
  release/acquire exit hand-off, 1.2; the slot's last chunk is then in the tier-0 FIFO
  too). An exit with `t_exit` at or before the time read in the hold that took the
  history cut preceded the connection (its records are in the history): `t_exit` is
  sampled in the hold that marks the slot exited, also after a hand-off. After the
  next complete tier-0 walk, the gap between the stream cursor and that final `seq`
  is recovered from the lower tiers or reported as `Dropped`, and only then (exit
  resolved, no gap of the thread left to recover) is `TrackEnd` sent, so it follows
  the thread's last records (also for a thread none of whose records was streamed yet,
  e.g. one defined only by its OpenZone set at the history end). For such a thread the
  gap starts above its cursor: `seq` 0 if it attached after the cut, its seq floor if it
  was attached before (so a thread that had recorded nothing at the connect and whose
  records after it all left tier 0 unstreamed is reported, not ended silently); a
  thread that had already exited at the floor read has no cursor and needs none (its
  records all precede the snapshot). If the thread's slot was reused before the exit was
  observed, the final `seq` comes from the graveyard (1.2): the scan also reads the
  entries buried since its previous run, which covers a thread never streamed in this
  connection too. Only a thread already evicted from the graveyard (`4 × max_threads`
  burials) has no final `seq`: then only what the lower tiers still hold can be
  recovered.
* Handles Ping (Pong), SaveRequest (forward to save worker; producer-generated
  name, exclusive create, quota, rate limit), SetStreamLevel (connection-scoped
  streaming filter), Bye.
* Application threads never block on the network; a slow consumer only causes
  chunks to be recycled before they are streamed → `Dropped`. A consumer that keeps
  pinging but stops reading (full queue) is kept connected; the connection is closed
  only when sends make no progress for 5 s **and** the peer has been silent for 5 s,
  or on the 10 s heartbeat timeout.
* Output queued per connection is bounded (8 MiB not yet accepted by the socket):
  above it ClockSync, OpenZone sets and TrackDef/TrackEnd wait and Pong/Response are
  dropped (`control_replies_dropped`). Consumer messages up to 128 KiB are buffered;
  larger ones (up to the 16 MiB framing limit) are skipped unread. The server loop has
  an exception boundary per iteration (a failure drops the connection, never the
  process), and `accept` backs off on descriptor exhaustion (EMFILE/ENFILE/ENOBUFS).
* The default save directory is `%TEMP%\svkt` (Windows) or `<TMPDIR or /tmp>/svkt-<euid>`
  (POSIX, created 0700 and refused unless it is a real directory owned by the user).
* Saves never throw (`svkt::save`, `export_chrome_json`, their C wrappers and SaveRequest):
  the snapshot and the encoder may allocate up to the pool size, and a `std::bad_alloc`
  makes the save return failure and removes the file it had created, so no truncated
  file is left (none counts against the save quota either). Only a file the save itself
  created is removed: SaveRequest files always (created exclusively), and a public save's
  path only if it did not exist before (the writer first tries to create it exclusively,
  then opens an existing path with plain "wb"). A path that existed before (a file to
  overwrite, a symlink, a device such as `/dev/null`) is never removed; an overwritten
  file is left truncated, as on a write error.
* **Authentication** (optional, PROTOCOL 3.3; `Config::auth`, C `svkt_config.auth_*`). Off
  unless a method is set; every method that is set is offered: password (a fixed pair or
  `password_check`), token (fixed or `token_check`), Ed25519 key (`allowed_keys` lines and / or
  an `authorized_keys`-style `allowed_keys_file`). With it off, every byte the server sends is as
  before (Hello says minor revision 4), and no thread or table is added.
  * *Configuration, fail closed.* In the first `init()` with the server enabled
    (`server_prepare()`, else at the first server start) `build_auth_setup` validates
    `Config::auth` once per process (`validate_auth`): `required` without a method, a callback
    together with the fixed value of its method, only one of user name / password, a fixed
    credential over its size limit (256 / 1024 / 4096 bytes), not UTF-8 or with U+0000, an
    `allowed_keys` line that is not exactly a usable `ssh-ed25519` line (named by its index);
    the C API adds "set but empty" strings and a key text without a key line. An error starts
    no server, ever, in that process: `init()` still returns true and records, and stderr gets
    `svkt: streaming server not started: auth: <reason>` (never a credential). So a
    misconfiguration never opens an unauthenticated port. The setup keeps SHA-512 digests of the
    fixed user name, password and token, and the strings in the library's copy of `Config` are
    wiped before `init()` returns (`auth::wipe`; `server_prepare()` runs right after the Global
    is published, before the service thread starts; a failed `init()` wipes them
    when it frees the Global; `init()` wipes its own temporaries, the C API its copies). An
    allocation failure while the setup is built is kept as an error like a configuration error
    ("the setup could not be built (out of memory)"): the strings are wiped by then, so a retry
    would see a configuration without them (fail closed). Every
    server start probes the OS random source and refuses to start without one ("no random
    source yet" while Linux's pool is not initialised).
  * *Pending connections.* A new connection goes into a table of 8 entries instead of a slot,
    in state `Header` (no consumer header yet), `Response` (header + `AuthRequest` sent) or
    `Queued` (its `AuthResponse` is at the worker). Pending entries hold no slot, never get
    `Busy`, never replace a consumer and do not set the discovery `busy` flag. A newcomer that
    finds the table full closes the entry with the least progress: the oldest `Header`, else the
    oldest `Response`; a `Queued` entry (it holds a throttle token) is never evicted, and if all
    8 are `Queued` the newcomer is closed (`auth_evicted`). An exception while a newcomer enters
    the table (its 16 KiB input buffer is allocated before any eviction) closes that newcomer
    only (`exceptions`), as one while an entry is serviced closes that entry. On a bind address that is not
    loopback at most 2 entries per source address (a third is closed at accept); on loopback
    there is no such limit, since every tunnelled or local peer is 127.0.0.1. What this buys: a
    plain connect loop or a port scan no longer evicts consumers that sent their header or
    cancels a check in progress, and taking a slot needs a credential (without authentication 4
    idle pinging connections keep everybody out of the slots); a local peer that completes
    headers in a loop can still keep others from logging in, never from streaming once
    admitted.
  * *Handshake.* Header checks as without authentication (bad magic: closed silently; wrong
    version / role: header + Error). Then 32 nonce bytes from the OS CSPRNG (none: the connection
    is closed without a message, `auth_rng_failures`; a zero or reused nonce is never sent), and
    the stream header + `AuthRequest` with the offered methods. The first consumer message is
    judged as soon as its size and type are known, without buffering its body: anything but an
    `AuthResponse` of size 1 .. 8192 gets `Error{AuthRequired, "authentication required
    (<methods>): this consumer is too old to authenticate ..."}` (a consumer before revision 4
    pings at once, so it learns this within milliseconds). Input is read into a buffer reserved
    once at 16 KiB + 1 and never reallocated, so no copy of a credential is left in freed memory;
    more than 16 KiB before the verdict closes the connection silently. The only deadline before
    the verdict is 10 s from accept (no heartbeat or send deadline): in state `Header` the
    connection is closed without a message, in `Response` it gets `Error{AuthRequired,
    "authentication timed out"}`, in `Queued` `Error{AuthUnavailable, "the credentials could not
    be checked in time"}` and its job is cancelled. Error replies go through the linger list
    without a second stream header.
  * *Checks on the server thread* (no secret involved, no budget used): method offered, payload
    long enough, length limits, strict UTF-8 without U+0000, non-empty password / token. A
    refusal here, like every other, is `Error{AuthFailed, "authentication failed"}`: the answer
    never says which part was wrong. Bytes after the method's fields are ignored (PROTOCOL 3.2).
  * *Throttle, one bucket per method* (`Bucket{tokens, t_refill}` on the server thread, never a
    sleep): budget 5, refilled by 1 per second. A response that passed the format checks takes a
    token when its job is queued; with no token left it is answered `Error{AuthUnavailable, "too
    many failed authentication attempts; try again in a few seconds"}` unchecked
    (`auth_throttled`). The token is given back when the verdict is "ok" (correct attempts never
    use the budget) and when the key is not in the allowed set (membership is checked before any
    verification, so such an attempt guesses nothing; a stale default key costs nothing). Such an
    attempt costs a read of the keys file, if one is set, and a string comparison per line
    (`auth::file_has_key`, Python `file_has_key`: the curve check `key_usable` runs only for a
    line that holds the presented key), never a curve operation; parsing every key there
    (`parse_public_keys`, a curve check per `ssh-ed25519` line, about 39 ms for an 800-key
    64 KiB file) would make the unthrottled not-member path a CPU sink (perf gate
    `AuthPerf.NonMemberKeyAttemptsAgainstALargeKeysFileAreCheap`). A "no", an expired or
    cancelled job and a connection that went away keep their
    token, so at most 5 + (seconds elapsed) failed checks per method can ever have been started.
    Separate buckets: somebody guessing passwords does not lock out token or key users. Per-peer
    buckets were rejected: behind a tunnel and on one machine every peer is 127.0.0.1. No delay
    before a failure answer: success is visible at once anyway, and the rate is bounded by the
    budget. Test hooks (`auth_budget`, `auth_refill_ms`) refill every bucket when they change.
  * *The auth worker `svkt-auth`.* The server thread runs every consumer's stream once per
    `stream_interval_ms`; whatever runs on it delays all of them, and at 15 s consumers drop the
    connection. An application callback may do a network lookup, and the check is triggered by
    unauthenticated peers, so it runs neither inline (the library cannot enforce "return
    quickly") nor on the save worker (one job at a time by design, a save takes seconds: a login
    would wait behind a save). Its mailbox: `AuthJob{conn_id, method, deadline, credentials}` in a
    FIFO `std::deque` under `auth_mu_` with `auth_cv_`, verdicts `AuthDone{conn_id, verdict}`
    (`Ok`, `Refused`, `NotMember`, `Exception`, `Expired`) in a vector under the same mutex,
    collected by the server thread every pass (its poll timeout is the stream interval while
    anything is pending) and matched by connection id to an entry still `Queued`; a verdict
    for a connection that is gone is dropped. When a `Queued` entry closes for any reason
    (deadline, eviction, peer close, shutdown) the server thread removes its job from the queue
    if the worker has not taken it (`auth_jobs_cancelled`; the job's credentials are wiped by
    its move assignment when `std::deque::erase` moves a neighbour over it, else by its
    destructor), so the queue never holds more than the 8 pending entries (asserted;
    `auth_queue_max`). The worker skips a job whose deadline has passed without calling
    anything, and wipes every job's credentials after the check. Checks: the fixed pair
    compares both digests and combines them with `&` (both always evaluated; hashing first hides
    the lengths; `crypto_verify64` is constant-time); a callback's exception is a "no"
    (`auth_callback_exceptions`); the key method checks membership in the configured keys,
    then (only for a key not among them) reads the keys file with `read_small_regular_file(path,
    64 KiB)`, which never blocks on a FIFO or device (an error gives no keys from the file,
    `auth_keys_file_errors`), and verifies the signature of a member only. The server thread
    never waits for the worker; nothing here touches application threads.
  * *Admission.* An "ok" verdict runs `admit()`, the free slot / replace the stalest consumer
    (silent > 5 s) / `Busy` logic that `accept_all` uses without authentication, after every
    connection's socket was read in that pass, so the replace rule sees current Pings. `Busy`
    comes without a second stream header. The pending entry is released (socket, peer and the
    input that followed the `AuthResponse` moved out) before `begin_stream`, so a throw cannot
    leave the socket in both tables; `cur_` is the new slot meanwhile, so an exception (a failed
    snapshot allocation) drops only that connection. The last-receive time is the admission
    time: a slow verdict must not make the newcomer the next replace victim or a heartbeat
    timeout. Bytes the consumer sent after its response are parsed as normal messages once the
    stream started.
  * *Counters.* `Stats::auth_failures` (C `svkt_stats.auth_failures`): connections answered
    `AuthFailed`, one process-global atomic that keeps counting across server restarts.
    `ServerDetails` (tests, diagnostics): `pending`, `auth_ok`, `auth_failed`,
    `auth_not_member` (part of `auth_failed`), `auth_not_attempted`, `auth_throttled`,
    `auth_timeouts`, `auth_evicted`, `auth_per_source_refused`, `auth_callback_exceptions`,
    `auth_jobs_cancelled`, `auth_keys_file_errors`, `auth_rng_failures`, `auth_queue_max`,
    `snapshots` (handshake snapshots taken).
  * *Lifecycle* (global state, 1.2). `auth_` and `auth_running_` (the thread's last store) join
    `exiting()` and `releasable()`. `start()` resets the mailbox like the save mailbox and
    starts `svkt-auth` only when authentication is on; its start-failure path sets every stop
    flag, joins every joinable thread of the three and only then clears the running flags.
    `stop()` takes `auth_mu_` only if the thread still exists (`thread_gone`: in
    DLL_PROCESS_DETACH a terminated worker may have held it), then joins with a bound of 3 s
    (200 ms at process exit) and detaches on timeout: a hung callback must not hang
    `shutdown()`, and the `Server` and its setup are never destroyed, so the detached thread
    stays safe. A restart after such a timeout runs a fresh `Server` with its own worker; the
    old callback may still be running then (the callback contract in `svkt.hpp` says so, and
    that callbacks must not live in a DLL that is unloaded while the library lives).
  * *Hot path:* unchanged. All new code runs at `init()`, on `svkt-server` or on `svkt-auth`;
    no lock taken by recording code, no trace memory, no new `thread_local`.
  * *Crypto* (`src/common/svkt/auth.{hpp,cpp}`, compiled into `svkt` and `svkt_reader`):
    Ed25519 (RFC 8032, SHA-512) from Monocypher 4.0.2, vendored unmodified in
    `third_party/monocypher` (about 3500 lines, no allocation, no dependencies). Nothing in the
    standard library or the OS APIs we may link offers Ed25519 on both platforms, an embedded
    build must not download at configure time, and the release binaries may not gain a linked
    library (libsodium, OpenSSL); TweetNaCl was about ten times slower. The two `.c` files are
    compiled as C++ in an OBJECT library with `MONOCYPHER_CPP_NAMESPACE=svkt_mc` (warnings off),
    so every symbol is `svkt_mc::crypto_*`: an application that links its own Monocypher (perhaps
    3.x, other ABI, same names) does not clash; `docker/ci.sh` checks with `nm` that
    `libsvkt.a` and `libsvkt_reader.a` define no unmangled `crypto_` symbol. Both archives
    contain the same objects; a linker takes an archive member only for an undefined symbol, so a
    program linking both takes them once (tests `svkt_link_both_*`, both link orders); only
    `--whole-archive` / `/WHOLEARCHIVE` on both would duplicate them. The ctest
    `svkt_third_party_hashes` compares the files with the SHA-256 table of
    `third_party/monocypher/README.md`, and `.gitattributes` keeps them byte-identical
    (`-text`). Verification is cofactored (`[8]([S]B - [k]A - R)` is the identity), refuses
    `S >= L` and an `R` or `A` that does not decode, and accepts non-canonical encodings (PROTOCOL
    3.3 pins the decoding, so the C++ and Python producers judge every input alike; the shared
    vectors `tests/common/ed25519_vectors.txt` check both). The allowed set never holds a key that
    does not decode, is not canonical or has small order (`ed25519_key_usable`: a byte test plus
    two probes of `crypto_eddsa_check_equation` with `R` = identity, `S` = 0), so no key verifies
    every message. Audit: Cure53 audited Monocypher 3.1 (2020); the EdDSA verification was
    rewritten in 4.0, so the code used here is not the audited code. One verification costs
    128-129 us (MSVC 19.52 Release, Ryzen 5 3600, best of 3 x 200 over the 84-byte message;
    test `AuthCrypto.VerifyCost` prints it); the Python client's pure-Python one 4.1-4.2 ms
    (section 5). Random bytes: `RtlGenRandom` on Windows (advapi32, already linked;
    `BCryptGenRandom` would add `bcrypt.lib` to every application's link line),
    `getrandom(GRND_NONBLOCK)` on Linux (`EAGAIN` = not ready yet, `ENOSYS` → `/dev/urandom`);
    `detail::random_u64()` (instance ids) is not a CSPRNG and is not used for this.
  * `AuthConfig` holds two `std::function`s, so `svkt.hpp` includes `<functional>`: a
    translation unit that includes only `svkt.hpp` compiles about 65-75 ms slower with MSVC 19.52
    (12-14 %) and 70-78 ms with g++ 13.3 (about 20 %), measured 2026-12-02 (HISTORY). The
    alternative, a function pointer + `void*` as in the C API, was not taken.
* Implementation: `src/client/server.cpp` (listener, connection, save worker
  "svkt-save", auth worker "svkt-auth"), `streamer.cpp` (socket-independent history/live/recovery algorithm,
  documented in `streamer.hpp`), `discovery.cpp`, `net.cpp` (Winsock / BSD sockets,
  IPv4 only).

### 1.8 Fibers / coroutines (include/svkt/coro.hpp)

**Baseline (works with any coroutine library — asio, cppcoro, folly, custom):**

* `svkt::Fiber f{"conn 17"};` — a virtual track. Construction allocates a track id
  from per-thread id blocks (no shared counter on the hot path) and writes
  `{track_id, name (copied, ≤ 47 chars), parent_track, t_create, alive}` into a
  **process-wide fixed-size fiber table** (slot = id mod N; short mutex or
  seqlock; no allocation). Destruction marks it ended and writes a **FiberEnd** record
  (1.3) into trace memory.
  **Fiber metadata retention (round 5; open decision, see docs/STATUS.md).**
  Rationale: the fixed table only holds *alive* fibers, so it cannot name a fiber whose
  slot was reused before its records were emitted. At high churn that was most retained
  fiber data (no name, no parent, no TrackEnd, never evictable). Metadata that must
  outlive the table entry therefore travels *with the data*:
  * A fiber's name/parent/t_create/t_end are written once, at destruction, as one
    FiberEnd record on the destroying thread's source, at the highest level the fiber
    recorded. Where the fiber's data is retained, so is its definition; a fiber is
    anonymous in a tier only if even its FiberEnd was discarded there.
  * Level tracking: `Context::levels_seen` (in former padding) is set by an inline
    load+test with a NOINLINE `fetch_or` slow path (<= 4 times per fiber) at
    `fiber_enter` (Normal), `zone_begin_fiber`, owned-fiber Important+ ends,
    cross-context same-track Fiber ends, and instant/counter/message/frame/flow events.
    No marking on the thread-zone hot path (checked by disassembly: `zone_begin` is
    instruction-identical, `zone_end` +2 spill instructions on g++).
  * Claim: entry state is a dense `Global::fiber_state` array (16 states per cache
    line), claimed *next-fit* from `Global::fiber_cursor` (64-id blocks per thread),
    bounded to `min(n, 16384)` probes with an O(1) fast fail when the table is full (the
    fiber is then *untracked*: slot = NoSlot, counted in `untracked_fibers`; it still
    records, and its FiberEnd names it). An untracked fiber's context (no open-zone
    stack) comes from a side pool of `max(64, n / 4)` contexts of 64 B allocated at
    `init()` and never freed (`UntrackedCtx`, claimed the same way: next-fit, bounded,
    O(1) fail), not from the `Fiber` object: a zone or a thread's context-stack frame
    that outlives its `Fiber` then never touches freed memory, and the track comparison
    protects a reused context as it does a reused table entry. With the side pool full
    too, a new `Fiber` is inert (track 0, no context: `FiberScope` does not enter, fiber
    zones are dropped), counted in `fibers_inert`. A just-ended entry survives about n / creation
    rate seconds (~1.3 s at the defaults) before reuse. Cost: full table 23 ns per
    create (was 320 ns), nearly full ~1.1-1.6 us (bounded).
  * Reading: `read_fiber_entry` is tri-state `Absent / Ok / Busy` (seqlock, 64 yields
    plus 8 x 100 us); `Busy` means alive-but-being-written and never replaces a real
    name with the fallback.
  * Snapshot (saves, history): `fibers_at_start` is captured first, `fibers` and
    `untracked_fibers` after the copy; the encoder merges both with FiberEnd data
    (priority start < end < FiberEnd) in a flat sorted vector + name arena (40 B per
    entry, freed at `end_snapshot_mode`). **Slot rule** for a fiber referenced by
    records but absent from every capture: unknown with a real slot = its entry was
    reused = ended (TrackEnd t=0); unknown NoSlot = ended only if no untracked fiber
    was alive at the capture. Intended result: every fiber dead before the snapshot gets
    a TrackEnd, none alive gets one.
  * Live: bounded caches per connection (ended-fiber cache and anonymous-forgotten set,
    each FIFO-capped at 16384); a fiber defined while unknown/Busy gets its real
    TrackDef re-sent before its TrackEnd; unknown NoSlot fibers are forgotten silently
    while untracked fibers are alive.
  * Memory: 64 B per fiber per tier holding qualifying data (80 B demoted), +4 B x
    `max_fibers` fixed (+68 B per side-pool context, `max(64, max_fibers / 4)`). Measured share of tier memory in a 3100 fibers/s workload:
    2-3% / 7% / 11-16% of tiers 0/1/2; a tiny-coroutine workload (4500/s, no inner
    zones): 5.5% / 19.6% (~24% of fiber data). Per-fiber cost: +6 ns without records,
    +35-50 ns with a FiberEnd. `max_fibers` now bounds only ALIVE fibers; the old
    `max_fibers >= rate x retention` advice no longer applies.
  * Invariants and limits for review: (1) a FiberEnd is written at most once per Fiber,
    after `fiber_destroyed` and before the entry is marked Ended with the same t_end;
    (2) no FiberEnd after `shutdown()` (gate 0xFF) or at process exit; (3) `~Fiber` may
    attach a thread slot if the destroying thread has none; that attach never parks,
    whatever `g_attach_never_waits` says (at most 50 µs of spinning, then backoff, 1.2),
    so a static Fiber destroyed at DLL detach while a killed thread holds the pool lock
    does not hang: its FiberEnd is counted in `fiber_meta_lost`, and later ones on that
    thread make a single `try_lock` each inside the backoff window; (4) the same-thread
    guarantee (orphans = 0) is tested deterministically, cross-thread destroy has a skew residual (a record from thread A
    can be emitted before B's FiberEnd is visible; measured 0% unloaded, 1.3% under heavy
    WSL contention); (5) other residuals: FiberEnd lost when there is no slot or chunk
    (`fiber_meta_lost`), and under pool overload also without that counter while older
    records of its fiber stay: lost mid-demotion (`events_lost_demote`), or in a younger
    tier's chunk that an overload drop (`reclaim_drop`, `chunks_dropped`) takes while the
    older records wait in the next tier's demotion chunk, which overload drops never take
    (the thread's `t_lost` covers both, so TierCoverage does not claim that span); fibers
    living entirely within one snapshot window, and PROTOCOL 4 only says producers SHOULD
    (not MUST) send TrackEnd for them.
* The `Fiber` object owns a context (depth counter, open-zone stack) in library memory
  that is never freed while the library lives (its table entry's, or a side-pool one).
  `SVKT_FIBER_ZONE(f, "read")` records on f's track using f's depth and never
  touches TLS — correct across any suspension and thread hop. Declare the Fiber as
  a local in the coroutine body (it lives in the coroutine frame).
* A fiber may be entered by at most one thread at a time (atomic owner CAS); a
  concurrent second entrant records on its own thread track instead.

**Optional automatic mode (for coroutine types you own):**

* `svkt::coro::TracedPromise<Derived>` mixin — an alias for
  `BasicTracedPromise<Derived, On>` with
  `On = SVKT_ENABLED && SVKT_MIN_COMPILE_LEVEL <= Normal`. The alias keeps svkt's own
  classes ODR-clean, but not the user's: a `promise_type` derived from
  `TracedPromise<promise_type>` has a different base, size and layout in the two
  settings (`On = true` adds a `Fiber`, a zone state, a name, the site pointer and a
  flow id, 192 bytes), while
  its name and the inline members of the coroutine type that touch it (awaiters
  writing a continuation into the promise, `operator co_await`) stay the same. **All
  translation units that share a TracedPromise-derived type must therefore agree on
  `SVKT_ENABLED` and on the side of `SVKT_MIN_COMPILE_LEVEL` (≤ Normal or above)**; in
  practice set both project-wide. Mixing them is an ODR violation that corrupts memory
  (a stripped TU writing the continuation at the instrumented frame's `Fiber`). With
  `On = false` it only forwards the `svkt_*` hooks: no fiber, nothing recorded,
  `await_transform` passes the operand through, `svkt_fiber()` is unavailable and
  `note_wake(handle)` and `svkt_set_site()` are no-ops. With `On = true` it holds a `Fiber`; implements
  `await_transform` (wraps **every** awaited expression), and wraps the awaiters of
  `initial_suspend`, `yield_value` and `final_suspend`, so the fiber is entered on
  every resumption and left at every suspension. While entered, ordinary
  `SVKT_ZONE`s inside the coroutine (and synchronous callees) record on the fiber.
* Leave protocol in the wrapper's `await_suspend` (normative): (0) begin a flow that
  starts at this suspension point (await / suspension flows below), while still inside
  the fiber; it stays pending until the next entry, also when (2) throws or does not
  suspend; (1) record the
  FiberSlice end / suspend time, restore the thread's previous context from the
  **TLS context stack**, release fiber ownership, copy anything needed into locals;
  (2) only then call the inner `await_suspend(h)` and return its result unchanged;
  (3) never touch `*this`, the promise or the frame afterwards (another thread may
  have resumed and destroyed it); (4) re-enter only in `await_resume`; (5) if the
  inner `await_suspend` throws, re-enter and rethrow (a build without exceptions,
  `-fno-exceptions` or MSVC without `/EHsc`, calls it without a `try` block).
* `svkt::FiberScope` (manual enter/leave RAII) keeps the previous-context stack in
  TLS, asserts it is destroyed on the same thread, and must not span `co_await`.
  Its Fiber may be destroyed inside it (`~Fiber` leaves the fiber, or makes its frame
  a zombie popped with the frame above): the scope then leaves only if the thread still
  holds a live frame of its fiber (compared by track id, `fiber_leave_to`), so an
  enclosing fiber stays entered. The leave is by identity, not by position, for
  `FiberScope` and for a `TracedPromise` suspension alike: frames above the fiber's own
  (left behind by a fiber that cannot leave itself any more, see the rethrow case below)
  are left first, each with its slice, nested in the fiber's own, and its owner
  released; then the fiber's frame. The positional `fiber_leave()` stays for the C API
  (`svkt_fiber_leave`) and explicit `fiber_enter` users.
* Entering a fiber pushes a slice on the OS thread (depth = the thread's current
  depth; the thread depth counter is incremented while inside); leaving records
  `FiberSlice{fiber, depth, t_enter, t_leave}` on the thread track.
* **The pending flow.** A fiber has at most one flow on its way into its next
  **entry** (`Context::wake_flow`, 0 = none). Three things put a point on it:
  `note_wake()`, the construction of a `TracedPromise` (creation flow) and a
  suspension point of a `TracedPromise` coroutine (await and suspension flows), all
  below, and all through one function (`flow_into`, `coro.cpp`): load the slot
  (acquire); if it is empty, take a new id and claim the slot with a compare-exchange
  (release on success), then record a flow **begin** in the caller's current zone; if
  it is not empty, or the claim was lost, record a **step** of the flow that is
  there. So whoever comes first begins the flow and everybody else joins it, in any
  interleaving (two wakers; a waker and the coroutine suspending): no begin is left
  without an end because another one replaced it. The id is published before the begin
  is recorded; the entry that ends the flow cannot come in between in a correct use,
  because the caller is inside the fiber, or has not handed the coroutine to anyone
  yet (its creator; a poster before it posts). The next entry of the fiber (a
  `FiberScope`, or a `TracedPromise` resumption) takes the id (`exchange`, after a
  plain load so that an entry without a pending flow costs no RMW) and records the
  flow end on the fiber, bound to its innermost open zone. Flows are Normal: while the
  runtime level is above it, or the library is inactive, nothing is stored and no id
  is taken.
* Waker flows: `svkt::coro::note_wake(Fiber&)` — executors call it when posting a
  coroutine handle. With no flow pending it begins one (arrow waker → wakee). With a
  flow pending it records a step of that flow in the poster's current zone and
  leaves it pending, so the waker joins the arrow that is already on its way
  (creator → waker → first slice, `co_await` → waker → resumption, or
  waker → second waker → wakee). An entry that takes the flow between the load and
  the step leaves a step recorded after the end; consumers order a chain by phase
  first (PROTOCOL 5.4). A `note_wake()` made while the coroutine is still running
  (its handle was handed out before the `co_await`) stays pending, and the next
  suspension point of a `TracedPromise` with await or suspension flows becomes a
  step of it.
  Recording with `SVKT_FIBER_ZONE` without entering the fiber does not consume the
  flow, so call `note_wake()` only for a continuation that will enter the fiber;
  otherwise the arrow stays open until a later entry, or forever
  (`examples/coroutines.cpp`, checked by `svkt_example_coroutines_flows`).
  With `FiberScope` the poster must leave the fiber before the continuation can run:
  `note_wake()` inside the scope, end the scope, then post. A fiber is entered on one
  thread at a time (`Context::owner`), so a continuation started by another thread
  while the poster is still inside its scope fails to enter: it records on that
  thread's track and does not consume the wake-up (its own `note_wake()` becomes a step
  of the pending flow, which ends at the next real entry). A preemption between the
  post and the end of the scope is enough. `TracedPromise` cannot hit this (leave
  protocol, step 1).
* **Flows of `TracedPromise`** (asked for by an application whose generic task type
  drew them by hand; each can be switched per promise type with a
  `static constexpr bool`):
  * *Creation* (`svkt_flow_create`, default on): the promise constructor runs in the
    creator's context, so it begins a flow there (the zone in which the coroutine was
    created) and leaves it pending; it ends at the coroutine's first slice, in its
    lifetime zone. A coroutine that is destroyed without ever running leaves a begin
    without an end.
  * *Await* (`svkt_flow_await`, default on), "A waits for B": if the awaiter of a
    `co_await` in A has a member `svkt_awaited()` returning B's typed
    `std::coroutine_handle` (B's promise traced), the awaiter wrapper begins a flow at
    the `co_await` (step 0 of the leave protocol: on A's fiber, before A is left),
    leaves it pending in A and stores the id in B's promise (`done_flow_`, an atomic:
    B may complete on another thread). B's `final_suspend` wrapper records a step in
    B's lifetime zone before ending it; A's resumption ends the flow. Result:
    `co_await` in A → B's completion → A's resumption. B holds only the id, never a
    pointer to A. If B completed before the id was stored, or is destroyed without
    completing, the step is missing and the arrow goes from the `co_await` to the
    resumption. When A continues (in the wrapper's `await_resume`, or after an inner
    `await_suspend` that threw), the wrapper calls the hook again and takes the id
    out of B's promise if it is still there (load, compare, store), so that a B which
    completes after A stopped waiting (inner `await_suspend` returned false, a timeout
    or `when_any` resumed A) adds no step to a flow that already ended. B's frame must
    therefore be alive at both calls, as it is for an awaiter that reads B's result in
    `await_resume`; a coroutine that destroys itself on completion must not be named
    by the hook. Left as they are: A destroyed while waiting (begin and B's step, no
    end), and two coroutines awaiting the same B (the last one registered gets the
    step). The hook is needed because the mixin cannot see through a type-erased
    continuation handle; without it nothing is recorded for that `co_await`.
  * *Suspension* (`svkt_flow_suspend`, default off): the same begin at every other
    suspension point (`co_await` of an event, a timer, the scheduler; `co_yield`).
    Off by default because without a `note_wake()` from the resumer the arrow only
    connects two points of the same fiber track, at the price of two records per
    suspension.
  Cost: a flow is one Flow record per point (begin, end, each step) and one
  `new_flow_id()`; the measured per-coroutine numbers are in `tests/stress/README.md`
  (`fm_cost`).
* **Point names.** Every flow point of the coroutine support is recorded with a source
  location of its own, named after what the point is: `create` (promise constructor),
  `await` / `suspend` (a suspension point), `wake` (`note_wake()`), `done` (the awaited
  coroutine completed) and `resume` (an entry that ends the flow). A Flow record has
  no location on the wire, only a name (PROTOCOL 5.4), so the encoder sends the
  location's name there (`WireEncoder::flow_name`, one string id per location and
  connection; nothing changes on the recording path, the record holds the location id
  as before). Without it a chain of three points on two tracks does not say whether a
  thread created, woke or completed the coroutine; that had to be guessed from timing.
  `SVKT_FLOW_*` locations have an empty name and send none.
  An application names its own points the same way, with a location of its own:
  `SVKT_FLOW_BEGIN(id, "post")` / `SVKT_FLOW_STEP` / `SVKT_FLOW_END` for flows drawn by hand, and
  `SVKT_NOTE_WAKE(fiber_or_handle, "post")` for `note_wake()` (a macro because the
  static location has to live at the call site; `note_wake(x, const SourceLoc&)` is
  what it calls). Cost per event: none beyond the flow point (the name is in the
  static location; the wire gets one string per name and connection). The C API has
  no named `note_wake`
  (`svkt_flow` with a location of its own is named already), Python has `name=`.
* **Coroutine sites** (`svkt_set_site(svkt::coro::Site)`): one promise type usually
  serves every coroutine function of an application (`Task<T>`), so a static
  `svkt_name` names them all alike. A defaulted argument of `get_return_object()` is
  evaluated in the coroutine function:
  `Task get_return_object(svkt::coro::Site site = {}) { svkt_set_site(site); ... }`.
  `Site` holds the function name, file name and line of a `std::source_location` (one
  converts to it implicitly). Its constructor's default argument is
  `std::source_location::current()`, on g++ 13 and later `__builtin_source_location()`,
  the builtin that `current()` wraps: g++ 13 rejects `current()` in this default
  argument at `-O0` ("taking address of an immediate function", GCC PR 110855), the
  builtin is not `consteval` and gives the same strings and line (g++ 11 / 12 return
  `const void*` from it, so they keep `current()`). A `std::source_location` argument
  defaulted to `current()` in the user's own promise would meet the same g++ 13 error,
  which is why the parameter type is the library's. Passing the site to
  `svkt_set_site()` names the fiber and the lifetime zone with the short function name
  (`svkt::short_function_name`, `src/common/svkt/func_name.hpp`, the function the
  viewer groups fibers with) and gives the lifetime zone a location of its own: the
  full signature as `function`, and file and line where the compiler reports them.
  Measured: g++ 11 and clang 18 report function, file and line; MSVC 19.52 the same in
  `get_return_object()` but only the function in a promise constructor's default
  argument; MSVC 19.38 only the function; clang 15 nothing (the call then changes
  nothing). The line is the function's closing brace (g++, MSVC) or its name (clang).
  Sites live in a fixed insert-only table in static storage (`coro.cpp`: 4096 entries
  filled in order plus an 8192-slot index of `atomic<uint16_t>`, open addressing): a
  lookup is lock-free (hash of the function-name address and the line, acquire load of
  the index slot, entries immutable once published), the first coroutine of a function
  takes the location table's mutex, registers the location (strings copied, like the
  first use of any `SourceLoc`) and publishes the entry with a release store. Keyed by
  the addresses of the `source_location` strings and the line, which are never
  dereferenced after the entry was made (a module may be unloaded). No entry is made
  while the library is inactive; a full table leaves further coroutines with
  `svkt_name` (a flag set under the mutex keeps them off the mutex afterwards).
  **Name length.** The lifetime zone's location is registered under the whole name
  (up to 255 bytes; made once per function on a 256-byte stack buffer); the fiber
  gets its first 47 bytes, the size of a fiber-table entry's name. A consumer that
  finds a fiber's name to be the beginning of its lifetime zone's name takes the
  zone's (the viewer does, section 4 "Timeline"), so two functions that share their
  first 47 bytes are still told apart without a larger fiber table. Consumers that
  read only track names (`svkt` CLI, Chrome JSON) show the 47 bytes.
  `short_function_name` accepts a lambda marker that the cut truncates, so the viewer
  shortening a cut name again leaves it as it is.
  **Lambdas** (`svkt::coroutine_name`, same header): a lambda coroutine as g++ or
  clang report it is named `fn::<lambda:LINE>` after the function around it
  (`<lambda:LINE>` at global scope) when the compiler reports a line. Their own text
  repeats that function's parameter list in front of the lambda's part, so the part
  that matters was the first to be cut off; clang prints the same text for every
  lambda of a function (`f(int)::(anonymous class)::operator()(int) const`), and g++
  for a generic lambda puts the mangled name of a coroutine frame into it. The line is
  the lambda's first (clang) or last (g++) line; nested lambdas are named after the
  outermost function, and two lambdas on one line share a name. MSVC's text is kept:
  it has no parameter list and numbers the lambdas of a function
  (`fn::<lambda_1>::operator ()`), and its lines are not usable for this (none before
  19.5x; inside a function template the template's first line for the function and
  every lambda in it). A lambda marker counts only outside every bracket: a function
  that takes a lambda or is instantiated with one (g++ `[with F = main()::<lambda()>]`)
  is not a lambda. Texts measured with g++ 13, clang 18, MSVC 19.38 and 19.52 are
  the `static_assert`s in `func_name.hpp`.
* Example: a small thread-pool scheduler + task type hopping threads, plus an
  example using explicit fibers with a foreign-style task type.
* As implemented, `TracedPromise` also records one **lifetime zone** per coroutine
  (depth 0 on its fiber track, named after the fiber; its location is the coroutine's
  site, or one shared location without a site), so zones inside the
  coroutine sit at depth ≥ 1 and flow ends always have a zone to bind to.
* Destroying a `Fiber` that is still entered on the calling thread leaves it (also
  below other entered fibers; the slices still nest). Destroying it while it is
  entered on another thread is a usage error. `TracedPromise`: if
  `unhandled_exception()` rethrows, `final_suspend` is never evaluated; the fiber is
  left when the frame is destroyed (on the thread the exception escaped on), and the
  lifetime zone ends at destruction. If an enclosing `TracedPromise` suspends, or an
  enclosing `FiberScope` ends, before that (a generator or task declared outside the
  `try`, then a `co_await`), its leave by identity leaves the escaped fiber too, so the
  thread does not keep running in either and the enclosing coroutine can be entered on
  any thread again; the escaped frame's later destruction finds its fiber released.
  What remains: between the `catch` and that leave, the enclosing code's events record
  on the escaped fiber's track (the mixin has no hook in the resumer). A coroutine
  destroyed while suspended likewise ends its lifetime zone at destruction.
  Because of the leave protocol, a `note_wake()` made by an executor *inside*
  `await_suspend` binds its flow point to the thread's current zone.
* **Async zones** (`svkt::AsyncZone`, `SVKT_ASYNC_BEGIN(az, "group").name(name)`; asked for to
  show commands from a client, which begin on one thread, end on another and overlap). One
  async zone is a `Fiber` of kind `FiberKind::Async` named after the group plus one zone
  (`ZoneN<256>`, the fixed-buffer one of `SVKT_ZONE_NAMED`) at depth 0 on it, held in
  place in the `AsyncZone` (begun by the macro, ended by `end()` or destruction,
  begun again for the next one; not copyable or movable, since a `Fiber` is not). **Why a
  fiber per operation and not one track for the group** (e.g. the custom kind, which no
  client sends deliberately): the zones of one track must nest, and the reader moves a zone
  that overlaps its neighbour at the same depth to an overflow row (2 "per track");
  overlapping commands on one track would be drawn as a main row plus "overflow" rows. One
  fiber per command gets what fibers already have: the group packs overlapping ones into
  rows, its header strip counts how many are in flight, `FiberScope` puts a worker's zones
  on the command's row with a linked slice on the thread, and the reader's related search
  crosses between them. **Marked as async** (requested, since a command is not a
  coroutine): its track goes out as `TrackKind::Async` (PROTOCOL 4, minor revision 1)
  instead of `Fiber`. The client keeps the kind in bit 61 of the track id (1.2), so nothing
  else stores it. The reader's `Track::is_fiber()` is true for both kinds (packing,
  slices, related search unchanged) and `is_async()` tells them apart; the viewer gives an
  async group the A chip and amber names, labels its slices `async: <name>` and its rows
  "N async", and says "async" where it says "fiber" for a fiber; Chrome JSON and the CLI
  say "async". A reader that predates revision 1 shows each one as a custom track of its
  own (a track header per command, not packed), which is what PROTOCOL 4 asks of unknown
  kinds. The cost is that of a fiber:
  ~110 ns per begin + end on MSVC 19.52 (a fiber-table entry, a zone, the FiberEnd record;
  a runtime-named zone alone is ~35 ns), and at most `max_fibers` running at once keep their
  name. The macro puts the group, a string literal, into the call site's static location as
  the zone's name: the open-zone stack holds only a location id (1.4), so a running async
  zone is shown under the group name, and the runtime name (a `Payload`, written with the
  Zone record at the end) replaces it when it ends; an empty runtime name keeps the group's.
  Evaluation: the `AsyncZone` expression only when the macro is compiled in (a stripped
  level evaluates nothing, the chained calls included); the chained calls (`.name(n)`,
  `.arg(k, v)`, ...) go to the `AsyncZone` and do nothing unless it is open (an invocable
  name is called only then); a
  zone filtered out at run time or an inactive library leaves no fiber
  (`tests/client/test_api.cpp` "AsyncZone", `macro_patterns.inc`, `examples/commands.cpp`).
  Viewer side, one change: a fiber name counts as cut off (and the depth-0 zone's name is
  used as the full name, 4 "Timeline") only when it is empty or at least 44 bytes long, so a
  command "Commands reset" in the group "Commands" no longer becomes a group of its own.

### 1.9 Counters, statistics, flow ids

All counters are per thread-table slot, written by the owner, summed by `stats()`.
`new_flow_id()` uses PROTOCOL §5.4 with `counter = (thread_slot << 40) | ++local`.

### 1.10 C API (include/svkt/svkt_c.h)

Plain C mirroring the API: `svkt_init` (config struct), `svkt_shutdown`,
`svkt_loc_register(name, function, file, line, color, level)` → `uint32_t` loc id
(copied/interned once), zone begin/end via a caller-held `svkt_zone_ctx`, runtime
name/args setters, instant/plot/message/frame/flow, severities (`svkt_instant_sev`,
`svkt_message_sev`, `svkt_zone_severity` with `SVKT_SEVERITY_*`; the level comes from the
loc, so a warning that must outlive demotion needs a Critical loc), fibers (`svkt_fiber_create`,
`svkt_fiber_zone_begin`…), `svkt_save`, `svkt_export_chrome_json`,
`svkt_new_flow_id`. All strings are UTF-8, including the paths of `svkt_save` /
`svkt_export_chrome_json` and `save_directory`.

Only the static library `svkt` is built and the declarations have no export attribute, so
the C API serves C code (and other code) linked against it. A ctypes / cffi / P-Invoke
binding needs a shared library, which the build does not provide yet (whether to add one,
with an export macro and a size-taking `svkt_config_init`, is an open decision). Until
then a user builds their own: a DLL that links `svkt` and lists the `svkt_*` functions in
a `.def` file (the `EXPORTS` entries also pull `c_api.obj` out of `svkt.lib`;
`WINDOWS_EXPORT_ALL_SYMBOLS` alone exports nothing from a static library), or on Linux a
`.so` linking `svkt` built with `POSITION_INDEPENDENT_CODE` under `-Wl,--whole-archive`.
`struct_size` lets `svkt_init` accept a smaller (older) `svkt_config`: it copies that
many bytes over the defaults. For that to hold, fields are only appended and the struct
never ends in implicit tail padding (`reserved0` fills it now; `static_assert` in
`c_api.cpp` and the C test, "end of the last member == sizeof", so it holds on 32-bit ABIs
too): an appended field always starts at or after every older `sizeof`, never in bytes an
older caller left as padding. A `struct_size` that does not reach `process_name` (0: never
set) makes `svkt_init` fail rather than read past a smaller struct. Callers that fill the
struct by hand zero it first. `svkt_config_init` writes `sizeof(svkt_config)` of the
library's header, so a binding must use the struct layouts of the same header version.
`svkt_stats` starts with a `struct_size`
too, which the caller sets: `svkt_get_stats` writes at most that many bytes (nothing if it is
0) and returns the number written in it, so a counter added later never overruns an older
caller. `svkt_c_api_version()` returns the `SVKT_C_API_VERSION` the library was built with
(3 since these two, 4 since `reserved0`, 5 since the authentication fields), for a binding
that loads a library it was not compiled against. Version 5 appends two 32-bit fields
(`auth_required`, `reserved1`) and eight pointer-sized ones (user name, password, password
callback, token, token callback, `auth_user_data`, the key lines separated by `'\n'`, the keys
file) after `reserved0`, so the struct still ends without tail padding on 32- and 64-bit ABIs
(the `static_assert`s check the last field), and `svkt_stats.auth_failures`. `svkt_init`
copies the strings, wraps the callbacks (`int (*)(void* user_data, const char*...)`, non-zero =
allow) into `std::function`s (a credential cannot contain NUL, so `const char*` loses nothing)
and splits the key text into lines (empty lines and `\r` ignored); a non-NULL empty string, or
key text without a key line, is a configuration error in addition to those of `AuthConfig`
(the caller clearly tried to set something), and starts no server like those. A caller with an
older `struct_size` gets 0 / NULL for all of them. The
library version is in `include/svkt/version.h` (`SVKT_VERSION_MAJOR` / `_MINOR` / `_PATCH`,
`SVKT_VERSION_STRING`, `SVKT_VERSION` = major * 1000000 + minor * 1000 + patch), included by
`svkt.hpp` and `svkt_c.h`; the `client_library` string of Hello and the Chrome export's
`producer` are built from it, and `svkt_client_version_tests` / `python/tests/test_version.py`
fail when it disagrees with the CMake project version or the Python package.

### 1.11 Process metrics (src/client/metrics.cpp)

On by default (`metrics_interval_ms = 100`, 0 = off). A library thread `svkt-metrics` samples
process-wide OS counters (this process only, summed over its threads) and the CPU and memory use
of the whole machine (`sys.machine.*`), and records them as ordinary counter records named `sys.*`, through
the same path as `SVKT_PLOT` on an application thread: no wire or file format change, and the
reader, viewer, saves and Chrome export handle them as they handle any counter.

Why a thread of its own: the reads are syscalls, so they cannot run on application threads,
and the service thread never records (`TlsDead`: a recording thread may park on the pool lock
at attach, which the service must never do, 1.2). The metrics thread is an ordinary recording
thread: one thread-table slot, at most one partly filled chunk, its track named `svkt-metrics`
(counted in `stats().threads`; it has no zones, so the viewer hides its track). It starts
after the service in `init()` and stops with it (`stop_lib_threads`: both are told to stop
before waiting for either); the service and metrics threads share the start / stop / atexit /
fork handling (`LibThread`). `metrics_interval_ms` is clamped to 10 ms .. 1 h. The test
config turns it off (it would change the thread and event counts other tests check);
`tests/client/test_metrics.cpp` covers it.

Metrics: the cheapest calls with the most information per platform, not a common set.

| Windows | Linux | Kind |
|---------|-------|------|
| `sys.mem.working_set MiB` (GetProcessMemoryInfo) | `sys.mem.rss MiB` (/proc/self/statm) | gauge |
| `sys.mem.private MiB` (commit charge) | `sys.mem.anon MiB` (resident anonymous = resident − shared) | gauge |
| `sys.cpu %`, `sys.cpu.kernel %` (GetProcessTimes) | the same (getrusage) | rate, 100 = one core |
| `sys.machine.cpu %`: whole machine, all processes, non-idle (GetSystemTimes: kernel − idle + user) | the same (/proc/stat `cpu` line: user + nice + system + irq + softirq; not iowait, steal) | rate, 100 = one core |
| `sys.machine.mem.used MiB`: whole machine, physical RAM in use (GlobalMemoryStatusEx: total − available; available = standby + free) | the same (/proc/meminfo MemTotal − MemAvailable, as `free`) | gauge |
| `sys.page_faults /s` (soft + hard) | `sys.page_faults /s`, `sys.page_faults.major /s` | rate |
| — | `sys.ctx_switches.voluntary /s`, `sys.ctx_switches.involuntary /s` (getrusage) | rate |
| `sys.handles` (GetProcessHandleCount) | `sys.threads` (/proc/self/stat) | gauge |
| `sys.io.read MiB/s`, `sys.io.write MiB/s` (GetProcessIoCounters: file, device, network) | the same (/proc/self/io rchar / wchar: all read / write calls, sockets and pipes included) | rate |

All rows but `sys.machine.*` count this process alone; the viewer's help texts say so.
`sys.machine.cpu %` is on the same scale as `sys.cpu %` (a machine with 8 logical cores reads
up to 800), so the two plots compare directly: the difference is everything else on the machine.
`sys.machine.mem.used MiB` leaves out the file cache the OS can drop (it is available), so it
rises with allocations, not with file reads; near the installed RAM the machine pages or swaps.
The installed RAM and the core count are not metrics (constants): the SystemInfo message
(PROTOCOL 4) carries them once per connection and file, gathered at `init()`
(`os::system_info()`: registry / RtlGetVersion / GlobalMemoryStatusEx on Windows, os-release,
uname, /proc/cpuinfo, /proc/meminfo on Linux) and written by `WireEncoder::hello()` right after
Hello. Applications add entries of their own with `svkt::set_system_info(key, value)` (version,
configuration): a process-global `AppInfo` (mutex, never destroyed, so it works before `init()`
and across shutdown / init) with a version counter; the server thread compares it with the
version it last sent in its 100 ms open-zone step (one atomic load) and resends the complete
SystemInfo after a change, which the reader takes as replacing the earlier one. The viewer scales `sys.machine.mem.used MiB` to the RAM and `sys.machine.cpu %` to
logical CPUs × 100 (`Timeline::system_counter_ceiling`), so the plot shows how full the machine
is; process metrics keep their own scale.

Cost per sample: Windows 6 calls, Linux `getrusage` plus 5 `pread`s of /proc files kept open
(a file that cannot be opened leaves its metrics out), all on the metrics thread; nothing on
application threads (not measured separately). Left out because they are not cheap: the thread
count on Windows (a system-wide snapshot), the open file descriptors on Linux (a directory
scan), per-thread CPU. Caveats: the resident set includes the chunk pool (it is pre-touched,
`chunks_total × chunk_size`); Windows advances CPU times in clock-interrupt steps (15.6 ms
per thread by default), so one 100 ms window of one busy thread reads 78..109 %.

Levels and retention: a counter record is 32 B (16 B header + time + value). At the default
intervals Windows writes 106 records/s (10 metrics × 10 samples + 6 rate averages, 3.4 KB/s)
and Linux 139 (4.4 KB/s): kept at Important, that would fill the 8 MiB long-term tier in under
an hour. So most samples are recorded at Detail (tier 0 only) and one about every
`metrics_important_ms` (due after `metrics_important_ms` − half an interval, so timer jitter
never skips one; 0 = none) at Important, which the long-term tier keeps: 10 records/s on
Windows (1.2 MB/h), 13 on Linux (1.5 MB/h), so the metrics alone fill the default long-term
tier in 5.5-7 hours of an otherwise quiet process. A gauge sample is
recorded once, at the one or the other level. A rate is the increase over the window that
ends at the sample divided by its length (the viewer's step plot therefore draws it one
interval late); an important sample records, first, the rate averaged since the previous
important sample at Important, then the interval rate at Detail with a later timestamp, so
the plot follows the interval rates while tier 0 holds them and the one-second averages once
only the long-term tier does (one record when both windows are the same). Each metric has
two source locations (Detail, Important) with the same name, which the reader merges into
one series. A total that goes backwards (a 32-bit count that wrapped) skips that rate.

Python client: not implemented (STATUS follow-ups).

---

## 2. Reader library (`svkt_reader`)

Used by the viewer and CLI; no GUI dependency.

* `StreamDecoder` — incremental framing over arbitrary byte chunks; typed decoding
  of every message and record kind; skips unknown types/kinds/arg types; tolerates
  truncation; never crashes on malformed input (fuzz-style tests).
* `FileReader` / `FileWriter` — multi-stream `.svkt` container.
* `Connection` — TCP client: connect, handshake, receive thread → decoder; sends
  Ping every 1 s (heartbeat + offset estimation, min-RTT), SaveRequest,
  SetStreamLevel, Bye. It sends nothing after its stream header before the producer's
  first message, and the state `Streaming` and the first Ping wait for `Hello`, not for
  the producer's stream header (PROTOCOL 3.1 rule 4: that is how a producer that requires
  authentication tells a consumer of revision 4 from an older one, which pings at once). Hands decoded batches to the model through a **bounded**
  queue: when full, the network thread stops reading the socket, so TCP backpressure
  makes the producer lap and report `Dropped` (the correct overload path).
  Responses not taken are bounded too (1024, each message text cut to 4 KiB at a
  UTF-8 boundary; beyond that the oldest half goes, logged once): a producer may
  send them unasked and `svkt capture` never takes them. A host name is looked up on a detached helper thread that shares only its
  result, so a stop or a closing viewer does not wait for a name service that does
  not answer (`getaddrinfo` cannot be interrupted; glibc retries 5 s per server,
  Windows takes about 10-15 s); a dotted quad needs no helper.
* Authentication (`auth.hpp`, `keys.cpp`, `connection.cpp`; PROTOCOL 3.3). `ConnectionOptions::auth`
  (`AuthOptions`: user name + password, token, `key_file`, `use_default_keys`, `method`,
  `allow_cleartext_network`) answers an `AuthRequest` that is the producer's first message with
  exactly one `AuthResponse`; a later `AuthRequest` is ignored, none goes into a batch (so the
  model and capture files never see it), and a malformed one fails the connection.
  * Method order (automatic, `method == 0`): key (`key_file`, else the default key file when
    `use_default_keys` is set and it loads), token, password, each only if offered and set;
    `method != 0` allows only that one. The key is loaded lazily, once per connection: an
    explicit `key_file` that does not load fails the connection with the loader's message
    (`NoCredentials`), a default key that does not load is skipped with a log line. The
    consumer nonce comes from the OS CSPRNG; the signature is over the 84-byte `M` of PROTOCOL
    3.3. Lengths and UTF-8 are checked before sending: a credential the producer would refuse is
    never sent.
  * Cleartext rule (consumer rule 5): a password or token goes only to a loopback peer (127.x)
    or through an `ssh://` tunnel whose local port is served by a process of this user
    (`Connection::check_tunnel_peer`, `net::local_peer_owner`: Linux the uid of the
    /proc/net/tcp row with a non-zero inode (a row with inode 0 is still in the listener's
    accept queue and shows uid 0 before Linux 6.17: tried again for up to about 50 ms, then
    unknown), Windows `GetExtendedTcpTable` owning pid and token user SID; checked once per TCP
    connection, right before a password or token would go through the tunnel, so a connection
    that sends neither (no authentication, the key method) is never delayed or failed by it;
    another user's process fails the connection with "the ssh tunnel's local port N is
    answered by a process of another user, not by ssh", an owner that cannot be found out counts
    as a network peer), unless `allow_cleartext_network` is set; otherwise it is not sent,
    `auth.cleartext_blocked` is set and, if nothing else is left, the connection fails with "not
    sending a <token|password> unencrypted to <host>: use an ssh:// endpoint, or allow it
    explicitly" (through a tunnel whose owner cannot be checked: "not sending a <token|password>
    through the ssh tunnel: which process serves its local port cannot be checked on this system
    (allow it explicitly)"). While ssh logs in, the tunnel's local port (chosen free, and visible
    on ssh's command line) is not ssh's yet, and another local user could listen on it. Such a
    process, on a connection that is not checked, could feed the consumer a fake trace, or relay
    the key challenge to the real producer (SECURITY.md "The producer does not authenticate
    itself"), as any producer that is not the real one could. Tests play the owner with
    `net::peer_owner_hook` (internal `net.hpp`), as `net::resolve_hook` plays name lookups.
  * Fallback by reconnect: `Error{AuthFailed}` for one method opens a new TCP connection to the
    same address (through the same tunnel's local port) and sends the next untried candidate,
    at most once per remaining method, with the log line "authentication with <method> was
    refused; trying <next>"; the refusal that triggered it is not put into a batch. A producer
    allows one response per connection (PROTOCOL 3.3), so another attempt needs another
    connection. `AuthUnavailable`, `Busy` and other errors end the attempt without fallback.
  * `ConnectionStatus::auth` (`AuthStatus`): `outcome` (`None`, `Sent`, `Accepted` = Hello after
    our response, `NoCredentials` = nothing usable for any offered method (nothing sent),
    `Refused` = `AuthFailed` for the last candidate, `Unavailable`), `offered` (bit set of the
    offered ids 1 .. 31; ids 0 and >= 32 are ignored), `used`, `tried`, `automatic` (the last
    response used the default key, not a credential the user set), `cleartext_blocked` and
    `credential_unusable` (`NoCredentials` because a credential that was set cannot be used: an
    explicit key file that does not load, or a value over a limit or not UTF-8; the error says
    which). `outcome` is per connection: a leftover `Sent` is reset to `None` when a fallback
    connection starts. UIs
    decide by it, never by the error text, and `ConnState` has no new state (the exchange takes
    milliseconds inside `Handshake`). Errors: `AuthFailed` → `Failed`, "authentication failed
    (<method>)"; `AuthUnavailable` → `Failed`, "producer could not check the credentials:
    <text>"; `AuthRequired` → `Closed`, "producer requires authentication: <text>" (outcome
    stays as it was); `Busy` after an accepted response keeps its text and counts as `Accepted`;
    a close while `Sent` without Hello or Error (the producer's reply may have been dropped from
    its linger list) → `Failed`, "the connection was closed during authentication". Hello
    without an `AuthRequest` while credentials were set explicitly logs "the producer did not
    ask for authentication". `AuthFailed` / `AuthUnavailable` (and `Busy` counting as
    `Accepted`) are a verdict only before Hello on a connection that sent a response; after
    Hello they are ordinary errors, with no fallback. An `AuthRequest` read together with an
    Error is not answered, and queued requests go out only after Hello. An exception on the
    network thread fails the connection ("internal error: ..."; one from the key loader: "key
    file <path> cannot be read (...)", `credential_unusable`) instead of ending the process.
  * Locking: the decoder callbacks run under `mu_` and only record (nonce, offered ids, the
    error); `run()` chooses the method, loads the key, signs and sends (`net::send_all`, inline,
    not through the outgoing queue) outside `mu_`, so `status()` from the UI thread never waits
    for a key load or a send. Secrets never go into the endpoint string, a log line or a status
    text; the response buffer is wiped after sending and `KeyPair` wipes its seed. The network
    thread wipes the password and token in its options and drops the key (wiping the seed) when
    the session ends, whichever way, not only in `~Connection` (a viewer keeps ended sessions).
  * Private keys (`load_private_key`, `parse_private_key` for fuzzing): unencrypted OpenSSH
    `openssh-key-v1` files of type `ssh-ed25519` (what `ssh-keygen -t ed25519 -N ""` writes),
    read with `read_small_regular_file(path, 16 KiB)`, LF or CRLF, base64 lines of any length;
    cipher and KDF `none`, one key, equal check values, and the public key in the public blob,
    in the private section, in the second half of the 64-byte private value and derived from
    the seed all equal; padding `01 02 03 ...` of any length (as OpenSSH reads it: ssh-keygen
    writes less than a block, other writers a whole block more), the section a multiple of 8;
    every length bounds-checked. Messages start with `key file <path>`: "is protected by a
    passphrase, which is not supported: create a key without one for svkt: ssh-keygen -t ed25519
    -N "" -f <default key path>" (`-f` names `default_key_path()`, never the file the user named,
    which may be their ssh identity, also when the named file is the default one: ssh-keygen asks
    before overwriting it, and without `-f` it would offer `~/.ssh/id_ed25519`; no `-f` only
    without a default path), "is
    not an Ed25519 key" (also a legacy PEM file), "is not a regular file of at most 16 KiB", "does
    not exist", "cannot be read (...)" (on Windows also "(not a valid UTF-8 path)": the loader
    never throws), "is not an OpenSSH private key". No ssh-agent and no passphrase-protected files: each needs its own
    code (the agent protocol over a socket / named pipe; bcrypt-pbkdf + AES-CTR), and an agent
    signs plain Ed25519, so it can be added without a wire change (STATUS item 34). No permission
    check on the key file.
  * Where keys and credentials come from: `default_key_path()` is `config_directory()` +
    `id_ed25519`, the directory of the viewer's settings (`%APPDATA%\svkt`, `$XDG_CONFIG_HOME/svkt`
    if that is absolute, else `~/.config/svkt`); only CLI and viewer set `use_default_keys`, the
    library default is off. `~/.ssh/id_ed25519` is never used unless named: as a default the
    consumer would show that public key to, and sign challenges for, any endpoint that asks,
    including a fake producer (a relay into every producer that trusts that key), and tests would
    depend on the developer's `~/.ssh`. `auth_from_environment` fills unset fields from
    `SVKT_AUTH_USER`, `SVKT_AUTH_PASSWORD`, `SVKT_AUTH_TOKEN` and `SVKT_AUTH_KEY`
    (`environment_utf8`: the wide API on Windows).
* `Discovery` — multicast listener + local registry scanner; dedupe by instance_id.
  The address listed is 127.0.0.1 once the producer was seen on loopback (registry,
  127.x source), else the source of its datagrams (PROTOCOL 7.1): forcing loopback
  for every local producer listed one bound to a single interface, or one in a
  container on a bridge network (same `boot_id`, so the same clock domain), at an
  address nothing listens on. A local entry moves only to loopback or to another of
  this machine's addresses, never to an announcement from elsewhere. Registry files
  (PROTOCOL 7.2) are opened with `O_NOFOLLOW | O_NONBLOCK` and checked with `fstat`
  on the open descriptor: a check by name followed by `fopen` let another user swap
  a FIFO in between and block the scan, and with it `stop()`, for good. A file of a
  pid that is not alive is hidden, and deleted only when it is this user's (POSIX
  owner = euid) and at least 60 s old: pids are per PID namespace, so a root consumer
  in a container sharing the directory deleted every host producer's file. Leftovers
  of another user's crashed producers stay until that user's consumers remove them.
* Producers on another machine (`ssh.hpp`): the stream has no encryption (and authentication
  only if the producer requires it) and producers listen on loopback (1.7), so the consumer
  goes through the system's `ssh` client,
  run as a child process. A library (libssh2) was not used: the user's `~/.ssh/config`, keys,
  agent, known hosts and jump hosts work as they do in a terminal, and the consumer gets no
  cryptography of its own. The price: `ssh` runs without a terminal (`BatchMode`), so a login
  that needs a password, a passphrase or a host key confirmation fails (with ssh's message and
  a hint) instead of asking.
  * Endpoint `ssh://[user@]host[:port]` (`parse_endpoint`): `port` is the producer's port there,
    as in `host:port`. (A first version had the ssh port after the colon and the producer's
    after a slash, as URLs do; the first address typed in a trial was `ssh://host:47474`, meaning
    the producer.) The ssh port, like the key or a jump host, is not part of the address: it
    belongs to the host's entry in `~/.ssh/config`. User and host are restricted to
    `[A-Za-z0-9._-]`, not starting with `-`, and the destination follows `--`: they end up on
    ssh's command line, where anything else could become an option (`-oProxyCommand=...`).
  * `-o ControlPath=none`: with connection sharing configured (`ControlMaster`), `ssh -N -L`
    would only ask the master to forward, the listener would live in the master, and ending
    our ssh would leave an open forward to the producer's port behind. The
    cost: a login of its own each time, so authentication must work unattended even where a
    master is up.
  * Tunnel: a `Connection` with `via_ssh` starts `ssh -N -L 127.0.0.1:<free local
    port>:127.0.0.1:<port>` on its network thread, retries the local port until the login is
    through (or ssh ends: its last stderr line is the error), and ends ssh when the thread
    ends. On a stop it half-closes after the Bye and waits (at most 0.5 s) for the producer's
    end to close before ending ssh, which could otherwise lose the Bye. The connection fails
    when its ssh is no longer running (checked twice a second): a socket without it is not the
    tunnel. What ssh printed before the first stream byte (a server's banner, its own warnings)
    is dropped then and never reported as the cause of a later end; before any byte it is the
    cause ("open failed": nothing listens on that port there). Known gap: the local port is
    chosen, released and bound by ssh only after the login, so another local program can take
    it in between; that is noticed when ssh then fails to bind and ends, not before.
    SVKT authentication happens inside the stream after the tunnel is up, so both hurdles apply
    to a tunnelled consumer (the ssh login, then the producer's credentials), and a password or
    token is encrypted on the wire by ssh; a fallback reconnect (above) goes through the same
    tunnel.
  * Listing (`SshDiscovery`, one thread and one login per host): a shell command prints the
    registry directory of that machine (PROTOCOL 7.2) between marker lines, 150 times 2 s apart,
    then the login ends and is started again. Linux: a `sh -c` loop with `od` for the bytes and
    `/proc/[0-9]*` for the live pids (a producer whose pid the login cannot see, with `/proc`
    mounted `hidepid=2` or in another PID namespace, is left out). Windows: PowerShell (`-EncodedCommand`, the same for
    cmd.exe and PowerShell login shells), which leaves out dead pids itself. The system is not
    known beforehand: the POSIX command goes first and is free of characters cmd.exe acts on
    (`& | < > ^ %`), so on a Windows machine it only fails to find `sh`; a listing whose
    `uname -s` is MINGW / MSYS / Cygwin (Git's `sh` on that machine's PATH) is discarded for
    the Windows command too. The loop is bounded, so a listing whose viewer died ends by
    itself within 5 minutes even where a closed pipe does not end it. `RegistryDumpParser`
    takes the output in pieces and is bounded (line length, file size, entry count). The
    registry directory is writable by every user of that machine, so the command prints at
    most 4097 bytes of a file (`od -N`; PowerShell checks the length): a planted huge file or
    a link to one costs one rejected entry, not a transfer. A command that hangs there (a FIFO
    swapped in after the `[ -f ]` check blocks `od`, and plain `sh` cannot open it without
    blocking) is cut by a watchdog: once the first listing header has arrived, a login that
    prints nothing for max(15 s, 3 list intervals) is ended, reported as failed (its list is
    cleared) and retried; the blocked `sh` / `od` stay on that machine until the FIFO is
    opened. The output is read without loss
    however large it is (a machine with thousands of processes has a long pid line): stdout is
    taken from the pipe in pieces of at most 64 KiB, only stderr keeps just its latest part.
  * Child processes (`process.hpp`, internal): started without a shell, argv[0] looked up in
    PATH only (not the current directory), stdin the null device, stdout / stderr pipes, no
    other handle or descriptor inherited (a socket leaking into a long-lived ssh would keep a
    producer connection open). They do not outlive the consumer: a kill-on-close job on
    Windows, `PR_SET_PDEATHSIG` on Linux (bound to the starting thread, which is why the
    connection / listing thread starts its own ssh). Linux uses `vfork` with signals blocked,
    not `fork`: no page tables are copied, so starting ssh does not stall a viewer holding
    gigabytes of trace; the child sets every signal to its default before unblocking them, so
    no handler of the consumer runs in it.
* `TraceModel`:
  * per stream (process instance): Hello, SystemInfo (`StreamInfo::system`: each key once with its
    last value, at most 256 entries), clock log + piecewise mapping, alignment
    (method, offset, rtt; PROTOCOL §2.3), user offset, string/loc tables, tracks.
    Reconnecting to the same `instance_id` merges into the existing stream. One
    source (file or connection) opens at most 4096 sessions (file stream ids) and
    creates at most 4096 streams; a Hello of a further new instance is counted as
    malformed and its session's messages are dropped up to the next Hello (hostile
    input: the alignment pass placing a new stream compares it with every stream).
    Each session maps producer string / location ids to global ones in a dense
    vector that grows only with the entries stored in it (at most 4 slots each, plus
    256), other ids in a hash map: one record naming id 0xFFFFF must not commit
    megabytes per session. The tables count in `memory_usage()`.
  * Stored times are **stream-local monotonic ns (int64)**; the per-stream offset
    is applied at query/render time. The mapping adds the bracketing sample's
    monotonic ns as an integer and puts only the tick delta from it through double,
    so times keep 1 ns resolution at any producer uptime (a double sum would round to
    2 ns and more once the monotonic clock passes 2^53 ns, 104 days).
  * Ticks are mapped when a record is ingested. `Events` holding ticks newer than
    the stream's newest ClockSync are **held back** (in arrival order) until a
    covering sample arrives and are then interpolated, instead of being extrapolated
    with a slope that may have changed (PROTOCOL §2.2). Forced out with
    extrapolation at HistoryEnd / Goodbye / end of source / `flush_pending()`, after
    250 ms on a live source, or beyond 64 MiB per stream. Identity clocks (Python:
    ticks are monotonic ns) never wait; Python on Windows 3.8 / 3.9 (ticks + a
    constant offset, §5) waits for its next sample, which it sends every 100 ms. Effect measured on WSL2 (multi-process
    example, ~2400 cross-process flow chains per run, together with the 10 Hz
    ClockSync): before, chains ran backwards in time by up to 3 ms; after, the
    largest backward step over 30 runs was 0.37 ms (in most runs none). The
    residue is interpolation between samples while WSL2 steps the rate by ~5 %;
    on Windows and native Linux it is in the microseconds.
  * per track: zone lanes per depth stored in **chunked** storage (blocks of e.g.
    16K zones, each block with min_begin / max_end; a lane's first block reserves
    room for 4 zones, later blocks 1024, then doubling, so hundreds of thousands of
    short-lived tracks stay cheap), sorted by begin. Between
    HistoryBegin and HistoryEnd append unsorted and sort/merge once at HistoryEnd
    (or earlier by `flush_pending()`, before a save / export: the rest of the
    history then merges into the rows as a reconnect's history does);
    live: append fast path, small per-lane "late" buffer merged once per frame.
    Duplicates (same depth/name, overlapping, begin and end within 1 µs — exact
    equality cannot survive re-mapping across reconnects) are dropped. The merge
    scans a late zone's candidates directly while there are at most 32, then (many
    zones at one timestamp: a coarse clock or hostile input) through an index by
    (name, loc, flags) built once per merge, walking at most 256 entries of a key;
    the overflow rows look at most 256 zones within the tolerance per row. Only
    hostile input exceeds these; there a re-sent copy may be kept twice. A zone that
    overlaps a neighbour at the same depth goes to an **overflow lane** (enforces the
    non-overlap invariant instead of trusting producers). CROSS_CONTEXT zones go to
    the overflow lane. Overflow rows are packed first-fit up to 32; the last one is
    the overlapping catch-all row: once it overlaps, a zone is inserted there without
    an overlap scan, and lookups / drawing skip its blocks and 64-zone groups that
    end before the time in question (its search window, the longest zone held, is
    recomputed on eviction). Depth-lane growth is bounded per model: all tracks together
    may allocate 65536 lanes plus 4 per zone stored in depth lanes; a zone whose
    depth would exceed that allowance goes to the overflow rows (still counted and
    shown, keeping its recorded depth). This bounds memory amplification from hostile
    input (sparse huge depths); real nesting of thousands of levels is unaffected.
  * compact zone: `{int64 begin, int64 end, u32 name (global interned string id),
    u32 loc, u32 payload_ref (args/flows; 0 = none), u8 level, u8 flags (incl. the
    severity bits), u16 depth}` (32 bytes); args/flows in a per-stream arena.
  * open zones per track (provisional, replaced per OpenZone set / by real Zones).
  * FiberSlices stored as zones in the OS-thread track's lanes (with fiber link).
  * instants, messages, frames: chunked arrays; counters: per series with a
    min/max/count summary pyramid (blocks of 64 and 4096 samples) for LOD; summaries
    ignore NaN samples (`fmin`/`fmax`). The series' `min_value()` / `max_value()`
    cover every sample ingested, evicted ones included (eviction folds a block in
    before dropping it). The viewer scales each plot from 0 to the series' highest
    finite value (from its lowest, if below 0), fixed over the whole trace, so
    panning and zooming never rescale it; non-finite values are clamped to the
    plot edges. A counter
    sample is `{t, value, track}` (the global index of the recording track), so
    per-thread samples of one counter name stay apart (also through save/reload and
    in the Chrome export). Re-sent duplicates (reconnect, demotion) of instants,
    messages, frames and counter samples are detected per (track, content, time
    within tolerance), using a per-type key hash and a sorted index of the stored
    tail, so many items at the same time stay O(log n) per lookup.
  * flows: flat append-only array `{flow_id, t, track, depth, phase, bound_zone?}`
    + open-addressing map `flow_id → first index` with intrusive next links; binding
    lazily at query time (PROTOCOL §5.4). `flow_chain(id, max_points)` selects the
    first points of a chain by cheap keys and binds only those (`flow_chain_size(id)`
    gives the total), so a chain of millions of points costs the viewer a bounded
    amount per frame. Duplicate flow points (re-sent data) follow the zone and series
    rules: zone-bound points are duplicates only for the same zone (same depth, name
    and loc, overlapping, begin and end within the tolerance); standalone and instant
    points are duplicates if they are exact copies, or, for a point that is late on
    its track, tolerance copies of a stored point of an **earlier ingest epoch**. Each
    session (connection or file stream) has an epoch, renewed at Hello and at
    HistoryBegin, because a producer sends each record once per connection; points of
    one epoch are never tolerance-matched against each other, whichever `ingest()`
    call they arrive in (so distinct points of a burst within 1 µs are all kept). The
    epoch lives in `FlowIndexEntry` padding (16 B).
    Candidates come from the track's time index (bounded scan), so the cost does not
    depend on the chain length.
  * `BlockSeries` items (instants, messages, frames, counter samples) follow the same
    epoch rule (`BlockSeries::equal_tol`): a late item is a tolerance copy of a stored
    one only if it comes from another ingest epoch; exact copies are duplicates in any
    epoch. The epoch sits in each item's former padding, so the sizes stay (Instant 32,
    LogMessage 32, FrameMark 16, CounterSample 24 bytes); LogMessage, FrameMark and
    CounterSample keep only its low 16 bits (two epochs 65536 apart then do not tolerance-match: a
    re-sent copy is kept, which is harmless). The epoch is not part of `==` or of
    the key hash.
  * Severity (PROTOCOL §5.1, flags bits 4-5): the decoder gives every record that has
    flags a `severity` (`record_severity()`: the reserved value 3 reads as Error). The
    model keeps it in two bits of each item's flags byte (`zflags::SeverityMask`
    0xC0, the wire bits 4-5 being taken by FiberSlice / Open in `zflags`), read with
    the item's `severity()` member (Zone, Instant, LogMessage, FrameMark,
    CounterSample, FlowPointData; `ResolvedFlowPoint::severity`). No item grew: Zone
    and LogMessage use spare flag bits, FrameMark a padding byte, CounterSample keeps
    only the low 16 bits of its epoch (like LogMessage) for a flags byte;
    FlowPointData grew from 56 to 64 bytes. Points of a zone's / instant's flows
    block are Info (the severity is the zone's). Items that differ only in severity
    are never duplicates (`==`, the key hashes and `ZoneLane::dup_of` include it), so
    an error zone recorded twice beside an identical info zone goes to an overflow
    row. `Track::warning_count()` / `error_count()` are kept at ingest, duplicate
    removal and eviction (O(1) for track headers). Every series keeps a per-block
    maximum severity (`ZoneLane::Block::max_severity` and `Group::max_severity`,
    `BlockSeries::block_max_severity()`, maintained where items are appended, merged
    and evicted), so the searches skip tracks by those counts and blocks without a
    hit: `find_next_severity` / `find_prev_severity` (nearest warning / error strictly
    after / before a timeline time, one track or all) and `severity_items(t0, t1)`,
    which lists them in item order (time, track, kind, zone row, series, index), and
    `severity_columns(t0, t1, n)`, the highest severity per column of n (the same items,
    bucketed in one pass, for an overview strip). The flow index has no per-block
    severity (an entry is a handle; its severity lives in the point), so a track's
    standalone flow points with a severity are counted (`Track::flow_problem_count()`,
    kept with the counts) and the searches walk a flow index only when that is nonzero.
    The
    `SeverityItem` overloads of next / previous step in that order, so items sharing a
    timestamp (a coarse producer clock) are all visited; `zone_of(item)` finds a zone
    by its row position, since a `ZoneRef` (begin) can name a zero-length zone with
    the same begin. `LodItem::max_severity` keeps a merged run's highest severity
    (from the group summaries), so an error narrower than a pixel still shows.
    `save_svkt` writes the severity back into the record flags; the Chrome export
    appends `,warning` / `,error` to the `cat` of zones, instants, messages and
    frames, not counters and flows, whose `cat` is part of their identity in the
    importers (§9).
  * Known limitation of dedupe after a reconnect: the 40-bit record `seq` is not on
    the wire, so re-sent history is deduplicated by content and time within the
    tolerance (1 µs). A point, instant or zone that the live stream lost and the
    history re-sends is merged with a stored identical item of the same flow / track
    within 1 µs; exact dedupe would need `seq` on the wire (PROTOCOL §5).
  * `TraceModel::data_generation()` changes whenever ingested data may have changed
    (an `ingest()` that read or merged anything, `flush_pending()`, the end of a
    source (`finish_source`: mapping its deferred tail, ending its history or live span),
    eviction, `clear()`). Flow binding is lazy and zones can arrive after their flow points,
    so consumers caching bound flow results (the viewer's flow-chain cache and zone
    flows) refresh when it changes, rate-limited (viewer: at most every 250 ms or
    20× the build cost, within a per-frame build budget; the idle main loop redraws
    at least every 250 ms so the last change is picked up).
  * Strings: a `StringDef` with empty text defines the empty string, distinct from
    id 0 = none: a zone whose runtime name is defined as `""` keeps the empty name
    (also through `save_svkt` and Chrome export) and does not fall back to its
    source location's name.
  * `zone_at` (hover / picking) also searches the overflow rows: with an explicit
    depth it takes the latest-beginning containing zone at that recorded depth; for
    the innermost zone, the deepest containing zone (a depth lane wins at equal
    depth).
  * TierCoverage and Dropped ranges per thread (for shading).
  * Per-name statistics computed over a requested time range (visible or
    selected), keyed by name text; a background-friendly incremental global table
    is a convenience, not authoritative. Besides count / total / min / max each name
    keeps a `DurationHistogram` (`histogram.hpp`, HDR-histogram style) for
    percentiles and the distribution: values below 32 ns are exact, above that each
    power of two is split into 16 equal buckets, so a bucket is at most 1/16 of its
    values wide and a quantile (the nearest-rank bucket's midpoint, clamped to the
    exact min / max) is within about 3 %. Adding is a bit scan and an increment,
    histograms merge by adding counts (the merge by name text), and a name stores
    only the powers of two its durations span (16 counters each). Storing every
    duration instead would give exact percentiles at 8 B per zone plus a sort per
    restart, too much for whole-trace statistics that restart every second while
    live.
  * Memory budget (configurable): when exceeded during live capture, eviction
    advances common time horizons over all tracks and streams, so every track keeps
    the same span of time. Everything that ended before the horizon H is removed
    (zones that began earlier but end later stay; lane blocks are trimmed or filtered
    in place); before the low horizon L also the zones and messages below the
    level threshold (default Important; fiber slices, instants, frame marks and
    counters only go with everything). The low horizon runs ahead by at most half of
    the span still held, so the older half may be reduced to Important+, as in the
    producer's tiers. The live check never evicts the last second, so a budget too
    small for the data rate never blanks the view. Each step's length comes from the
    bytes per ns the previous step of its kind freed (the first assumes the data is
    spread evenly), growing at most twice the previous step beyond the even
    estimate; a step of everything stops at the low horizon (between the horizons
    only data at or above the threshold is left, so a rate measured there would
    carry it far into dense data), and once the low horizon is at the middle,
    moving everything's horizon by d lets the low one follow by d/2 (its rate counts
    half). Memory is re-measured after every step. Every cost of a step is
    proportional to what it evicts, not to what is retained (nor to the tracks that
    hold nothing), so a budget of 10-20 GiB evicts as smoothly as 200 MiB:
    - Tracks that hold nothing cost nothing, and dead fibers go (2026-11-26: a
      coroutine-heavy application created ~5,300 fiber tracks per second; each stayed for good at
      ~0.9 KB after eviction, so empty tracks alone exceeded a 1 GiB budget after
      ~3.5 min, and every step, `memory_usage()` and the time base walked all of
      them: budget calls of 0.2-2 s and a model at 7+ GiB). Each stream keeps a
      contiguous **held list** of the tracks that may hold data, with two keys: the
      earliest end of anything a step of everything could take (`evict_key`: lane
      fronts, instants, flow index, fiber slices) and of what a low step could take
      (`evict_key_low`: the first zone ending after the track's low horizon, by
      binary search per lane; low steps keep instants, slices and what is at or above
      the threshold, so the fibers between the horizons are not visited by every low
      step). A step scans the list (~1 ms per 250k entries) and visits only entries
      before its horizon; the time base reads the keys. `touch()` (wherever ingest
      reaches a track: `Session::track`, `get_track`, `add_flow_point`,
      `flush_track`) resets a track's keys to "unknown" (visit next step) and marks
      its cached size stale; `memory_usage()` re-measures those tracks plus 1024
      others in turn (a mutation that missed `touch()` is corrected within a cycle;
      `memory_usage_walk()` is the full walk, tests compare both). A visited fiber's
      slice index drops its front blocks whose slice zones are gone (`prune_slices`;
      an entry ending at or after the thread's low horizon is kept without a lookup).
      A track that holds nothing leaves the list; an **ended fiber** that holds
      nothing and that no stream series item names (`series_refs_`: messages, frame
      marks, counter samples, a counter series it started) is **retired** once a
      step's horizon passes its end (its last data / creation if the end time is
      unknown; records deferred for clock samples arrive well within the kept
      second): it leaves the stream's id map, its storage is freed and its slot is
      reused by the next new fiber of the same kind in the stream (`get_track` with
      the TrackDef's kind). Slots are never null, so viewer loops over `tracks()`
      stay valid; a retired slot is an ended, empty fiber (`Track::retired()`; the
      track filter and fiber packing skip it), and `track_reuse_generation()` makes
      the fiber packing re-pack (its per-index rows and labels) and drops arranged
      tracks whose producer id changed (the arrangement keeps the ids it was made
      with); the selection history skips items on such slots. Late data for a
      retired id (a re-sent snapshot) makes a new track. The track count is bounded
      by the tracks holding data (live, load_gen with ~6k fibers/s at 1 GiB: flat at
      ~455k slots, budget calls 4-9 ms; before: 1.4M tracks after 227 s and 3.8 GiB).
      Since a step visits only tracks with something before its horizon, a track's
      own horizons (`Track::evicted_before` etc.) may lag the stream's;
      `TraceModel::evicted_before(track)` etc. give the ones in effect.
    - Flow points live in a `FlowPointStore`: blocks of 16384 points (1 MiB), a point
      keeps its handle (block << 14 | slot) for its lifetime, freed slots are reused
      and an emptied block is released. Chains are linked both ways (`prev` sits in
      what was padding: still 64 B per point) and the id table (`FlowChainMap`, 1024
      shards that grow on their own) erases emptied ids, so a step unlinks exactly
      the points it drops. (Before: one vector renumbered in full after every pass,
      `compact_flows()`, 0.9-1.2 s of a 1.3 s pass at 4 GiB / 13M points, 8 s at
      10 GiB; and the vector's growth copied every point, 120-300 ms on the first
      ingest after each pass.) `flow_generation()` changes only on `clear()`; a
      handle kept across `ingest()` may name another point after eviction, so
      readers re-read handles (track index, `flow_chain`) and the viewer compares
      track and time before using one it kept.
    - Which points go: after a step, each track's flow index is swept by
      `sweep_flows` over the entries between its cursor (`flows_swept_before_`) and
      its low horizon, dropping the points that are no longer retained (the rule
      above: their zone or instant is gone). A zone evicted by the step that began
      before the cursor moves the sweep's start back to its begin (its points were
      kept while it straddled the horizon), and a step of everything sweeps from the
      front of the index up to its horizon (points of zones that were open or ended
      later, entries merged late behind the cursor). A point of a zone's flows block
      carries its zone's end and level (`zone_level`, in padding), so it is decided
      without looking the zone up, also on a track with unmerged data; only standalone
      points (bound lazily to whatever zone contains them) need the lookup and are
      kept while their track has unmerged data, until a later sweep of everything.
      (A zone-bound point whose zone is still unmerged behind a horizon goes before
      its zone, which the next step evicts after the merge. Where a change of the
      level threshold left zones of either level, zones are looked up.) A step of
      everything does not sweep the reduced range again (nothing there can go).
      Pending index entries are never swept, so no entry names a freed slot.
      `check_flows()` (tests) verifies links, counts, the index-to-point
      bijection and that nothing unretained is left before a horizon.
    - Zone blocks keep the lowest non-slice level: low steps skip blocks that hold
      only what they keep (the survivors between the horizons were scanned again
      by every step).
    - Payloads are allocated on two current pages per stream, by whether low steps
      keep the item (instants; zones and messages at or above the threshold):
      each class dies about in time order at its own horizon, so the compaction
      below (a pass over every payload holder of the stream, 115-140 ms at 4 GiB)
      is a rare fallback. A full arena (4 GiB per stream) is logged once and
      counted (`Stream::payloads_dropped()`).
    - While live, `ingest()` runs a pass in slices: it starts above the budget and
      goes down to a band below it of min(10 %, max(16 MiB, budget / 64)) (10 % of
      10 GiB in one go was seconds of work even at O(evicted)). Steps are sized by
      time: the bytes that take ~3 ms at the cost per byte earlier steps measured
      (256 KiB - 16 MiB; cold memory makes a byte dearer at a large budget, ~1.5 ms
      per MB at 10 GiB, mostly cache misses on zones, points and the id table), and
      a slice runs steps until ~4 ms are used (12 ms and four times larger steps
      while more than a band over the budget, to catch up with the data rate); the
      rest follows on the next `ingest()` (or after 20 times the cost of
      `memory_usage()`, if that is larger: very many tracks), with the pace measured
      by the earlier slices. A sliced pass logs at most every 5 s. The id table's
      shards halve when under an eighth full (a lowered budget). Zones evicted by a
      step are handled in place (copying a step's ~1M zones out first was half its
      time). An explicit `evict_to()` (CLI, screenshot, tests) still runs to its
      target in one call (at most 64 steps of at least 1/256 of the span).
    The horizons
    are derived on every call, not kept in timeline time (user offsets and alignment
    move streams between calls): H starts at the earliest end of anything still
    evictable (not `Stream::first_`, which never shrinks and includes open zones'
    begins), L at the lowest low horizon the streams recorded, clamped to the limit;
    the end of the data is clamped to 10 s after now while live (a bogus future
    timestamp would void the kept last second). A call that runs out of steps (64)
    before its target is retried on the next ingest instead of backing off as
    "cannot be evicted". The earlier policy evicted the oldest block of each lane
    (16K zones), the lowest level first, and kept the newest block of every live
    lane: a slow thread kept hundreds of seconds while a busy fiber kept seconds,
    and a Normal fiber lost everything but its newest block before an Important
    thread lost anything. Each stream and track keeps its horizons in local time
    (`evicted_before`, `evicted_low_before`, `evicted_low_level`); the viewer shades
    both ranges on every row (thread blocks, fiber groups, counters, frame sets,
    labelled in the headers) and in a bar along the ruler. Counter series keep
    whole blocks (per-block summaries) and always their newest one.
    Flow points stay while the zone or instant they bind to is retained. Payloads
    (args, flows, message text) live in a per-stream arena of refcounted pages (up
    to 256 KiB) shared by all tracks of the stream; a page is freed when nothing on
    it is referenced. A slow track's retained zones (an Important track between the
    horizons; under the block-wise policy its newest block) would leave one payload
    on almost every page a fast track filled, so evicting the fast track freed next
    to nothing (10.7 GiB held under a 1 GiB budget). Pages therefore count their
    live bytes, and eviction first compacts a stream whose mostly-dead pages (under
    half in use) hold at least a quarter of its arena and 1 MiB: the payloads left
    on them move to fresh pages and every holder's reference is rewritten (each
    reference has exactly one holder: lane blocks and pending zones, instants,
    messages); this runs before and after every step. Payload references can change
    on eviction: users re-read zones from the model instead of keeping copies
    (`RelatedSearch` re-resolves its zone). Budget checks are throttled; if nothing
    more is evictable, the check backs off until the model grows. Track objects and
    string/location tables are not reclaimed (retiring tracks would renumber global
    track indices): a track costs about 1.2 KB with a few zones and about 0.7 KB
    after full eviction (measured, 200k-fiber capture), so unbounded track churn
    (coroutines, thread-per-request) still grows reader memory O(tracks). The
    viewer's budget defaults to unlimited (`--memory-budget-mb`);
    `svkt info --budget-mb M` applies the budget once after loading a file (a file
    is read once; the model enforces the budget only while live sources are
    attached) and prints the memory after eviction and per track; the viewer's
    `--screenshot` of a file or `--synth` does the same with `--memory-budget-mb`.
    `TrackEnd` with `t = 0` (ended at an unknown time, PROTOCOL 4) sets `Track::ended`
    without an end time, and a later `TrackDef` does not revive it (eviction treats
    ended and live tracks alike: by time). Saving the model writes `TrackEnd` (0 if the time is unknown) for every
    ended track; the viewer's tooltip shows "ended (time unknown)".
  * Dropped ranges per thread are kept sorted and merged (overlapping or adjacent
    ranges combine, counts add up; a range with one unknown end becomes a point at
    its known end). TierCoverage received from a connection is clipped against the
    spans the stream already received live, and ranges of different connections
    are not joined across the gap between them.
  * LOD helpers: `visible_range(lane, t0, t1)` via binary search over blocks then
    within block; iteration that merges zones narrower than a ns-per-pixel threshold
    into collapsed runs by jumping with binary search (O(pixels · log n)).
* `ChromeJsonExporter` — model → Trace Event JSON per PROTOCOL §9; streaming
  writer (no DOM). `save_svkt()` writes all streams + StreamAlignment/TimeOffset.
  Ticks are then the stored local ns (`ns_per_tick` 1), and each stream's clock log
  goes out as identity ClockSync samples (`ticks == monotonic_ns`) with their
  `realtime_ns`, thinned to the first and last sample and those where the realtime
  offset moved by more than 100 us (with the sample before each), so a re-saved file
  shows the same wall clock, steps included; a stream without samples gets none.
  A file source closes its file once it is fully read, so a session can be saved
  over the file it was loaded from.
* Bounded UI work: `ingest(IngestBudget)` checks its time budget every 256 messages
  or 64 KiB, and the merge of staged data (HistoryEnd, late zones) is time-sliced
  per track, per depth lane and every 256 overflow-row inserts
  (`IngestStats::pending` stays true until it is done).
* Headers: `src/reader/include/svkt/reader/*.hpp`; `reader.hpp` includes everything
  and ends with a usage guide (ingest loop, LOD drawing, hover, flows, alignment).

## 3. CLI (`svkt`)

```
svkt discover [--seconds N] [--no-multicast] [--registry-dir DIR]   list producers (multicast + local registry)
              [--ssh [USER@]HOST]...               the producers of those machines instead (over ssh)
svkt capture ENDPOINT... -o out.svkt [--seconds N] [--queue-mb M]   multi-producer capture (Ctrl+C stops)
              ENDPOINT: HOST[:PORT], or through an ssh tunnel ssh://[USER@]HOST[:PORT]
              [--auth-user NAME] [--auth-password-stdin | --auth-token-stdin] [--auth-key FILE]
              [--auth-method password|token|key] [--auth-allow-cleartext]
svkt convert in.svkt -o out.json|out.svkt          Chrome Trace Event JSON, or re-save as .svkt
svkt info in.svkt [--tracks] [--bench] [--budget-mb M] [--severity warning|error [--limit N]]
                                                   streams, tracks, counts, time span, alignment
svkt gen -o big.svkt [--zones N] [--streams S] [--threads T] [--fibers F] [--seed X]
                     [--same-domain] [--quiet]     synthetic data (viewer perf)
```

`info --tracks` lists every track, `info --bench` runs an LOD sweep (1920 px, all
lanes) and range-statistics timing. `info` prints `severity: N warnings, M errors`
per stream and `warnings N errors M` per track (`--tracks`) only where there are
any, so the output for Info-only traces is unchanged; `info --severity warning|error`
lists the items of at least that severity in time order (marker `W` / `E`, time from
the trace start, stream, track, kind, name or text), at most `--limit` (default 100).
`capture` authenticates to producers that require it (section 2 "Authentication"): every
endpoint is named on the command line, so the options and the `SVKT_AUTH_*` variables apply to
all of them, and `use_default_keys` is set. No option takes a secret as its argument (arguments
show in the process list): `--auth-password-stdin` / `--auth-token-stdin` (exclusive) read the
first line of stdin and refuse a terminal ("pipe the secret or set $SVKT_AUTH_PASSWORD /
$SVKT_AUTH_TOKEN": there is no echo-free prompt). A stream that fails is reported on the
existing line (`no data (<error>)`, exit 1); for `NoCredentials`, and for `Refused` with the
default key, the line names the options and variables to set. Batches are dropped until
`status().have_hello` (set before the batch holding `Hello` is queued), so a refused or busy
producer never truncates an existing output file; a new path gets an empty capture (header only),
as when no producer answers. The secrets are wiped after use.
`gen` marks about one zone in a thousand as Error and its cache-miss instants and
every 1000th message as Warning. `capture` writes one stream per producer plus a
`StreamAlignment` record each and stops when every producer has said Goodbye (or
after `--seconds`, or on a stop request: Ctrl+C, SIGTERM, SIGHUP, on Windows also
Ctrl+Break and closing the console window; a signal ignored at start, as under
`nohup`, stays ignored). It checks its arguments (endpoints, `--queue-mb`)
before it touches the output file and creates (truncates) the file only when the
first data arrives: a capture that receives nothing leaves an existing file alone
and exits 1. Its main loop takes at most 8 MiB or 50 ms (at least one batch) from
each connection per pass, round robin, so a producer that refills its queue as fast
as the output is written (a slow disk or share) neither keeps the stop checks and
status lines from running nor starves the other producers. On a stop request it
still writes what is queued (up to `--queue-mb` per producer), the alignment records
and the file end; a second request skips the queued rest, a third ends the process.
Closing the console gives Windows' grace period of about 5 s: about 3 s with the
queued data, then without. `convert` writes the native format for a `.svkt` suffix in any case,
otherwise JSON. It replaces an existing regular file only once the new one is
complete (written to `<out>.<pid>-<n>.tmp` next to it, then renamed over it; POSIX
mode bits are copied, owner, ACLs and hard links are not), so a failed write leaves
it as it was, also for `convert x.svkt -o x.svkt`; a new file is removed again on
failure. A symlink, device or FIFO, and a directory that takes no new file, are
written in place; a `convert` ended by a signal can leave the temporary file behind
(the original is intact). Count options take whole numbers only (`1e7` is fine, `1.5` and
`nan` are usage errors, exit 2); `--help` after any command prints the usage and
exits 0. Text that comes from producers (process, host, thread, zone and counter
names, Hello / SystemInfo strings, message text, a producer's or ssh's error text)
reaches the terminal only through a filter: tab, CR and LF become a space, other
control bytes (C0, DEL, UTF-8 encoded C1) a `?`, so an announcement from the LAN or
the registry directory, or a crafted file, cannot send escape sequences to the
user's terminal (JSON output escapes on its own). The executable is the CMake
target `svkt_cli` (output name `svkt`, because `svkt` is the instrumentation
library's target).

## 4. Viewer (`svkt_viewer`)

Dear ImGui v1.91.5 + GLFW 3.4 + OpenGL 3 backend (imgui's own GL loader).

* **Sources panel**: discovered producers (connect buttons), manual `host:port`,
  remote hosts (`ssh://[user@]host` typed into the address field, or `--remote-host`):
  each is listed with its producers, read over ssh (`SshDiscovery`, section 2), whose
  connect buttons open an ssh tunnel; the hosts are kept in the settings file
  (`remote_hosts`), right-click forgets one; a failed login shows ssh's message under
  the host and is retried. Then
  connected sessions (status, events/s, drops, queue fill, alignment method/offset,
  disconnect, "save on producer"), open one or several `.svkt` files (each stream
  becomes a process group), save session (all streams + StreamAlignment → one .svkt).
* **Authentication** (`auth_prompt.{hpp,cpp}`, `app_sources.cpp`): credentials are kept per
  endpoint (the key `Connection::endpoint()` gives) in memory for the life of the viewer
  (`App::auth_by_endpoint_`), so Reconnect and a second connect reuse them; an entry is also
  bound to a producer (`AuthEntry::bound`, instance id and pid): when the prompt is confirmed,
  to the discovery or remote-listing row it showed if the endpoint's rows all show that
  instance then (rows of two instances, e.g. a restarted producer's stale row next to the new
  one until it expires, count as no row: bound to one of them, the other would hold the
  password back and the confirm would only bring the prompt back), then to the producer whose Hello accepts
  the password or token (not after a key alone, nor after `Busy`, which has no Hello);
  `discovered` is set once a row shows that instance, also a row that appears later. While the
  endpoint's rows show another instance, or none after one did, `App::auth_for` leaves out the
  password and token (a key still goes): the session then ends with `NoCredentials` and the
  prompt opens prefilled with "Not the process these credentials were given to (pid N): ...";
  confirming stores the entry anew. Confirmed without a row, the password and token go to that
  connection only (`AuthEntry::handed_out`) until a Hello accepts them: a session that ends
  otherwise (`Unavailable`, a timeout, `Busy`, a dropped connection) leaves them held, so the
  next connection to that address asks first (it may be another process), with "Not accepted
  yet: the stored password or token is sent only if you connect here." An endpoint that
  never had a row (a typed-in network address) is otherwise not checked. An entry is all that counts for its endpoint (no
  merge with other sources). Without one, `App::connect` sends the
  command line's `--auth-user` / `--auth-key` and the `SVKT_AUTH_*` variables only to endpoints
  named with `--connect`, never by themselves to a discovered or typed-in endpoint, which may
  be a fake producer (SECURITY.md); every endpoint gets the settings' key file and the default
  key (`use_default_keys`). When a session ends with `NoCredentials` or `Refused` (or
  `Unavailable` for a session started from the prompt), a modal "Authentication: <endpoint>"
  opens once per session (one at a time, never over the file dialog, shortcuts off meanwhile)
  with the process name and pid of the discovery row or remote listing if known, a red reason
  line ("The producer requires authentication." also for a refused default key, "Authentication
  failed.", "The producer could not check the credentials; try again."; under it, in red, the
  error when a credential that was set cannot be used, `AuthStatus::credential_unusable`, e.g.
  "key file X does not exist"), only the fields of the
  offered methods (prefilled from the stored entry, else the last prompt, else the command line
  and environment: shown, sent only when the user confirms), and for a network peer with password
  or token offered the checkbox "Send over an unencrypted network connection" (never carried over
  to another endpoint). On `Refused` the entry loses the password / token that was tried; on `Accepted` it
  keeps the method that worked (Reconnect does not try a refused key first), and a key file
  entered in the prompt that worked becomes the setting `auth_key_file`, the only credential
  written to disk (passwords and tokens are never stored: plain-text settings file, and the OS
  credential stores would be two more platform APIs). After *Cancel* the prompt comes back only
  through the session row's right-click item *Credentials...* (enabled when the session has
  ended and the producer asked). The secret fields use `NoUndoRedo` (ImGui's undo buffer cannot
  be wiped); the prompt's buffers and ImGui's copies of the edited text are wiped when it
  closes, and the App's destructor wipes the stored secrets. Automated runs (`--selftest`,
  `--screenshot`) never prompt unless `--auth-prompt` is given. An accepted session's state
  tooltip says "authenticated (<method>)". The settings path now comes from
  `reader::config_directory()` (same directory as before).
* **Timeline**: shared time axis (consumer monotonic). Process groups stacked
  vertically (collapsible, reorderable), each with frame-set rows, thread tracks,
  fiber tracks, counter plots (the application's counters, then the `sys.*` process
  metrics of 1.11 under their own header "process metrics (n)", collapsed at first).
  **Pinned band**: counter plots, thread tracks and fiber groups can be pinned
  (right-click a label; counters also through the checkboxes in the menu of their
  header) to a band at the top of the tracks area that does not scroll, so that they
  stay in view while thread, fiber and depth rows come and go (`hide_idle_tracks` lays
  out only what is in the view, and the scroll anchor holds one item in view still: rows
  growing between it and the counters pushed them out of view). The
  band is the top of the tracks child, above the scrolled rows (which are clipped
  below it, labels' hit tests included). One ordered list of pins (`Timeline::pins`)
  sets the band's order, and the user sorts it: drag a label in the band onto another
  (ImGui drag and drop; the dragged pin takes the other's place), or Move up / down /
  to the top / to the bottom in a band label's menu. A pin is in one process or in all
  processes: by name (a counter name, a thread name as its label shows it, a fiber
  group key), also in processes that connect later, and kept in the settings file
  (`pinned`, entries `counter:NAME`, `thread:NAME`, `fibers:KEY`, in band order; the
  older `pinned_counters` key is read and taken over). A pin in all processes stands
  for the item in each shown process, in process order. A thread can also be pinned on
  its own (by track index: threads of one name are often many, `worker`). Pins in one
  process are for several processes or past sessions with the same names, where
  pinning by name would fill the band with copies; they are by stream / track index
  (a reconnecting process keeps its stream) and last until the viewer closes or the
  data is cleared. Pinning in all processes replaces the item's pins in one process,
  in the place of the first; turning a pin in all processes into pins in one process
  (unpin here / keep pinned here only; for a thread name: unpin this thread / keep
  only this one) puts them in its place. A change of `settings.pinned` from outside
  (preferences loaded) is taken over at the next layout: the pins in all processes
  follow it, in the places such pins had. Pinned items stay when idle (as arranged
  tracks); with `hide_idle_tracks` a thread's depth rows and a fiber group's rows
  follow the view as in the process. The band is as high as its items, at most a
  share of the tracks area (`pinned_band_share`, 45% by default, kept): its bottom
  edge is a splitter (drag to resize, double-click for the default), a 4 px line in an
  accent colour with a shadow on the rows below, so that the band's end is easy to
  see. Beyond that share counter plots shrink to two text lines, then the band
  scrolls on its own (`band_scroll_`): the wheel over its labels (Shift/Ctrl + wheel
  over its timeline area), its scrollbar (or the wheel over it), a reveal of a zone in
  it. The scrollbar column right of the tracks holds two scrollbars, each beside what
  it scrolls: the band's beside the band and the rows' below it (ImGui's own scrollbar
  of the tracks child would span the band too, which it does not scroll). Items out of its view are counted on a "+N pinned" badge; the badge
  (and "All pinned items..." in a band label's menu) opens a list of every pin, top to
  bottom: click a name to scroll the band to it, drag it up or down to move it, a
  checkbox to unpin it. Its rows are laid
  out per item (`build_band`, before the processes, which then leave those threads and
  groups out) with y relative to the item; draw() places the items each frame and
  sets the threads' TrackGeom and the groups' rows (`band_row_y`) in content
  coordinates for the band's place on screen (content y = item y - band scroll + rows'
  scroll - band height; items scrolled out of the band's view are not laid out), so
  that flows, related outlines, selection marks and fiber links find
  them as any other row. Those overlays are drawn after the band's rows and clipped
  by where they are (`set_overlay_clip`): to the scrolled rows, to the band, or to
  both for a flow link or fiber connector between the two (a point of a row scrolled
  under the band stays hidden there); the clip rect only changes while the band holds
  a thread or fiber group. A revealed zone in the band needs no scrolling. Hidden
  names win over pins (pinning shows a name again). Plots can be hidden by name in
  all processes (`hidden_counters`); hiding unpins a counter name everywhere. The
  counters header counts the pinned and hidden plots, the fibers header the pinned
  groups. The settings lists are comma-separated and `%XX`-escaped.
  **Thread groups**: thread (and custom) tracks of one name, two or more in a process
  (a thread pool's workers, all "worker"), sit under a header row at the place of the
  first of them (`RowType::ThreadGroup`; unnamed tracks are never grouped). Expanded,
  the threads follow it, each with its own rows (labels indented, with the OS thread id,
  the one thing that tells them apart); collapsed, only the header, and the threads'
  geometry sits on it (flows, related outlines and the selection's mark end there, as
  for a collapsed process). The state is per process and name, expanded at first (no
  threshold as for fibers: a pool is what the user wants to see, and what they collapse
  stays collapsed); a click on the label or the strip toggles a group, the menus of its
  label and of the process header collapse or expand all groups of the process, and
  revealing a zone of a grouped thread expands its group. Membership does not follow
  the view: with `hide_idle_tracks` idle threads are left out of their group (counted
  as idle tracks), and the header goes only with the last of them. Threads in the
  arranged section or the pinned band are not in their group (pinning the name takes
  them all); a hidden name hides the whole group. The header's strip shows per pixel
  column how many of the threads are busy (a zone or merged run at depth 0, or an open
  zone at depth 0; each thread counts once per column), scaled to the group's size, in
  a neutral colour, or in the warning / error colour where such a zone is at depth 0:
  members x visible LOD items per frame, only while the row is on screen.
  **Fibers** are grouped by coroutine function: the key
  is the fiber's full name (the track name, or the name of its first depth-0 zone when
  the track name is a cut-off prefix of it: producers keep 47 bytes, coroutine
  wrappers name the lifetime zone in full; a non-empty name under 44 bytes is never
  taken as cut off, so an async zone's command name does not regroup it, 1.8) reduced
  to the qualified function name
  (return type, calling convention and parameters of a `__PRETTY_FUNCTION__` /
  `__FUNCSIG__` dropped) with numeric ids replaced by `#` (`conn 17` → `conn #`; not
  the line in the client's name of a lambda coroutine, `fn::<lambda:31>`: each lambda
  of a function is a group of its own).
  Each group is a header row with a strip of how many of its fibers are alive over
  time (maximum per pixel column); expanded, its fibers are packed by interval
  coloring of their lifetimes into as many rows as needed, so concurrent fibers never
  share a row (bursts of hundreds of coroutines were unreadable with the earlier
  bounded, overlapping rows). Groups whose peak is at most a setting (default 4)
  start expanded; a click on the header or strip toggles one, and revealing a fiber's
  zone (Go to fiber, Find, related list) expands its group. Labels of fiber rows and
  fiber slices on threads use the short function name. **Slice ↔ fiber marks**
  (`Timeline::draw_fiber_links`): for the selected zone, the zone hovered in the timeline and
  the one hovered in a panel, a fiber slice marks its time span on its fiber's rows (one row
  when the group is collapsed), and a fiber zone marks the slices of its fiber where they
  overlap it (several when it stays open across a suspension: a coroutine's lifetime zone
  shows every thread it ran on). Marks: white wash, dark halo, outline on the highlight
  wave from the slice's colour to white; both ends are joined by thin dashed vertical
  connectors at the overlap's begin and end (time-aligned, no arrow head: an arrow means a
  flow), for at most 16 slices per zone. Only slices drawn individually in this frame are
  marked (collected by `draw_zone_box`, at most 8192): no search, and a slice merged into a
  block of sub-pixel zones or hidden with "Fiber slices on threads" is not marked.
  The label of the row holding that fiber is marked too (tint in the slice's colour, a bar
  on the highlight wave; `Timeline::linked_fiber`): its packed fiber row (then named after
  it), its collapsed group, the collapsed fibers section, or its header in the arranged
  section. The fiber is chosen at the start of a frame (labels are drawn before the frame's
  hover is known): a slice hovered in the last frame, in the timeline or a panel, else the
  selected slice. Going between them: a slice's menu has "Go to fiber" (also a button in
  the Selection panel: the fiber's outermost zone in the middle of the slice), a fiber
  zone's menu "Go to thread slice", and its Selection panel a "ran on" row naming that
  thread as a zone link; both use the slice the zone began in (`fiber_slice_at`, so also
  off screen).
  **Label column**: the track
  names left of the timeline area. A small chip in front of a name says what the track is
  (`draw_track_icon`, `timeline_util.hpp`): a filled rounded square with a dark letter, T
  for a thread, F for a fiber or fiber group (in the fiber color), A for an async track or
  group (one operation each, 1.8 "Async zones"; amber, also its group name), and the chip's
  outline without a letter for a custom track. Letters because they need no learning: the first
  icons were pictures (a wave for a thread, a square pulse for a fiber: it runs in
  slices), and in use it took a moment each time to work out which was which. There is no
  common pictogram for thread vs fiber to borrow. The same icons mark thread names and
  fiber groups in the Sources panel's "Threads and fibers" list. They matter most where
  both kinds mix: the arranged section and that list. The divider between the column
  and the area is a splitter (drag: 8 font sizes to half of the timeline; double-click:
  the default 230 px): one invisible button over the ruler corner and one inside the
  scrolling tracks child, submitted *before* the row labels, because ImGui gives the
  hover to the first item under the mouse and the label buttons span the column; its
  rectangle is taken out of the child's content size again (it sits at the visible
  part, so the content could otherwise never shrink below the scroll position). The
  width follows the mouse from where the divider was grabbed, not the mouse movement,
  so it does not drift at a limit. Not persisted (the settings file holds the View settings only). Zoom (wheel and W/S around cursor; a wheel notch is
  a 0.85x span step animated over ~125 ms, notches during it compound onto its target), pan (drag),
  range select (measurement + range statistics; "Zoom to range", Z, zooms onto it),
  "follow live", double-click to zoom to zone, per-process time offset adjustment.
  Fit-all on new data (until the user navigates) and follow live move the view every
  frame: every navigation the user asks for (zoom to range, zoom to zone, double-click,
  centring from a panel, panning) turns both off, or the view would snap back when the
  zoom animation ends; "fit all" (F) also stops following, while zooming with the wheel
  or W/S keeps following. Shading of Dropped ranges and
  reduced-detail (TierCoverage) ranges. Open zones drawn extending to "now" / end of
  data with a distinct style; open-zone rows are capped at `ModelOptions::max_depth`
  (deeper ones are counted in the track tooltip). Fit / zoom allow up to 4e17 ns per
  pixel, so any timeline range (even the whole int64 range) can be shown; all
  time ↔ pixel math saturates instead of overflowing. The wall-clock ruler's largest
  step is 10^5 days (the largest 1/2/5 × 10^k days that fits int64); at the deepest
  zoom-out that is narrower than a label, so tick labels that would overlap the
  previous one are skipped.
* **Layout**: cached. Rebuilt at once on user-driven changes (an O(streams)
  signature of group flags, order, settings and font metrics, plus a dirty flag on
  track collapse); for data changes rebuilt every frame while cheap (< 1 ms), else at
  most every max(100 ms, 20 × its cost). All depth lanes of a thread track form one
  row whose visible lanes alone are drawn. Remaining limits: rebuild spikes of tens
  of ms at ~1 M tracks; content heights above 2^24 px lose precision (ImGui
  scrolling is float).
* **Rendering**: per lane binary-search visible range, merge sub-pixel zones into
  collapsed blocks, text only when it fits (only the UTF-8-safe prefix that can fit
  is measured; color hashes use at most 256 bytes of a name), colors from loc color or name hash,
  counters/instants via pyramids. Work per frame bounded by pixels, not event count.
  Target ≥ 60 fps with ≥ 10 M zones across ≥ 3 processes.
* **Flows**: arrows for the hovered/selected zone's flows (also across processes);
  toggle "all flows in view".
* **Related zones** (like Chrome's preceding / following events): the Selection panel
  shows, right under the zone name, how many zones precede, follow or are connected to
  the selected zone (the list of highlighted zones stays below the zone's details). Each
  of the three checkboxes toggles a highlight (outlines in its own color, shown as a bar
  next to the box like the process colors: preceding cyan, following orange, connected
  violet, plus every flow chain involved); any combination
  can be on, and it stays on for later selections, which re-run the highlighted
  searches (also while the panel is hidden). The highlighted zones are listed merged
  in time order, tagged with their direction when several are on. The panel has no
  horizontal scrollbar, so both adapt to its width: a button that does not fit starts
  a new line, and the list puts time and "select" first, then the name and the track,
  clipped when they do not fit (full text in the tooltip; the track column gets what
  the longest name leaves, at least a third of the space). `reader::RelatedSearch`
  (`related.hpp`) computes the transitive closure
  over two kinds of edges: nesting on a track (ancestors precede, descendants follow)
  and flow arrows (in `flow_chain` order the previous bound point's zone precedes, the
  next one follows; points without a zone are skipped, so the chain stays
  connected). A point has no zone when it was recorded outside any zone (a coroutine
  started from an event loop, a hop through a thread that only posts), is bound to an
  instant, or its zone is not retained. The search reports those it passes as
  `points()`: the ones between a reached zone's point and the neighbouring zone's point
  (or the chain's end) on the side searched, each once (marks per chain and side, so a
  zone recording many points of one chain does not read the same stretch per point);
  their flows count as traversed. They are not zones (not counted, not listed), but
  they are where the arrows end. A third edge is **nesting across tracks through fiber
  slices**: a zone on a fiber track is preceded by the slice (on the thread that ran the
  fiber) in which it began, and a slice is followed by the zones of its fiber that begin
  in it, at any depth. A zone open across a suspension lies in several slices but has
  only the one it began in as its parent (its later slices are reached through its resume
  flows where the producer records them). So Preceding of a coroutine's zone shows which
  thread ran it inside which work item, and Following of a worker's task shows the
  coroutine work it ran. Preceding / Following follow only their own edge kind from the
  start zone; Connected follows both from every zone it reaches, with one restriction:
  above a slice it reached from its fiber, it adds the slice's ancestors on the thread
  without their other descendants (`Node::up_only`, passed on to their ancestors).
  Otherwise one coroutine would connect, through the loop zones of its worker threads,
  to everything the pool ran and to every other coroutine; flows of those ancestors are
  still followed. Both slice lookups are exempt from the nesting shortcuts below: an
  ancestor on the fiber may have begun in another slice, and a slice reached as a
  thread zone's descendant still needs its fiber's zones. The slice of a fiber zone comes
  from the fiber's **slice index** (`Track::fiber_slices`, `TraceModel::fiber_slice_at`,
  O(log n)): a `BlockSeries` of {begin, end, thread track, depth} per fiber track (24 B per
  slice), filled at ingest next to the slice zone and merged with the track's other data;
  entries are resolved against the thread's lanes when read, so an evicted slice or a
  re-sent copy merged with another is skipped, and when an eviction step visits the fiber,
  front blocks whose slices are all gone are dropped (`prune_slices`).
  Cost: the search is resumable and work-bounded (about one unit per zone examined,
  ancestor looked up, flow point read or chain point visited). Each phase of
  expanding one zone resumes: the scan of its flow points (instead of
  `zone_flows`), its flow chains one per step, and the scan of its descendants;
  scans resume by time plus a count of entries with that time (positions change when
  the model ingests), and re-skipping is not charged, so every call progresses.
  Ancestors take one lookup per depth lane plus one pass over the overflow rows (wire
  depths are 16-bit). Not bounded per step: reading one chain (at most 10000 points,
  those without a zone once more per side).
  Measured worst case (an outer zone with 150000 children, each with an arrow): about
  1.3 ms per `run(1024)`. Shortcuts: a zone reached as a descendant in a depth lane
  needs no lookups of its own descendants or ancestors, one reached as an ancestor
  that contains the zone entirely none of its ancestors; overflow rows and partial
  containment get no shortcut. A queued open zone that closed meanwhile is found
  again in its depth lane. Limits: 100000 zones, 100000 points without a zone, 10000
  points per chain (reported as truncated). Viewer: the Selection panel counts all three
  directions, up to 1000 zones for one that is not highlighted (">1k": more; Connected often
  reaches most of the trace through a long-lived outer zone, so a full count for every
  selection would cost up to 100000 zones of search each time); highlighting one restarts it
  with the full limit. Searches run for at most 2 ms per frame, restart on `clear()`
  (`flow_generation`; eviction removes flow points one by one: a search that was reading a
  zone's flow index entries when eviction removed some reads that zone's range again), and
  on live data a finished search is re-run in the background
  at most every max(1 s, 50 x its cost) and swapped in when done.
  Semantics to know: a flow into a `TracedPromise` coroutine (waker, creation, await)
  ends in the innermost zone open at that entry, usually the coroutine's lifetime zone,
  so "following" a long-lived coroutine includes all of its zones (open a zone that
  spans the `co_await` to narrow it). A creation flow makes every coroutine created
  in a zone follow that zone. An await flow begins and ends in the same zone of the
  awaiting coroutine (the one open across the `co_await`) with the awaited coroutine's
  lifetime zone in between, so the awaited coroutine both follows and precedes that
  zone. With `FiberScope` alone the wake-up end is recorded at
  entry, before any zone on the fiber, so it is unbound and the chain stops there.
  A join (the second of two callbacks starting the next step) links only the callback
  that did it; record a flow from the other branch to show both.
* **Flow point names** (View menu, N; off by default): a flow point recorded with a name
  (PROTOCOL 5.4; the coroutine support's `create`, `await`, `suspend`, `wake`, `done`,
  `resume`) shows it in the Selection panel's Flows list, in a column after the phase
  (tooltip: what the coroutine names mean), and, when switched on, next to the point in
  the timeline for every flow drawn (when off, still for the emphasized flow: hovered in
  a panel or at a point, or just shown), on top of the selection mark: small text in the flow's colour on a dark plate,
  above the point for a begin or step and below it for an end (the end of one flow
  and the begin of the next are often a few pixels apart in one zone). Points on
  screen only; no placement beyond that, so labels of points at the same place
  overlap. A point without a zone says why in the list: "outside any zone" (a
  standalone point: no zone was open on the track, or it is not retained), "zone not
  retained" (recorded in a zone's flows block) or "instant".
* **Arrange by flow** (R, Shift+R clears; Selection panel, zone context menu, View
  menu): with dozens of threads and hundreds of fibers a chain's tracks are far apart.
  Arranging moves every track holding a zone of the highlighted related directions
  (preceding + following, turned on, when none is) into a section at the top of the
  timeline, from any process, threads and fibers alike, ordered by the timeline time
  of the track's first related zone; the selection's own track sorts at the
  selection's begin. A track that a related flow only passes at a point without a zone
  (`RelatedSearch::points()`, e.g. the main thread that started a coroutine from its
  event loop) is arranged too, sorted at that point: the arrow ends there, and with
  "only these" it would otherwise vanish together with the track. So the tracks the flow passes before the selection sit above its
  track (tinted) and later hops below it, the next hop adjacent. It is applied once
  the searches are done (cancelled if the selection changes first) and is a snapshot:
  later selections and live data do not reorder it (no rows jumping under the mouse)
  until it is cleared or arranged again. Layout: the section's tracks are laid out
  like thread tracks (header + lanes, process color stripe, process name when there
  are several); their own process skips them, and arranged fibers leave a gap in their
  packed fiber row (the packing does not change). Hidden processes stay hidden.
  **Focus** ("only these" in the section header and the Selection panel, View menu, O):
  while tracks are arranged, the section alone is laid out, no processes; their layout
  generation is left stale, so `geom_of` reports every other track as not laid out and
  arrows to them are skipped. Sticky (the next arrangement is focused at once) because
  following one flow after another is the use case; revealing a zone on a track outside
  the arrangement (Find, related list) turns it off, as it un-hides a filtered name.
  With idle-track hiding, arranged tracks stay (their depth rows follow the view).
* **Hide idle tracks** (default on, toolbar / View menu / H; as Tracy does): only what
  has something in the view's time range is laid out. A thread track with no zone, open
  zone or instant intersecting the view gets no rows; a thread track in view gets depth
  rows down to its deepest zone in view only, and its overflow rows only when one of
  them has a zone in view. Fibers: a packed fiber row is laid out when a fiber of it is
  alive in view (rows hold non-overlapping fibers sorted by begin, so the first one
  ending at or after the view start decides; one binary search per row), a group when
  one of its rows is, the fibers section when one group is. Exceptions: the selection's
  track stays even when idle; its depth rows follow the view as well, but always
  include the selected zone's row and the rows above it (its overflow rows when the
  zone is in one), so that the zone is drawn and anchors its flow arrows when it comes
  into view, and selecting another zone does not add a block of empty rows (all depths
  the thread ever reached) that pushes the tracks below it away. The selected fiber's
  row stays. Arranged tracks stay (their depth rows follow the view, with the same
  rule for the selection), tracks without any data follow "show empty tracks".
  **Linger** (`idle_linger_s`, default 1 s, View > Settings "keep idle tracks"): what
  goes idle while the view moves stays laid out that long, so that panning back and
  forth near a burst does not make rows flicker in and out; what comes into view is
  added at once. Per track the last laid-out use (depth rows, overflow, instants) and
  a deadline: the shown use is the larger of the current one and the remembered one
  until the deadline, which restarts whenever everything shown is in use again
  (`linger_use`, applied before the selection's row, which does not linger). Per
  packed fiber row a deadline (by row index: after a re-pack a row may stay up to the
  linger time with other fibers; harmless). A jump of the view (`zoom_to`: fit, zoom
  to range or zone, double-click; `set_view`) drops the state and nothing lingers
  during its animation, so the new view is laid out at once; wheel zoom, dragging, the
  keys and following live are continuous and linger. An expired row goes at the next
  rebuild (the idle main loop draws at least every 0.25 s), held still by the scroll
  anchoring.
  Process headers, frame sets and counters always stay; the process header
  counts idle thread tracks, the fibers header idle groups.
  Sticky process headers (`TimelineSettings::sticky_process_headers`, on by default): once
  the header row of the process at the top of the view is scrolled out above, it is drawn
  again at the top of the scrolled rows (below the pinned band), pushed up by the next
  process's header and not shown for a collapsed process. The rows pass under it: they
  are drawn and hit-tested only below it (their ImGui clip rect starts there, `mouse_y_`
  is masked), and the copy is drawn after the overlays under its own ID, so its label
  button, menu, message markers and Ctrl+drag work as the real header's. Cost: one lookup per depth
  row (from the deepest down, so a track in view usually stops at the first) and per
  overflow row (the overlapping catch-all row is scanned at most 256 zones, then counted
  as in use) in each layout rebuild; the view is not part of the layout signature, so
  panning follows at the data-driven rebuild rate (every frame while the rebuild costs
  < 1 ms). Flow arrows to a hidden track are not drawn (as for hidden processes).
  **Scroll anchoring**: rows appearing and disappearing above the viewport would make the
  content jump while panning. Before each rebuild (view scrolled away from the top) up to
  ten items on screen are noted with their content y, in order of preference: the one
  under the mouse (over the rows, or the rows being dragged: what the user grabbed stays
  under the cursor), the selection's track when its header is on screen, the other items
  on screen by their distance from the mouse (else from the top of the viewport, so the
  first header at or below it), the item cut by the top edge and its process header.
  Items are tracks (by their header), process headers, fiber groups (by key: rows are
  re-packed), thread groups (by name), frame-set, counter and section header rows. After the rebuild the first
  candidate still laid out is held: the scroll moves by the change of its y (plus the
  change of the pinned band's height). A single anchor failed whenever that track itself
  went idle; then nothing was held. A drag sets the scroll from where it started, so the
  correction also shifts the drag's start (before, it was undone on every rebuild during
  a drag). When rows below the view go idle, the scroll is not clamped to the shorter
  content: the empty space below the last row stays until the user scrolls up, instead of
  the rows on screen moving down (nothing held: clamped as before). Applies to every
  rebuild (live data, collapsing a track above the view, the filter), not only to idle
  tracks.
  **Reveal**: selecting a zone from a panel (Find, related list) and every "zoom to zone"
  (Selection panel, context menu, double-click) scroll the zone's own row into view, not
  just its track header (a click on a zone's name in the related list reveals it without
  selecting it, so the list stays). A reveal is an explicit request to go there, so it also shows
  the zone's process again when it is hidden (Sources panel, View > Processes), shows
  its name again (track filter), leaves the focus on an arrangement that does not hold
  its track and expands its fiber group. Placement: the header in the upper third when
  both fit on screen, else the row in the lower third. Nothing moves when the row is fully on screen (also in the first
  or last row of the view: a double-click must not make the view jump); a row cut off by
  an edge of the view moves just far enough to show all of it. The reveal is re-applied
  every frame while the zoom animation runs, because rows come and go with the view (idle
  tracks) and the anchor above would otherwise carry the zone off screen. The frame that
  finishes a reveal forces a layout rebuild, so that it works on the rows of the final
  view even when the layout is expensive and otherwise rebuilt at a limited rate.
  A reveal ends with a ring closing in on the zone (1.2 s), so the eye finds where the
  view went. **Showing a flow** (double-click a flow's header in Selection > Flows) moves
  the time axis to all of its points (zooming out only if they do not fit) and scrolls so
  that the rows of its first and last zone are both on screen when they fit; the flow is
  drawn emphasized for the same 1.2 s. A reveal can be given a second zone to lean
  towards (`Timeline::reveal(ref, toward)`; showing a flow uses its last zone, a flow point
  its neighbour in the flow's direction: the next point's zone, the previous one for the
  end): both rows are shown when they fit, else the zone's row goes to 15 % from the edge
  away from the other, so that most of the view shows the direction the flow goes.
  **Zone links in panels**: every panel item that stands for one zone (a flow point row,
  a related-zone name, a Find row, the selected zone's name at the top of the Selection
  panel) marks that zone in the timeline while hovered (white outline), shows it on
  double-click (a reveal: the selection stays) and opens the timeline's zone menu on
  right-click, with "Show in timeline" on top (its "Select" then also reveals). Hovering
  a flow, or one of its points, in Selection > Flows draws that flow emphasized (thicker,
  brighter, on top) and the selection's other flows as normal ones; a point not bound to
  a zone marks its time with a line. The same emphasis follows the mouse in the timeline
  over a flow's point (dot or arrow head). Panels run after the timeline in a frame, so
  their hover shows one frame later.
  **Selection mark**: drawn in its own pass after zones, flows and related outlines, so a
  sub-pixel zone or one merged into a block of small zones still shows it (at least 7 px
  wide): a yellow outline between a dark halo and a dark inner line (visible on zones of
  any colour), plus faint lines at its begin and end over the whole track area. With
  *View > Animate highlights* (on by default) the selection, a hovered zone and the
  emphasized flow (hovered in the Flows panel or at a point in the timeline, or just
  shown) keep pulsing on a 1 s wave from a dark colour through their own colour to near
  white: the selection dark amber -> yellow -> white, hovered zones steel blue -> light grey
  -> white, the flow from its colour dimmed to a third to near white while its width swells
  from about 2.5 to 5 px (flow colours are light already, so brightness alone hardly shows
  on them). All of them follow one wave, in step (a separate hue cycle for the flow was
  tried and looked restless). Everything else
  highlighted (the selection's and a hovered zone's flows, related zones) stays steady, so
  only what is selected or under the mouse draws the eye. An idle window then redraws at ~30 Hz instead of
  waiting for input (0.25 s), and only while such a highlight was on screen in the last
  frame. With the animation off the colours stay at their middle and a new selection
  pulses fast for 1.6 s instead.
* **Track filter** (Sources panel "Threads and fibers"; right-click a track label, a
  fiber group label or a zone): hundreds of fiber groups and dozens of threads are
  shown or hidden *by name*: thread and custom tracks by their label (one entry covers
  every track of that name in every process), fibers by fiber group key. The panel
  lists every known name (thread names first, then fiber groups, with track and
  process counts) under a text filter (`ImGuiTextFilter`: case-insensitive substrings,
  `a, b` matches either, `-c` excludes) and a kind selector; *show / hide listed*
  apply to all names listed, *only listed* shows them and hides every other name of
  the selected kind(s). While some names cannot change the timeline (all their tracks
  idle in the view with *Hide idle tracks*, outside the arranged tracks with *only
  these*, or in hidden processes), the list shows the others first, tinted, then a
  "not in the timeline now" divider and those names dimmed (`filter_relevance()`, from
  the last layout; a hidden name counts by what showing it would add). Hidden names are a set, not a per-track flag: a track that
  arrives later with a hidden name is hidden too, and the set survives a cleared model
  (reopening a trace keeps the filter); names that appear later are shown, also after
  *only listed*. The toolbar shows "N names hidden" with *Show all* so that a filter is
  never forgotten. Layout: hidden tracks get no rows, a hidden fiber group no header
  row (the fibers section disappears when all of a process's groups are hidden), and
  `geom_of` reports them as not laid out, so flow arrows and related highlights skip
  them as for hidden processes; arranged tracks with a hidden name stay hidden.
  Revealing a zone on a hidden track (Find, related list, Go to fiber) shows its name
  again: a reveal is an explicit request to go there. *Go to* (double-click a name in the list, or its
  context menu; `Timeline::go_to_name`) finds one track among hundreds without hiding
  the others: it only scrolls the rows (the time range stays) to the name's first
  laid-out place from the top (a pinned item: the band scrolls instead; a collapsed
  process or fibers section: its header) and marks that label for a moment; again for
  the same name goes to the next one below, then from the top. It shows the name if
  hidden; when nothing of it is laid out it leaves *only these* and shows a hidden
  process holding it. Tracks idle in the view (*Hide idle tracks*) have no row to go
  to. A single click on a name toggles it only once the double-click time has passed
  (the checkbox toggles at once), so a double-click leaves the filter as it was. Cost: the per-track flags are recomputed in each
  layout rebuild while any name is hidden (one label per thread, a hash lookup per
  packed fiber, the group key computed only for fibers of unpacked processes); the
  name list is rebuilt on data changes, at once while that takes < 1 ms, else at most
  every max(500 ms, 20 × its cost), and only while the panel is open.
* **Warnings and errors** (record severity, PROTOCOL 5.1; `severity.hpp`): the aim is that an
  error detected somewhere stands out at once. Colours: warnings orange, errors red. A zone with a
  severity is tinted towards its colour, outlined in it and has a striped band along its bottom
  (`caution_band`: diagonal stripes of the colour on black, on a fixed screen grid so they do not
  crawl): a tint or outline alone was not enough, since zone colours come from source locations or
  name hashes and can be red themselves (the synthetic data's `frame` zones are). A zone narrower
  than 5 px is a bar of the colour between dark edges. A merged run of sub-pixel zones shows the
  worst severity among them (`LodItem::max_severity`, from the reader's block and group summaries,
  so zoomed out an error still shows), as does the collapsed track's depth-0 strip. Instants with a
  severity are triangles in its colour instead of diamonds, message markers in the process header
  are larger and outlined in it, a frame begun by a marked frame mark has its band in it; a cluster
  shows its worst item (`series_max_severity`: blocks without problems are skipped through
  `BlockSeries::block_max_severity`, the rest is charged to a budget of 2^20 items per frame, after
  which a cluster shows what was found so far). The tooltip of a message cluster lists its first six
  messages (time, level or severity, the first line of the text cut at 110 characters) and how many
  more there are; it walks the series from the cluster's start, so its cost does not grow with the
  cluster. Counter samples are not marked in the plot. The
  overview strip marks where the whole trace has errors (full height) and warnings (lower half, so
  many warnings do not hide an error): `TraceModel::severity_columns`, one pass over the problem
  items (tracks without any are skipped by their counts, blocks without any by their maximum). A
  `find_next_severity` per marked column searched every problem track (and long flow indexes) each
  time: 5-8 s on a production trace with thousands of failed fibers. Rebuilt when the data, alignment
  or width change, at most every max(250 ms, 20 x its cost); while the width changes, the old columns
  stretch over it. Track labels
  carry chips with the error and warning counts (`Track::error_count` / `warning_count`, O(1)),
  process labels the sums (`Timeline::problem_counts`: `Stream::warning_count` / `error_count`,
  kept next to the track counts in `count_severity`, O(streams)), the toolbar the totals. Tooltips and the
  Selection panel name the severity. Hovering a chip (or a toolbar count) lists the first eight
  items of that severity, in time order with time, thread (process / all), kind and a one-line text
  (`Timeline::problem_list`, `problem_item_text`): per track `find_next_severity` stepping with
  that severity as the minimum, so warnings step over the errors among them (at most 256 per
  track, after which a track lists fewer); a process or the trace merges its tracks' first items.
  Built only while the tooltip shows.
  **Next / previous problem** (E / Shift+E, the toolbar's arrows, View menu, Selection panel):
  `Timeline::goto_problem` steps from the current problem item, else the selected zone (as a
  `SeverityItem` with its row position), else the view's start (forward) / end (backward), through
  the reader's item order (time, track, kind, row, index): the cursor overloads of
  `find_next_severity` / `find_prev_severity`, so items sharing a timestamp are all visited and none
  twice; from a time, the strict time overloads one ns outside it. *errors only* (toolbar, View
  menu) and *this track only* (View menu: the track of the selection or the current item; off by
  default, as following the problems of one thread is the narrower case) are persisted settings. A
  zone is selected. Any other item (instant, message, counter sample, frame mark, standalone flow
  point) cannot be selected, so it becomes the *current problem item* instead (the zone selection is
  cleared): the Selection panel shows it (kind, time, process, track, name / text / value) with
  Previous / Next, and the timeline draws a line at its time in its colour, plus a ring for an
  instant or a flow point on its track's header row. It stays current until a zone is selected or
  Escape. The view is centred on the item at the same zoom (zoomed out to a zone wider than the
  view) and its row, for other kinds its track's header, is scrolled into view (as a reveal). When
  there is none, a note says so in the toolbar for a moment.
  **Back / forward** (the mouse's back / forward buttons, which GLFW reports as buttons 4 / 5 and
  ImGui as 3 / 4, also while a text field has focus; Alt+Left / Alt+Right; the toolbar's first
  arrows; View menu) step through the selection history, as in a browser. `Timeline::select`
  records every new zone selection and `goto_problem` every problem item that is not a zone
  (`show_problem_item`); a click on empty space and Escape clear the selection without a step, so
  back then returns to the zone that was selected. Going back or forward selects the entry again
  with a reveal (the view moves to it at its zoom, zoomed out to a wider zone) and records
  nothing; a new selection after going back drops the entries ahead. Entries whose zone was
  evicted are skipped, and so are problem items on a fiber slot that was retired or reused for
  another fiber since (the entry keeps the track's producer id); the history holds 200 entries
  and is cleared with the model. The view
  itself is not stored per entry (a choice to try first: an entry could also keep the time range
  and scroll it was left at).
  **Find** has a severity filter (any / warnings and errors / errors only); alone, with an empty
  query, it lists every such zone (tracks whose counts rule it out are not scanned), and the table
  has a Severity column with problem rows tinted. **Messages** has the same filter; warning and
  error rows are tinted and their level and text drawn in the colour.
* **Details**: hover tooltip (name, duration, track, level, args, flows, file:line);
  selection panel (details left, arguments and flows right; the divider between them
  is draggable, double-click resets it to follow the panel width; like the divider
  above the bottom panel it is marked by a thin line, `splitter_line`); statistics per
  name over visible/selected range with filter, with percentile columns p50 / p95 /
  p99 / p99.9 (p95 and p99.9 hidden by default; right-click a header to show or hide
  columns; not persisted, like the panel's other options; "—" when there are fewer
  zones than 1 / (1 − q), where the percentile would be the maximum) and, as the
  tooltip of a name, the distribution of its durations (`histogram_plot.cpp`). Its
  time axis is logarithmic: durations of one name span orders of magnitude, and on a
  linear axis the main peak would be squeezed into the first pixels by the tail. The
  reader's buckets are linear within each power of two, so on a log axis they are
  unevenly wide (up to 2x); drawn one bar per bucket they would show a sawtooth, so
  each bucket's count is spread over equal-width display bins in proportion to the
  overlap (`log_bins`). No bin is narrower than a bucket (a narrow distribution gets
  fewer, wider bars; finer bins would show one zone as a plateau over several), and
  below 100 zones each bucket goes wholly into the bin of its midpoint, so a zone is
  one bar, never split over two. Each bin has two bars: a pale one with
  log(1 + count) height, which keeps a single outlier zone visible, behind a solid one
  with linear height, which shows the true proportions (the log bar is never lower, so
  the solid one never hides it). Lines mark the four percentiles, each in its own
  color and named above the plot (names that would overlap are left out), so they
  need not be told apart by color; ticks are powers of ten (1-2-5 on narrow axes).
  The same distribution, over the whole trace, is in the tooltip of a zone's name in
  Selection and in a Find row (the name column), with that zone's duration marked
  "this zone" and its approximate rank. It comes from a second `StatsJob`
  (`App::whole_trace_stats`: all processes, full durations, no fiber slices) that runs
  only while such a tooltip asks for it: once, then again when the data changed, at
  most every 2 s; the tooltip says "computing..." until it is done;
  message log with filter and click-to-jump; find zone by name (searches 200 ms after
  the last edit of the query or at once on Enter / a changed option; the scan runs
  3 ms per frame, so a restart per keystroke never stalls the UI; results sortable by
  begin or duration; beyond 50000 matches the list keeps the first 50000 of the current
  sort order, so a sorted list always starts with the true earliest / latest / shortest /
  longest matches; changing the sort of a truncated list searches again).
  Find searches the shown processes only: hidden ones (View > Processes, the Sources
  checkbox) are left out of the scan's track list (`FindJob::start`, `skip_streams`), the
  summary line says how many, and hiding or showing a process searches again with the same
  query (`App::update_jobs`). Option *hidden processes* (off) searches them too; selecting
  such a match shows its process again (`Timeline::reveal`). Names hidden by the track
  filter are still searched.
  **Find in arguments** (option *args*, on by default): a zone whose name does not match
  is also found when one of its arguments does (`arg_matches`, `jobs.cpp`): the query is
  part of the key, of the value as the panels show it (`format_arg_value`: numbers as
  printed, booleans `true` / `false`), or of `key=value` (`camera=left`; the query's
  left part must end the key and its right part start the value); with *exact* it must
  equal one of the three. Case-insensitive like names. The summary line says how many
  matches were found by an argument, and the table has an *Arguments* column
  (`key=value, ...`, the matching ones first; dimmed when the zone was found by its
  name). Cost: only zones with a payload whose name did not match are decoded, with
  `TraceModel::for_each_arg`, which walks the payload without allocating (strings are
  compared in place; a number is formatted). Instants and messages are not searched.
* **Tooltips**: every control that is not self-explanatory says what it does when the
  mouse rests on it (`ImGui::SetItemTooltip`: a short delay, so moving across the
  toolbar shows nothing, and it also works on disabled controls, which then say why they
  are disabled). Tooltips that show data (zones, rows, ruler, overview) appear at once.
  Column headers of the Statistics, Find and Messages tables explain their columns, and
  a message cut off by its column shows its full text.
  Text that its panel or table column cuts off shows whole in a tooltip (above the
  item's own explanation, if it has one): `item_cut_off` compares the item's rectangle
  with the clip rectangle it was drawn in (the window's or the column's), so nothing is
  measured twice and text that fits gets no tooltip; `full_text_tooltip` and the
  `text_tip` / `text_disabled_tip` / `text_colored_tip` wrappers (`timeline_util.hpp`)
  apply it to the Selection title, values, arguments and flow points, the cells of
  Statistics, Messages and Find, the summary lines and the Sources panel. Items that
  span their space whatever their label's width are measured instead (table headers,
  the bottom tabs, process nodes in Sources). The timeline's label column names what it
  shortens in the row tooltips (also the arranged-section header and fiber rows).
* **Wall clock** (approximate date and time): every ClockSync sample carries
  `realtime_ns`, and producers retain samples for their whole history (PROTOCOL 2.2), so
  a local time maps to the producer's wall clock through the *nearest* sample
  (`ClockMap::realtime_offset_at`, `Stream::wall_clock_ns`): a wall-clock step (NTP step,
  resume) shows up from the first sample after it, as the producer saw it. Accuracy is
  that of the producer machine's clock (NTP: ms; unsynchronised: possibly minutes); drift
  between samples is negligible (<= 1 min apart, both clocks run off the same hardware).
  Things that belong to no stream (ruler, cursor) use `TraceModel::timeline_wall_clock_ns`:
  the first stream with clock samples, else the consumer's own clock (the timeline is its
  monotonic clock). The Selection panel shows the zone's begin by its own stream's clock
  (hover: UTC, whose clock). Every time the bottom panels show in seconds from the origin
  (Selection begin / end, flow points, related zones, Messages "Time", Find "Begin") has
  a tooltip with its wall clock in local time and UTC and whose clock that is
  (`Timeline::wall_clock_tip`): the clock of the stream the time belongs to, else as for
  the ruler. In Messages and Find a row is one item, so the tooltip is tied to the hovered
  column. The Messages "Time" column, the message window and the message tooltips follow the
  time axis instead (`Timeline::time_label`: seconds from the origin, or the wall clock's time
  of day in the axis's zone), their tooltip giving the other forms (`time_label_tip`); the
  tables get a separate ImGui ID per form so each starts with a fitting column width. The ruler hover shows local time and UTC; right-click on the
  ruler (or View > Time axis, `--time-axis seconds|local|utc`) switches its labels from
  seconds-from-origin to wall clock, local or UTC: ticks fall on clock boundaries (1/2/5 x
  10^k below a second, then 1 2 5 10 15 30 s / min, 1 2 3 6 12 h, days), below a second
  whole seconds read "14:05:31" and the rest only their fraction (".250"), with the date
  (and time of the left edge) in a chip at the bottom left. One wall-clock offset and one
  zone offset (at the view centre) serve the whole view, so a wall-clock step or DST change
  inside the view shifts the ticks on one side; the cursor readout is exact. `svkt info`
  prints the wall-clock span (UTC) of the timeline and of each stream.
* Ingestion of queued live data is time-sliced on the UI thread (budget per frame).
* `--selftest` (headless-friendly): generate synthetic data in memory, render N
  frames while sweeping zoom/pan, print frame-time percentiles, exit non-zero on
  failure. `--open file.svkt`, `--connect host:port` command-line options.
  `--screenshot out.png` renders offscreen (FBO) after loading and writes a PNG
  (`--focus NAME` selects and hovers a zone, `--mouse X,Y` rests the mouse at a pixel
  until the tooltip there shows, `--flows`, `--view A:B`, `--tab`, `--find TEXT` runs
  a search in the Find tab, `--label-width W` sets the label column's width,
  `--related prec|fol|both|all` highlights the focused zone's related zones and fits
  the view to them, `--arrange` arranges their tracks, `--time-axis local` labels the
  ruler with the wall clock, `--problem N` presses E N times (negative: Shift+E) with
  `--errors-only`, `--find-severity warnings|errors` sets the Find tab's severity filter,
  `--message-window` opens the message window, `--scroll PX` scrolls the track rows,
  `--settle` captures a settled frame: highlight animation off, no frame rate in the
  status bar, and 2 s of rendering first, longer than the selection pulse and reveal flash
  and the throttled rebuilds of the overview strip, fiber packing and track lists). After
  loading files or `--synth` data the driver re-takes the time origin from the data (it
  otherwise only moves earlier and can stay where the time-sliced load left it), so with
  `--settle` the same data and options give the same image (`tools/readme_images.py`
  relies on it for the README image).
  The synthetic data has deterministic warnings and errors of every kind but flows, chosen from
  counters without drawing random numbers, so the rest of the data stays as it was.
  `--demo` streams realtime synthetic data. Automated modes never enable discovery.
* Settings file (`prefs.cpp`): the View menu's toggles (all flows in view, flow point
  names, hide idle tracks, show empty tracks, fiber slices on threads, animate
  highlights, problems: errors only / this track only), the time axis and View > Settings' merge width, fiber-group expansion,
  max depth, keep idle tracks, max flows, ingest budget and memory budget (all of `TimelineSettings`; the two
  budgets are kept there for the App) persist in
  `%APPDATA%\svkt\viewer.ini` on Windows, `$XDG_CONFIG_HOME/svkt/viewer.ini` or
  `~/.config/svkt/viewer.ini` elsewhere: `key=value` lines, read at startup, rewritten
  (temporary file + rename) at most once a second while settings change and at exit.
  Only the fields changed in the UI are written back, so a command-line value for one
  run (`--max-depth`, `--time-axis`, `--ingest-budget-ms`, `--memory-budget-mb`) is not saved
  unless changed afterwards (what the file is compared with is the file's content and the
  defaults, never the settings as the command line left them); keys this version does not know are kept; malformed values are
  skipped, numbers clamped. Each write reads the file again and applies this run's changed keys
  on top, so two viewers keep each other's changes (last writer wins per key, a list is one key;
  not locked: two writes in the same moment can still lose one), through a temporary file named
  after the process. A file that exists but cannot be read, or is longer than 1 MiB, is
  never written back in that run (it would be replaced by the defaults).
  `--screenshot` and `--selftest` neither read nor write it (reproducible output);
  `--no-settings` turns it off for an interactive run. Not persisted: window size, panel
  layout, label column width, track filter.
  The memory budget field is committed only when it is not being edited (Enter, Tab, a click
  elsewhere, a released step button, the window closed): applying each keystroke would evict
  down to 2 MiB on the way from 0 to 2048. No idle timeout: a pause mid-typing would apply a
  half-typed value. A budget changed in the settings (the file is read after the App is made)
  is applied the next frame and shown in the field.
* Layout of the code: `svkt_viewer_lib` (all UI logic, no GL/GLFW, unit-tested
  headless with injected input), `svkt_viewer` (GLFW/GL3 shell). Interactive mode
  joins the discovery multicast group on 0.0.0.0:47473 (Windows Firewall may ask
  once; `--no-multicast` avoids it).

## 5. Python client (`python/svkt`)

Pure Python ≥ 3.8, standard library only. Producer side of the protocol: server
thread (TCP, heartbeat handling, Ping/Pong, SaveRequest, SetStreamLevel), multicast
announce + registry file, tiers as `collections.deque(maxlen)` with demotion on
eviction, clock log, `ticks = time.perf_counter_ns()` (`ns_per_tick = 1`; see the end of
this section for Windows with Python 3.8 / 3.9). Optional consumer authentication as in the C++
client (1.7, PROTOCOL 3.3; `python/svkt/_auth.py`, `_ed25519.py`), described at the end of this
section. API:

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
asyncio task gets its own fiber track; threads get thread tracks. A fiber's depth
and open-zone stack belong to its task: a zone ended by another thread, another task
or a plain loop callback (e.g. the `aclose()` task asyncio starts for an async
generator left with `break`) is recorded `CROSS_CONTEXT` and published to the owner's
`xend` set, like a non-owner end in the C++ client (1.4). Exceptions inside
zones are recorded as an arg (`"exception": "ValueError: ..."`).

As implemented: all threads share **one** set of tier deques (capacities in records,
default `[(100000, DETAIL), (50000, NORMAL), (25000, IMPORTANT)]`; a full tier
demotes its oldest record to the next tier if its level qualifies, else counts it as
discarded, per source thread and tier with the range of the discarded records' end
times). `TierCoverage` is computed as in the C++ client: per source thread and tier the
range of the end times of its retained records plus that of its discarded records, the
discarded part starting after the thread's newest record in an older tier and after
the records aged out of the last tier. Application threads only append to a lock-free intake deque (the small
per-thread-ish buffer); the server thread moves the intake into the shared tiers every
stream interval in batches of 1024 records, releasing the lock between batches. Past
8192 pending records an appending thread helps, but only with a non-blocking
try-acquire and at most 64 records, so application threads never wait for the tier
lock (and a re-entrant call from a finalizer or signal handler never deadlocks).
Every locked section releases the lock as the last call inside its `try` and gives it
back from the `except` path, after repairing any record queue the section left
half-updated, instead of relying on `with`/`finally` (up to Python 3.9 a signal
handler can raise after the block was popped and before `__exit__`, bpo-29988): an
exception raised by a signal handler (Ctrl+C) never leaves the lock held or the tiers
inconsistent. The other locks taken on application threads (the clock log, the
`set_system_info` entries, `init()` / `shutdown()`) are the same lock class
(`svkt/_lock.py`): a signal handler that re-enters `save()` or `set_system_info()` inside
their sections gets `_Reentrant`, and one that re-enters `init()` / `shutdown()` returns
(`init()` False; `shutdown()` leaves the outer call to finish, so a `shutdown()` re-entered
while the outer call is `init()` does not shut down).
Thread/fiber registration and track ends are lock-free (processed by the drain). A track
end also drops the track's entry from each consumer's `last_end`, so a viewer that stays
connected does not grow with thread churn (a gap still open is reported from the drops).
TrackEnd / TrackDef pseudo-records that do not fit a backpressured consumer's live queue
(`live_pseudo_max`) are not lost silently: the loss is flagged, the next take returns the
alive tracks, and the server thread reconciles the encoder's defined tracks (TrackEnd for
those no longer alive, with the end time if still known, else 0; TrackDef again for the
others), so a TrackEnd can come late but never goes missing, as in the C++ track
maintenance. Save Responses and Pongs are dropped while a consumer's queue is at the
outbound bound, counted in `Server.replies_dropped` (the C++ `control_replies_dropped`).
Forced clock samples (handshake, save) do not move the periodic ClockSync schedule.
Ended tracks keep their metadata while a retained or not yet streamed record refers to
them, plus the 65536 most recently ended; the server thread forgets the rest (an
amortized scan of the retained records and the ended tracks outside the lock, once per
8192 track ends; under the lock it only copies chunk references and forgets 256 tracks
at a time, < 0.3 ms per hold with 375k ended tracks), so thread churn does not grow
memory.
Records store args/flows as flat tuples and tiers keep frozen chunks of records, so
the garbage collector does not visit every retained record. Snapshots, live
streaming and stats finish draining the intake before they read, so history and live
data split the record stream exactly. Native threads not started by `threading`
share one track per OS thread id. The default save directory follows the C++ client
(1.7). Ticks are
`perf_counter_ns` (identity clock), so consumers never need to hold Python records back,
except on Windows with Python 3.8 / 3.9: there `perf_counter_ns` counts from interpreter
start, so `monotonic_ns` (ClockSync, Pong, Chrome origin, `clock_domain_id`) is
`ticks + offset`, the constant offset to QPC measured once at import (PROTOCOL 2.1);
the recording path is unchanged. The offset is bracketed between two ctypes QPC reads, not
read (CPython keeps its QPC start value private), so it is accurate to about 200 ns, not
exact (bound in `_clock._windows_qpc_offset`). Since those ticks are not the monotonic clock, the clock
log then samples (and streams ClockSync) every 100 ms instead of every second, as PROTOCOL
2.2 asks of such producers: a live consumer holds Python events back until the next
sample, so this bounds the wait to about 100 ms (the reader's own bound is 250 ms).

Authentication (options `auth_username` + `auth_password` or `auth_password_check`,
`auth_token` or `auth_token_check`, `auth_allowed_keys`, `auth_allowed_keys_file`,
`auth_required`; python/README.md) follows the C++ structure: a connection in state
`"handshake"` / `"auth"` stays in `_pending` (at most 8, eviction by least progress, a
connection whose response is being checked never evicted, at most 2 per source address on a
non-loopback bind), gets the stream header + `AuthRequest`, and its one `AuthResponse` goes
through the same format checks, per-method throttle (5, refilled 1/s, refunded for "ok" and
for a key not in the set) and 10 s deadline; checks run on the daemon thread `svkt-auth`
(`AuthWorker`: a `deque` and a `threading.Condition`, cancellation by removing the job under
the condition's lock, results polled by the server loop after all reads of a pass), and an
accepted connection is admitted through the existing slot / replace / Busy logic
(`_start_consumer(..., send_header=False)`, `last_rx` set at admission). Differences from C++:

* Ed25519 verification is pure Python (`_ed25519.py`, written from RFC 8032 5.1, extended
  coordinates, the decoding and cofactored rule of PROTOCOL 3.3, never raises): 4.1 ms per
  verification on Python 3.11 and 3.10, 4.2 ms on 3.8 (this PC, best of 3 x 20). It is not
  constant-time (it sees public data only) and runs only for keys in the allowed set, once per
  connection and bounded by the key bucket; under the GIL it can delay one stream tick by a few
  ms. The shared edge vectors give the same verdict as Monocypher on every line. Signing exists
  only in the tests (`tests/ed25519_ref.py`).
* Fixed credentials: only `hashlib.sha512` digests are kept (the attributes are set to `None`),
  compared with `hmac.compare_digest`, both fields always; Python strings cannot be wiped.
* Configuration errors raise `ValueError` / `TypeError` from `init()` (the Python convention;
  C++ records without a server); a random source that is not ready raises `RuntimeError`.
* The phase before the consumer header keeps `handshake_timeout_s` (5 s); C++ uses the 10 s
  authentication deadline there too. As in C++, the keys file is read only for a key that is not
  among the configured ones. Membership is a byte compare (`file_has_key`): strict base64 is
  canonical, so a line holds the key exactly when its base64 field equals the encoding of the
  presented key's blob. The curve check runs once, for a matching line, so a key that is not
  allowed costs a read and a scan of the file, not a parse of every key in it (that is what lets
  the not-member refund cost no budget; C++ does the same with `auth::file_has_key`).
  A callback allows when its result is truthy; any exception (`SystemExit` and other
  `BaseException`s included) counts as "no" and the worker keeps running. A verdict collected
  after the connection's deadline is dropped (`Error{AuthUnavailable}`), as in C++.
* Refused connections that flush their Error are capped at 16 (`MAX_AUTH_CLOSING`, the oldest is
  closed), mirroring the C++ linger cap; the shutdown join of the worker is bounded to 3 s.
* Internal counters: `Server.auth_details()`; public `stats()["auth_failures"]`.

## 6. Performance targets

* Static zone: ≤ ~25 ns enter+exit (TSC), no lock, no allocation, no syscalls.
* Zone with runtime name + 2 args: ≤ ~60 ns.
* Chunk switch ≈ once per ~1000 small events: no lock, no syscall, p50 < 1 µs.
  Worst case (free stack empty → self-recycle): ≤ 50 µs of lock spinning (≤ 100 µs with
  the copy step's second budget) plus one ≤ 64 KiB copy, on the thread's own CPU; it
  never waits for another thread to be scheduled, and drops the event instead
  (accounted). Acceptance is stated on percentiles plus on-CPU time, never on a
  maximum (a preempted application thread can always be delayed by the OS): no switch
  over 1 ms with more than 0.2 ms of on-CPU time; switch p99.99 < 1 ms on Windows,
  p99.9 < 1 ms on WSL2 under a 4-CPU contention harness (`bench/switch_latency.cpp`).
* Sustain ≥ 1 M zones/s per thread; localhost streaming keeps up with ≥ 1 M events/s.
* Memory: shared budget, no per-thread rings; an idle thread costs ≤ 1 chunk.
* Viewer: interactive (≥ 60 fps target) with ≥ 10 M zones across ≥ 3 processes.

Build notes: GCC older than 12 compiles `core.cpp` with `-fno-tree-slp-vectorize`
(per-file option in `src/client/CMakeLists.txt`): on g++-11 named zone + 2 args fell from
44-51 ns to 34 ns, g++-12 is unchanged. The snapshot's `SnapAllocator` maps exactly
`round_up(bytes, page)` with no header; if mapping fails it falls back to
`operator new(bytes + 64, align 128)` returning `base + 64`, which is 64 mod 128 and so
distinguishable from a page-aligned mapping by address alone. Slow-path counters
(`SlowPathStats`): `lock_timeouts`, `backoff_drops`, `cov_unlocked`, `events_lost_demote`,
`drain_max`, `headroom`; `PoolMutex::parks()` / `bulk_sleeps()` are R1 diagnostics.

Measured (details and conditions in `docs/PERFORMANCE.md`; 12-thread desktop, TSC 3.6 GHz):

| target | Windows (MSVC) | Linux (g++, WSL2) |
|---|---|---|
| static zone ≤ ~25 ns | 22–23 ns (hot path force-inlined; the two `rdtsc` ≈ 19 ns on both) | 21–24 ns |
| runtime name + 2 args ≤ ~60 ns | 37 ns (MSVC 19.52, chainable macros, 2026-11-22; 51–55 ns before) | 36 ns (g++ 13.3, Docker, 2026-11-22; 42–46 ns before) |
| chunk switch: lock-free p50 < 1 µs; worst case ≤ 50–100 µs spin + one ≤ 64 KiB copy | see PERFORMANCE "Chunk switch" and the latency tables (lock-free switch, round 5) | see PERFORMANCE |
| ≥ 1 M zones/s per thread | 42 M/s (1 thread) | 42 M/s |
| localhost streaming ≥ 1 M events/s | 7.6–10 M/s | ≈ 10 M/s |
| viewer ≥ 60 fps with ≥ 10 M zones / 3 processes | sweep p95 5.1 ms | p95 6.9 ms (software GL) |
