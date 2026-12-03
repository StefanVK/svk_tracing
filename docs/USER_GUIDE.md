# SVKT user guide

How to build SVKT, instrument an application, view and capture traces, and what to expect from the
library. The [README](../README.md) is the short version; the design and its rationale are in
[DESIGN.md](DESIGN.md), the wire and file format in [PROTOCOL.md](PROTOCOL.md) (normative), the
Python client in [python/README.md](../python/README.md), measurements in
[PERFORMANCE.md](PERFORMANCE.md).

Contents: [What SVKT does](#what-svkt-does) · [Prebuilt viewer and CLI](#prebuilt-viewer-and-cli) ·
[Build](#build) ·
[Using SVKT in your project](#using-svkt-in-your-project) ·
[Instrument a C++ application](#instrument-a-c-application) · [Python](#python) ·
[Viewer](#viewer) · [Remote access](#remote-access) ([authentication](#authentication-optional)) ·
[Capture, inspect, convert (CLI)](#capture-inspect-convert-cli) ·
[Recording contract](#recording-contract) · [Status and stability](#status-and-stability) ·
[Platforms and toolchains](#platforms-and-toolchains) · [Platform notes](#platform-notes) ·
[Known limitations and roadmap](#known-limitations-and-roadmap)

## What SVKT does

* **Never stalls the application.** Recording is a lock-free append into a pre-faulted
  chunk; no heap allocation, no syscalls, no I/O on the hot path. A static zone costs
  14 to 43 ns depending on the CPU (14–23 ns on five AMD CPUs from Zen 2 to Zen 5, 29–43 ns on
  three Intel Xeon generations, see [PERFORMANCE.md](PERFORMANCE.md)); one of 480 M measured zones
  took longer than 1 ms (in a cloud VM), with the pool full and partly a concurrent 88 MiB save
  running. If trace memory cannot be obtained within
  ~50-100 µs (a bulk user descheduled while holding the pool lock) the event is dropped and
  accounted, not waited for. The one exception is a thread's first contact with the pool,
  once per thread: see [Recording contract](#recording-contract).
* **Ring-buffer recording with tiers.** One shared pool (default 88 MiB) split into
  tiers: tier 0 keeps everything, older data is *demoted* to tiers that keep only
  `Normal+` / `Important+` events. Per-thread state is a slot in a fixed table plus
  one current chunk; busy threads simply use more of the shared pool.
* **Live streaming, several processes, one timeline.** Each process runs a small TCP
  server; the viewer (or `svkt capture`) connects to any number of them. Processes on
  one host share the monotonic clock exactly; other hosts are aligned by Ping/Pong.
* **Chrome-style data model.** Runtime names, typed key/value args, instants, counters,
  log messages, frame marks, **flow arrows across threads and processes**, fiber tracks
  for **C++20 coroutines** and asyncio tasks.
* **Viewer for tens of millions of events.** Dear ImGui + OpenGL; 10 M zones across 3
  processes load in ~1.3 s and render at hundreds of fps on that machine (level of detail
  work is bounded by pixels, not events).
* **Interop.** C++ library, C API, pure-Python client (stdlib only), one documented wire
  protocol, `.svkt` files, Chrome Trace Event JSON for Perfetto / `chrome://tracing`.
* Windows and Linux on x86-64 ([Platforms and toolchains](#platforms-and-toolchains)).

## Prebuilt viewer and CLI

From version 0.1.1 on, each release has the viewer `svkt_viewer` and the CLI `svkt` prebuilt for
Windows x64 and Linux x86_64 (0.1.0 has none: build it, [Build](#build)):

* `pip install svkt-viewer` ([PyPI](https://pypi.org/project/svkt-viewer/)) puts both
  executables into the environment's script directory (`Scripts` on Windows, `bin` on Linux), so
  they run by name in an activated environment or with that directory on `PATH`. Without it on
  `PATH`: `python -m svkt_viewer [options]`, and `svkt_viewer.executable("svkt")` is the CLI's
  path from Python. One wheel per platform serves every Python from 3.8 on (it contains no
  compiled Python code, only that lookup); the tracing client for Python programs is the
  separate package `svkt`.
* The archives of the [GitHub release](https://github.com/StefanVK/svk_tracing/releases):
  `svkt-<version>-windows-x64.zip` and `svkt-<version>-linux-x86_64.tar.gz`, one folder with the
  two executables, a README and the licences. Unpack anywhere and run; nothing is installed.
  `SHA256SUMS.txt` in the release lists their checksums.

Requirements:

* Windows 10 or 11 (x64). The C++ runtime is linked in, so no Visual C++ redistributable is
  needed.
* Linux x86_64 with glibc 2.28 or later (Ubuntu 20.04, Debian 10, RHEL 8 and newer), built in the
  `manylinux_2_28` container. The binaries link only glibc and `libstdc++.so.6`; the viewer
  loads the X11 and OpenGL libraries at run time and needs an X11 or XWayland display with
  OpenGL 3.0 (Mesa or a GPU driver). `svkt` needs no display.
* Remote hosts ([Remote access](#remote-access)) need the `ssh` client on `PATH`.

The binaries are not code-signed: Windows SmartScreen may warn about an unknown publisher the
first time a downloaded `svkt_viewer.exe` is started ("More info", "Run anyway"). Files that pip
installed carry no download mark and start without that warning.

`svkt_viewer` is a console program, so a shell waits for it and shows what it prints
(`--help`, `--selftest`). Started from Explorer (a double-click, a shortcut) it shows only its
window: from Windows 11 24H2 on it gets no console window (console allocation policy in its
manifest), before that the console window it is given closes as soon as the viewer starts.

`svkt_viewer --version` and `svkt --version` print the version. How the binaries are built and
released: [CONTRIBUTING.md](../CONTRIBUTING.md#releasing).

## Build

Requirements: CMake ≥ 3.21, a C++20 compiler (what is tested: [Platforms and
toolchains](#platforms-and-toolchains)), Python ≥ 3.8 for the integration tests and the Python
client. Third-party code (GoogleTest, Dear ImGui, GLFW) is fetched by CMake at pinned versions;
Monocypher (Ed25519 for the optional key authentication) is part of the source tree
(`third_party/monocypher`), so an embedded build downloads nothing.

```bash
# Windows (Visual Studio 2026; needs CMake 4.x. For VS 2022: -G "Visual Studio 17 2022")
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release -j 8
ctest --test-dir build -C Release -LE perf -j 8 --output-on-failure

# Linux
sudo apt install build-essential cmake ninja-build git ca-certificates python3 pkg-config \
     libgl-dev libgl1-mesa-dev libglu1-mesa-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
     xvfb xauth libgl1-mesa-dri       # the last three only for headless viewer tests
                                      # (docker/Dockerfile installs these plus g++ 14, g++ 15, clang 18, ccache)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -LE perf -j 8 --output-on-failure
```

`-LE perf` leaves out the entries that enforce wall-clock timing gates. Run those on their own, on
an otherwise idle machine: `ctest --test-dir build -C Release -L perf --output-on-failure` (they
run serially; a loaded machine or a VM can miss a gate once, so rerun a failure before treating it
as a regression).

Binaries land in `build/bin` (`build/bin/Release` with Visual Studio) in a standalone build:
`svkt_viewer`, `svkt` (CLI), `svkt_example_*`, `svkt_bench`. Options:
`SVKT_BUILD_{VIEWER,TOOLS,TESTS,EXAMPLES,BENCH}` (the tests fetch GoogleTest, the viewer Dear ImGui and
GLFW from GitHub at configure time); `SVKT_BUILD_SOAK` and `SVKT_BUILD_STRESS` (OFF by default)
add the opt-in soak and stress harnesses; `-DSVKT_ONLY="src/client;tests/client"` builds only the
listed component directories (faster for a single component).

What the tests cover, the Linux container that builds everything and runs all tests (C++,
integration, Python, viewer self-test under Xvfb) with each compiler, and the hosted CI:
[CONTRIBUTING.md](../CONTRIBUTING.md#test).

## Using SVKT in your project

The library is the static target `svkt::svkt` (headers `<svkt/svkt.hpp>`, `<svkt/coro.hpp>`,
`<svkt/svkt_c.h>`, `<svkt/version.h>`); `svkt::reader` is the library that consumers (CLI,
viewer) are built on. Add the checkout as a subproject:

```cmake
add_subdirectory(path/to/svk_tracing svkt)   # the second argument is needed for a path outside your tree
target_link_libraries(app PRIVATE svkt::svkt)
```

or let CMake fetch it:

```cmake
include(FetchContent)
FetchContent_Declare(svkt
  GIT_REPOSITORY https://github.com/StefanVK/svk_tracing.git
  GIT_TAG        master)                     # better: a commit hash or a release tag
FetchContent_MakeAvailable(svkt)
target_link_libraries(app PRIVATE svkt::svkt)
```

Embedded either way, only the libraries (`svkt::svkt`, `svkt::reader`) are built: the
`SVKT_BUILD_*` options default to OFF unless SVKT is the top-level project, so nothing is
downloaded at configure time, and SVKT leaves your build type, your output directories and your
`compile_commands.json` setting alone. To also build e.g. the CLI or the viewer inside your
tree, `set(SVKT_BUILD_TOOLS ON)` / `set(SVKT_BUILD_VIEWER ON)` before `add_subdirectory` (or pass
`-DSVKT_BUILD_TOOLS=ON`). The test `integration_embed_add_subdirectory` checks the
`add_subdirectory` form; the FetchContent form runs the same code but is not tested.

* Linking `svkt` into a shared object on Linux (a plugin `.so`) needs position-independent code:
  configure with `-DCMAKE_POSITION_INDEPENDENT_CODE=ON` (otherwise the link fails with a
  `R_X86_64_TPOFF32` relocation error). Each module that links `svkt` gets its own tracer (see
  Plugins under [Platform notes](#platform-notes)).
* There are no `install()` rules and no `find_package(svkt)` package yet; `cmake --install`
  installs nothing.
* The version is in `<svkt/version.h>` (`SVKT_VERSION_MAJOR` / `_MINOR` / `_PATCH`,
  `SVKT_VERSION_STRING`, and `SVKT_VERSION` to compare with `SVKT_VERSION_NUMBER(0, 2, 0)`).

## Instrument a C++ application

One concept per section, each with the smallest snippet that shows it. Two complete programs:
[examples/minimal.cpp](../examples/minimal.cpp) (init, one zone, save) and
[examples/quickstart.cpp](../examples/quickstart.cpp), which uses most of what follows in one
small pipeline; both are built and run by the tests.

[Start and stop](#start-and-stop) · [Configuration](#configuration) · [Zones](#zones) ·
[Arguments](#arguments) · [Runtime names](#runtime-names) ·
[Arguments known later](#arguments-known-later) · [Thread names](#thread-names) ·
[Counters](#counters) · [Instants and messages](#instants-and-messages) ·
[Warnings and errors](#warnings-and-errors) · [Frames](#frames) · [Levels](#levels) ·
[Tiers](#tiers) · [Colours and other options](#colours-and-other-options) ·
[Compiling instrumentation out](#compiling-instrumentation-out) · [Flows](#flows) ·
[Fibers](#fibers) · [Entering a fiber](#entering-a-fiber) · [Coroutines](#coroutines) ·
[Async zones](#async-zones) · [Saving and exporting](#saving-and-exporting) ·
[System info](#system-info) · [Process metrics](#process-metrics) · [C API](#c-api)

### Start and stop

```cpp
svkt::init();       // once, early in main()
// ...
svkt::shutdown();   // optional
```

Before `init()` (or without it) every macro records nothing, `save()` returns false and `stats()`
is all zero; `set_thread_name()` and `set_system_info()` may be called before it. `shutdown()` is
optional: at process exit the library's `atexit` handler stops its threads. After `shutdown()`
the retained data can still be saved, and a later `init()` re-activates recording with the first
call's configuration (only `min_level` is taken from the new one).

### Configuration

```cpp
svkt::Config cfg;
cfg.process_name = "inspection";   // default: the executable's name
svkt::init(cfg);
```

The producer listens on `127.0.0.1:47474` by default (the next 15 ports are tried when it is
taken): only this machine can connect; `cfg.bind_address` changes that ([Remote
access](#remote-access)). Every field with its default and meaning is in `svkt::Config` in
[include/svkt/svkt.hpp](../include/svkt/svkt.hpp); the memory is set with `cfg.tiers`
([Tiers](#tiers)). `cfg.auth` makes consumers authenticate with a password, a token or an
Ed25519 key ([Authentication](#authentication-optional)).

### Zones

```cpp
void decode() {
    SVKT_FUNCTION();      // a zone named after the function, to the end of the scope
    {
        SVKT_ZONE("parse");   // a zone from here to the end of this block
        parse();
    }
}
```

A static zone costs no lock, no allocation and no system call: 14 to 43 ns depending on the CPU
([PERFORMANCE.md](PERFORMANCE.md)). It is the light 32-byte record; each chained call below adds
exactly the room it needs. One zone macro per source line, and braces around a zone in an `if` /
`else` / loop body: an unbraced `if (x) SVKT_ZONE("a");` does not compile (instants, messages and
plots are single statements and need no braces).

### Arguments

```cpp
SVKT_ZONE("decode").args("frame", frame, "bytes", size);
```

`.arg("k", v)` adds one. Chained arguments are evaluated before the zone begins, also when it is
filtered at run time (not with `SVKT_ENABLED=0`). The run-time strings of one call share a
256-byte budget (cut and flagged `TRUNCATED` when it runs out); `.args<1024>(...)` raises it.
Instants and `SVKT_ASYNC_BEGIN` take the same chained calls.

### Runtime names

```cpp
SVKT_ZONE("").name(stage);   // the zone is named stage, e.g. "classify/odd"
```

`.name()` also takes an invocable (`.name([&] { return std::format(...); })`), called only for an
active zone.

### Arguments known later

```cpp
SVKT_ZONE_NAMED(z, "acquire");   // a zone variable
// ...
z.arg("exposure_us", exposure);
```

`SVKT_ZONE_NAMED(var, "name"[, options])` has a fixed 256-byte buffer for what is added later.

### Thread names

```cpp
svkt::set_thread_name("camera");
```

Without a name, the thread's track is labelled with a number. The name is copied (at most 63
bytes) and may be set before `init()`. `svkt::register_thread("camera")` also names the thread
and attaches it to the pool at once, which moves the one wait of a thread's life out of
latency-critical code ([Recording contract](#recording-contract)).

### Counters

```cpp
SVKT_PLOT("queue depth", static_cast<double>(queue.size()));
```

Each name is a counter track. Options go after the value: `SVKT_PLOT("name", value[, options])`.
The library records some counters of its own: [Process metrics](#process-metrics).

### Instants and messages

```cpp
SVKT_INSTANT("defect found").args("score", 0.93);
SVKT_MESSAGE(svkt::Level::Normal, "camera reconnected");
SVKT_MESSAGEF(svkt::Level::Important, "frame %u: checkpoint", frame);
```

An instant is a point on its thread's track. A message is log text: `SVKT_MESSAGE(options, text)`
and `SVKT_MESSAGEF(options, fmt, ...)` take their options first, and need them. Message text is
cut at 1 KiB.

### Warnings and errors

```cpp
SVKT_WARN("slow frame");
SVKT_ERROR("classify failed").args("frame", frame);
```

Also `SVKT_MESSAGEF(svkt::Severity::Warning, fmt, ...)` and `.severity(svkt::Severity::Error)` on
a zone (a message's severity is a constant option; for a run-time one use the C API
`svkt_message_sev`). The severity is separate from the level; instants and messages with a
severity default to `Level::Critical` so they survive demotion, and an explicit level option
wins: `SVKT_WARN("slow", svkt::Level::Normal)`,
`SVKT_MESSAGE(svkt::Level::Detail | svkt::Severity::Error, "text")` (PROTOCOL 5.1). The viewer
makes them stand out ([Warnings, errors and messages](#warnings-errors-and-messages)).

### Frames

```cpp
SVKT_FRAME("camera0");   // a frame boundary of the frame set "camera0"
```

`SVKT_FRAME` always records at `Important`.

### Levels

```cpp
SVKT_ZONE("sensor readout", svkt::Level::Detail);
```

Levels (`Detail < Normal < Important < Critical`; the default is `Normal`) drive tier retention
([Tiers](#tiers)), the runtime filter `svkt::set_min_level()`, the per-connection stream filter,
and [compile-time stripping](#compiling-instrumentation-out).

### Tiers

```cpp
cfg.tiers = {                                // one shared pool: 32 + 16 + 8 MiB
    {32ull << 20, svkt::Level::Detail},      // tier 0: the most recent data, every level
    {16ull << 20, svkt::Level::Normal},      // tier 1: older data, Normal and above
    {8ull << 20, svkt::Level::Important}};   // tier 2: oldest data, Important and above
```

When a tier is full, its oldest data is demoted to the next one, which keeps only the events of
its level and above; the last tier drops its oldest data. All tiers are one pool shared by all
threads (1 to 8 tiers; default 88 MiB in all).

### Colours and other options

```cpp
SVKT_ZONE("decode", svkt::Color{0xff8000});
```

A zone, instant or `SVKT_ASYNC_BEGIN` macro takes constant options after its name, in any order:
`svkt::Level::X`, `svkt::Color{0xRRGGBB}`, for instants and messages `svkt::Severity::X`; combine
them with `|` or list them: `SVKT_ZONE("decode", svkt::Level::Detail, svkt::Color{0xff8000})`.

### Compiling instrumentation out

```cmake
target_compile_definitions(app PRIVATE SVKT_MIN_COMPILE_LEVEL=2)   # or SVKT_ENABLED=0
```

`SVKT_MIN_COMPILE_LEVEL=2` makes the Detail and Normal macros record nothing; the chained calls of
a stripped `SVKT_ZONE` / `SVKT_FUNCTION` / `SVKT_FIBER_ZONE` and the calls on a stripped
`SVKT_ZONE_NAMED` variable are still evaluated, those of instants, messages, plots, frames, flows
and `SVKT_ASYNC_BEGIN` are not. `SVKT_ENABLED=0` removes all `SVKT_*` macros and the
`svkt::coro::TracedPromise` instrumentation, which also compiles out with
`SVKT_MIN_COMPILE_LEVEL` > 1; explicit API objects such as `svkt::Fiber`, `svkt::FiberScope` (in
`<svkt/coro.hpp>`), `svkt::AsyncZone` and the functions stay functional. Set both project-wide:
translation units that share a `TracedPromise` type must agree on them (coro.hpp).

### Flows

```cpp
const uint64_t id = svkt::new_flow_id();
{
    SVKT_ZONE("acquire").flow_begin(id);   // the arrow starts here
    queue.push({image, id});
}

// on another thread
{
    SVKT_ZONE("process").flow_end(item.id);   // the arrow ends here
}
```

`.flow_step(id)` adds a point in between. Across processes, pass the id in your own IPC message:
`flow_begin` in one process and `flow_step` / `flow_end` in another become one arrow chain
([examples/multi_process.cpp](../examples/multi_process.cpp)). `SVKT_FLOW_BEGIN(id, "post")`,
`SVKT_FLOW_STEP` and `SVKT_FLOW_END` record a named flow point in the innermost open zone.

In the viewer, the Selection panel counts a zone's *preceding* and *following* zones (as in
Chrome's trace viewer: ancestors and incoming arrows, descendants and outgoing arrows,
transitively, also through coroutine fibers) and highlights them on click.
[examples/async_pipeline.cpp](../examples/async_pipeline.cpp) shows post / callback chains with a
fan-out, a join and a coroutine hop.

### Fibers

```cpp
svkt::Fiber conn("connection 1");
// on whichever thread works for the connection:
SVKT_FIBER_ZONE(conn, "request step");   // recorded on conn's track, not the thread's
```

A fiber is a track of its own for a unit of work that is suspended and resumed on different
threads (a connection, a callback chain): depth and zones stay correct wherever it runs. At most
`Config::max_fibers` (4096) alive at once keep their own name.

### Entering a fiber

```cpp
#include <svkt/coro.hpp>

svkt::FiberScope s(conn);   // until s ends, this thread's zones go onto conn's track
```

Also the zones of everything called meanwhile; the thread's own track shows the interval. A
`FiberScope` is ended on the thread that created it and must not span a `co_await`.

### Coroutines

```cpp
#include <svkt/coro.hpp>

struct Task {   // a fire-and-forget coroutine type
    struct promise_type : svkt::coro::TracedPromise<promise_type> {
        static constexpr const char* svkt_name = "fetch";   // the fiber track's name
        Task get_return_object() { return {}; }
        std::suspend_never svkt_initial_suspend() noexcept { return {}; }
        std::suspend_never svkt_final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { std::terminate(); }
    };
};

Task fetch() {
    SVKT_ZONE("parse");   // on fetch's own fiber track, whichever thread resumes it
    co_return;
}
```

Derive your promise from `svkt::coro::TracedPromise<P>` (and use the `svkt_*` hooks instead of
`initial_suspend` / `final_suspend`) and every coroutine gets its own fiber track automatically,
with arrows from the zone that created it, from a `co_await` through the awaited coroutine's
completion back to the resumption (the awaiter names the awaited coroutine with
`svkt_awaited()`), and from the thread that woke it (`svkt::coro::note_wake`, or
`SVKT_NOTE_WAKE(handle, "post")` to name that point yourself). With one promise type for many coroutine functions
(`Task<T>`), `Task get_return_object(svkt::coro::Site site = {}) { svkt_set_site(site); ... }`
names each coroutine after its function (a lambda as `fn::<lambda:LINE>` with g++ and clang; what
each compiler reports is listed in coro.hpp). See [include/svkt/coro.hpp](../include/svkt/coro.hpp)
and [examples/coroutines.cpp](../examples/coroutines.cpp).

### Async zones

```cpp
struct Request { svkt::AsyncZone trace; /* ... */ };

SVKT_ASYNC_BEGIN(req.trace, "Requests");   // when it arrives
req.trace.end();                          // when it is done, on any thread
```

For something that is not a scope: a command, request or job begins in one place, ends in
another, perhaps on another thread, and others of its kind run at the same time. Keep the
`svkt::AsyncZone` in the object it traces; destroying it ends it too. Chained calls name it and
add arguments: `SVKT_ASYNC_BEGIN(cmd.trace, "Commands").name(cmd.name).arg("id", cmd.id)`.

While a thread works on it, that thread's zones can go onto its row:

```cpp
std::optional<svkt::FiberScope> s;   // <svkt/coro.hpp>, <optional>
if (svkt::Fiber* f = req.trace.fiber()) s.emplace(*f);   // null while tracing is off or filtered
```

The viewer shows the group "Requests" with an amber A (async) chip; overlapping requests are
packed into as many rows as needed, the header strip counts how many are in flight, and each bar
runs from `SVKT_ASYNC_BEGIN` to `end()`, so the gap before its first zone is the time it waited.
Rules: the group is a string literal; begin and end may run on different threads but not at the
same time; an `AsyncZone` cannot be copied or moved (hold the object in a `std::unique_ptr` if it
travels between queues) and can be begun again after it ended. The name and args are written when
it ends, so a running one in a live view is labelled with the group name. Under the hood each one
is a fiber of kind async ([DESIGN 1.8](DESIGN.md#18-fibers--coroutines-includesvktcorohpp) "Async
zones"; Chrome JSON tracks `async: Requests`): about 110 ns and two records per command (a
runtime-named zone alone: ~35 ns); an `AsyncZone` holds its fiber and a zone with a fixed 256-byte
buffer in place; at most `Config::max_fibers` (4096) running at once keep their own name. Full
example: [examples/commands.cpp](../examples/commands.cpp).

### Saving and exporting

```cpp
svkt::save("run.svkt");                 // everything retained, any time
svkt::export_chrome_json("run.json");   // for Perfetto / chrome://tracing
```

Both run on the calling thread and may be slow; application threads are blocked at most for the
short per-chunk critical sections of the copy. The path is UTF-8 on every platform (on Windows, pass a `std::filesystem::path` as
`reinterpret_cast<const char*>(p.u8string().c_str())`). A viewer can also ask the producer to save
on its side ([Sources and settings](#sources-and-settings); where to:
[Platform notes](#platform-notes), "Save directory").

### System info

```cpp
svkt::set_system_info("version", "2.3.1");
```

Each producer (C++ and Python) reports its machine once per connection (OS, CPU model, logical
CPUs, RAM; PROTOCOL 4 SystemInfo): shown in the process header's tooltip, the Sources panel and
`svkt info`. Your own lines go next to it, e.g. the build, the configuration in use or the camera
serial (C `svkt_set_system_info`, Python `svkt.set_system_info`). Callable before `init()` and
from any thread; setting a key again replaces its value, an empty value removes it, and a
connected viewer sees the change within about 100 ms. Saves and Chrome exports carry the entries
too. Not for hot paths: it locks and allocates.

### Process metrics

```cpp
cfg.metrics_interval_ms = 0;   // turns them off (default 100)
```

Nothing to instrument: a library thread records the process's memory, CPU time, page faults, I/O
and (per OS) handles or threads and context switches, plus the CPU and RAM use of the whole
machine (`sys.machine.cpu %`, `sys.machine.mem.used MiB`), as `sys.*` counters every 100 ms, one
per second of them for the long-term tier
([DESIGN 1.11](DESIGN.md#111-process-metrics-srcclientmetricscpp)). The viewer shows them under
"process metrics"; right-click a plot to pin it (in its process or in all processes) to a band at
the top of the timeline that does not scroll, or to hide it. The machine's RAM from the system
info is the top of the whole-machine plots.

### C API

```c
#include <svkt/svkt_c.h>

svkt_config cfg; svkt_config_init(&cfg); svkt_init(&cfg);
uint32_t loc = svkt_loc_register("decode", "decode_frame", __FILE__, __LINE__, 0, SVKT_LEVEL_NORMAL);
svkt_zone_ctx z; svkt_zone_begin(&z, loc); /* ... */ svkt_zone_end(&z);
```

For C code linked against the static library: [include/svkt/svkt_c.h](../include/svkt/svkt_c.h)
(bindings for other languages need a shared library you build yourself; see the header). Register
locations once at startup, not lazily from several threads. The caller sets `struct_size` in
`svkt_config` (`svkt_config_init()` does) and in `svkt_stats` before `svkt_get_stats()`, so a
binding built against an older header keeps working; `svkt_c_api_version()` returns the C API
version of the library actually loaded (`SVKT_C_API_VERSION` is the header's, now 5). A
`svkt_config` filled by hand is zeroed first (`reserved0` and `reserved1` must be 0);
`svkt_init()` fails for a `struct_size` that does not reach `process_name`, 0 included. The
`auth_*` fields (C API 5) configure [authentication](#authentication-optional).

## Python

```python
import sys; sys.path.insert(0, "python")        # or: pip install svkt (PyPI), pip install ./python
import svkt
svkt.init(process_name="inspection")            # TCP 127.0.0.1:47474.., listed by local viewers

with svkt.zone("load_image", path=p) as z:      # kwargs become args
    z.arg("bytes", len(img))
    z.flow_end(fid)

@svkt.traced                                     # sync and async; each asyncio task = fiber track
async def infer(img): ...

svkt.plot("queue_depth", q.qsize()); svkt.message("camera reconnected", level=svkt.CRITICAL)
app.wsgi_app = svkt.wsgi_middleware(app.wsgi_app)   # Flask/Django request zones
svkt.save("run.svkt"); svkt.export_chrome_json("run.json")
```

Python and C++ processes appear side by side on the same timeline (same clock domain on
one host). Details: [python/README.md](../python/README.md). The `auth_*` options of `init()`
configure [authentication](#authentication-optional).

## Viewer

```bash
svkt_viewer                      # lists running producers (local registry; multicast if they announce); click Connect
svkt_viewer --connect 127.0.0.1:47474 --connect 127.0.0.1:47475
svkt_viewer --open run.svkt other.svkt
svkt_viewer --demo               # realtime synthetic data, no producer needed
```

### Navigating the timeline

* Wheel and W/S = zoom around the cursor, A/D = pan, drag = pan, right-drag / Shift+drag =
  select a range (statistics), double-click = zoom to a zone, Ctrl+drag on a process header =
  shift its time offset, *Follow live*, *All flows in view*.
* The mouse's back / forward buttons (or Alt+Left / Alt+Right, or the arrows at the left of the
  toolbar) go to the previous / next selection, as in a browser.
* *Find* (Ctrl+F) searches zone names and, with *args*, argument keys and values (`camera=left`),
  in the shown processes (*hidden processes*: in all).
* In the bottom panels every name that stands for a zone (flow points, related zones, Find
  results, the selected zone's name) marks that zone in the timeline while hovered; double-click
  shows it there without changing the selection, right-click opens the zone menu.
* The selection and what is under the mouse pulse (*View > Animate highlights* turns that off).

### Tracks

* Drag the divider right of the track names to make room for long names (double-click resets it);
  a chip in front of a name marks a thread (T), a fiber (F) or an async group such as commands (A).
* *Threads and fibers* in the Sources panel lists every thread name and fiber group with a text
  filter, to show or hide them one by one or all listed at once (right-click a track label to hide
  it directly); double-click a name there (or right-click it, *Go to in timeline*) to scroll the
  timeline to it, again for its next track below.
* Threads of one name in a process, such as the workers of a thread pool, are grouped under a
  header whose strip shows how many of them are busy; click it to collapse them all into that one
  row (each thread keeps its own track when expanded; *Collapse all thread groups* in a process's
  menu).
* Right-click a thread, fiber group or counter label to pin it to a band at the top of the
  timeline that does not scroll (one thread, every thread of its name, or an item in this process
  or in all processes); drag the labels in the band to put them in the order you want.
* *Hide idle tracks* (H, on by default, as in Tracy) lays out only the threads, fibers and depth
  rows that have something in the visible time range; while you pan or zoom, rows that go idle
  stay for a second before they are hidden (View > Settings, "keep idle tracks"), so that panning
  back and forth does not make them flicker.
* A process's header (with its message markers) stays at the top while its threads scroll past
  (*View > Sticky process headers*).

### Flows and related zones

* Double-click a flow's header in Selection > Flows to bring both its ends into view.
* Flow points recorded with a name (coroutines: create, await, suspend, wake, done, resume) show
  it there and next to the points of a hovered flow in the timeline (with *View > Flow point
  names* (N): of every flow drawn).
* The Selection panel counts the zones preceding / following the selected one (through nesting
  and flow arrows) and highlights them; *arrange tracks* (R) moves their threads and fibers to the
  top of the timeline in flow order (also a thread that a flow only passes outside any zone), and
  *only these* (O) hides everything else while they are arranged.

### Warnings, errors and messages

* Warnings and errors (`SVKT_WARN`, `SVKT_ERROR`, ...) stand out in orange and red: zones get a
  striped band, also when merged into a block of tiny zones at low zoom; instants, messages and
  frames are drawn in their colour; track labels and the toolbar count them (hover a count for the
  first of them) and the overview strip marks where they are.
* E / Shift+E (or the toolbar arrows) go to the next / previous one, select it and centre the view
  on it (*errors only* in the toolbar, *this track only* in the View menu); Find and Messages
  filter by severity.
* Hovering a group of message markers on a process header lists its first messages. *Messages
  window* (M) opens a movable window with the messages of the selected range, or of the visible
  time while there is none.

### Time axis

* Right-click the time ruler (or *View > Time axis*) to label it with the wall clock (local time
  or UTC) instead of seconds from the first event; hovering the ruler and the Selection panel show
  the date and time either way, and so does resting the mouse on any time in the bottom panels
  (flow points, related zones, Messages, Find); the Messages list and the message tooltips show
  their times as the ruler does.
* Wall-clock times come from the producers' clock samples: approximate (as good as that machine's
  clock), while times between events stay exact.

### Sources and settings

* The Sources panel shows each connection's rate, queue, drops and clock alignment and can ask a
  producer to save a snapshot on its side ("save on producer").
* The View menu's settings and those in *View > Settings* are remembered between runs, in
  `%APPDATA%\svkt\viewer.ini` (Windows) or `$XDG_CONFIG_HOME/svkt/viewer.ini` (Linux;
  `~/.config/svkt/viewer.ini` when it is not set); `--no-settings` starts from the defaults
  without touching it. A memory budget typed there applies on Enter or when the field loses
  focus, not while it is being typed.
* A producer that requires authentication ([Authentication](#authentication-optional)) makes the
  viewer ask: a window "Authentication: <endpoint>" (with the process name and pid when the
  producer is listed) shows the fields of the methods the producer accepts (user and password,
  token, key file) and why it asks; Enter connects, Escape cancels. What you enter is kept in
  memory for that address until the viewer exits, and Reconnect reuses it; a password or token
  goes again without asking only to the process you entered it for (the one the window showed)
  or that accepted it, as far as the discovery list shows (when another process, or none, is
  listed there, the window asks again, prefilled). For an address without a listed process, or
  with two (a restarted producer's old entry until it expires), it goes again without asking
  only after the producer accepted it. A key
  file that cannot be used (moved, mistyped) is named in red in the window. Nothing you enter is
  written to disk, except a key file that worked, which becomes the setting *key file (authentication)* in
  *View > Settings*. After *Cancel*, right-click the session's status line in the Sources panel
  and choose *Credentials...* to try again. Hovering the state of an accepted session shows
  "authenticated (<method>)". For a producer reached directly over the network (not
  `localhost`, `127.x` or `ssh://`) the window has a checkbox "Send over an unencrypted network
  connection": without it a password or token is not sent there. `--auth-user NAME`,
  `--auth-key FILE` and the variables `SVKT_AUTH_USER`, `SVKT_AUTH_PASSWORD`, `SVKT_AUTH_TOKEN`,
  `SVKT_AUTH_KEY` are sent only to the producers named with `--connect`; for any other producer
  they only fill in the window, and nothing is sent until you confirm. Every producer gets the
  key file of the settings and the default key file (below) without asking. `--selftest` and
  `--screenshot` runs never ask (`--auth-prompt` makes a screenshot run ask as the interactive
  viewer does).

## Remote access

The stream has no encryption and, unless the application turns on
[authentication](#authentication-optional), no authentication: whoever can connect to a producer's
port reads the whole retained trace and takes one of its consumer slots. So by default a producer
listens on `127.0.0.1` only and makes itself known only on its own machine (a registry file,
multicast on loopback); nothing is reachable or announced on the network unless the application
asks for it. `127.0.0.1` is not private on a machine with other users, nor on a consumer machine
while a tunnel (below) is open: authentication is the hurdle for those.

The way to a process on another machine is an SSH tunnel to its loopback port. SSH then does the
authentication (your keys) and the encryption, and the producer keeps its defaults. The viewer
and the CLI open the tunnel themselves, with the `ssh` client of your system:

```bash
svkt_viewer --remote-host user@machine             # its producers appear in the Sources panel: click connect
svkt_viewer --connect ssh://user@machine:47474     # or straight to a producer's port there
svkt discover --ssh user@machine                   # what runs there
svkt capture ssh://user@machine:47474 -o run.svkt
```

In the viewer, type `ssh://user@machine` into the address field of the Sources panel: the host is
added, its producers are listed under it with a *connect* button each, and it is there again at the
next start (right-click the host to forget it). `ssh://user@machine:47474` connects right away.

* An address is `ssh://[user@]host[:port]`, read like `host:port` everywhere else: `port` is the
  producer's port on that machine (default 47474), not the ssh port. `host` may be a `Host` of your
  `~/.ssh/config`: that is where another ssh port, the user, the key or a jump host are set. User
  and host may consist of letters, digits, `.`, `_` and `-` only.
* Each tunnel and each listing is a login of its own (`ControlPath=none`): a connection shared
  through `ControlMaster` is not used, because a forwarding added to it would stay behind when the
  viewer ends.
* The login must work unattended: `ssh` runs without a terminal and cannot ask for a password, a
  key's passphrase or whether to trust an unknown host. Use a key that is loaded in `ssh-agent`
  (or has no passphrase), and log in once in a terminal first to accept the host's key. When a
  login fails, the Sources panel (or the CLI) shows what `ssh` said.
* What runs: one `ssh -N -L` per connection, from a free local port to `127.0.0.1:<port>` on the
  machine (so the producer there listens on `127.0.0.1` or `0.0.0.0`), ended with the
  connection; and, per host in the viewer's list, one login that prints that machine's registry
  directory every 2 s (a shell loop with `od` on Linux, PowerShell on
  Windows; nothing is installed there). That loop is the only thing it costs the traced machine
  while nobody is connected.
* The traced machine needs an SSH server (OpenSSH on Linux; the optional *OpenSSH Server* feature
  on Windows) and nothing else: no firewall rule for SVKT. Listing a Windows machine reads the
  registry of the login's user, so the traced process has to run as that user (otherwise connect
  by port).
* To the producer a tunnelled viewer is a loopback peer, so "save on producer" works as it does
  locally (`allow_remote_save`); the file is written on the traced machine.
* The traced machine's `sshd` encrypts the stream, which costs CPU there in proportion to the
  amount of data streamed.
* `SVKT_SSH_COMMAND` (environment) names another client or adds arguments, e.g.
  `ssh -F other_config`.
* The clocks of two machines are aligned from ping round trips, which now pass the tunnel: the
  alignment can be off by up to half the round trip (*rtt* of the session in the Sources panel).
  Measured to a producer on the same PC: 0.3 ms without ssh, 3 ms with the `ssh` that comes with
  Git for Windows, 57 ms with the one built into Windows (OpenSSH 9.5). Where times between
  machines matter, name the faster client. The value is split at spaces and double quotes inside
  it group a word, so a path with spaces needs quotes in the value itself, e.g. in PowerShell
  `$env:SVKT_SSH_COMMAND = '"C:\Program Files\Git\usr\bin\ssh.exe"'` (in cmd.exe
  `set SVKT_SSH_COMMAND="C:\Program Files\Git\usr\bin\ssh.exe"` keeps the quotes).

The same by hand, for any other consumer: `ssh -N -L 47474:127.0.0.1:47474 user@machine`, then
connect to `127.0.0.1:47474` (left number: any free local port; right: the producer's port there).

Without SSH, on a network where everybody may read the trace: `cfg.bind_address = "0.0.0.0"` (or
one interface's address; Python `bind_address=`) makes the port reachable from that network, and
the process is then announced there by multicast (host, process name, pid, port) every second, so
that viewers on the network list it. Multicast discovery is on by default and sent only where the
server listens (loopback only for the default bind); `cfg.discovery_multicast = false` (Python
`discovery_multicast=False`) keeps a producer to the local registry file. A
producer bound to one interface's address writes no local registry file (consumers on its machine
would connect to `127.0.0.1`, where it does not listen): it is listed through multicast only, else
connect to that address. An empty `bind_address` is refused like any address that cannot be
bound (the producer records without a server and says so on stderr): every interface is
`"0.0.0.0"`.

### Authentication (optional)

A producer can require consumers to authenticate before it shows them anything. It is off by
default; every method the application sets is accepted, and a consumer needs one of them:

* **password**: one fixed user name and password, or a check function of the application's own;
* **token**: one fixed token, or a check function;
* **key**: OpenSSH `ssh-ed25519` public keys; the consumer proves that it holds one of the private
  keys by signing a fresh challenge, so nothing reusable goes over the wire.

A consumer without a valid credential gets the producer's stream header and the list of accepted
methods, nothing else: no process name, pid or host, no history, no live data, no save. It costs
the producer no history snapshot, takes no consumer slot and replaces nobody.

What it is not:

* **Not encryption.** After the login the trace travels in clear, and so do a password and a
  token. Through an SSH tunnel ssh encrypts both; directly over the network anybody who can read
  the traffic gets them. The viewer and the CLI therefore send a password or token only to a
  loopback address or through `ssh://`, unless you allow it for that connection (viewer
  checkbox, `svkt capture --auth-allow-cleartext`). Use the key method or a tunnel on a network.
* **The producer does not prove who it is.** A local user who plants a registry file, takes a
  port of the default range before the real producer, or spoofs a multicast announcement (all
  possible without authentication too, [SECURITY.md](../SECURITY.md)) and gets you to connect
  to it obtains the password or token you type for it, or, with the key method, can pass the
  challenge on to the real producer and get one session there. Therefore credentials from the
  command line or the environment go only to endpoints named on the command line; a producer
  picked from the list makes the viewer ask, showing endpoint, process and pid; and a key is
  preferred whenever the producer accepts one. Do not check directory passwords (LDAP, operating
  system accounts) in a callback unless every consumer connects through an SSH tunnel to a
  producer it trusts.
* **Not a guarantee of access.** Somebody on the producer's machine who opens connections in a
  loop, or who sends a wrong password every second, can keep others from *logging in* for that
  long (not from streaming once they are in).

C++ (the fields of `svkt::AuthConfig` in [svkt.hpp](../include/svkt/svkt.hpp)):

```cpp
svkt::Config cfg;
cfg.auth.token = token_from_secret_store();          // token method, one fixed token
cfg.auth.required = true;                            // no server at all if the token came out empty
svkt::init(cfg);
```

The other fields; methods combine freely, but each method takes either its fixed value or its
check, not both:

```cpp
cfg.auth.username = "viewer";                          // password method: a fixed pair
cfg.auth.password = password_from_secret_store();
cfg.auth.password_check = [](std::string_view user, std::string_view password) {   // or a check
    return accounts.check(user, password);
};
cfg.auth.token_check = [](std::string_view token) { return tokens.valid(token); };  // or cfg.auth.token
cfg.auth.allowed_keys = {"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAA... alice@desk"};      // key method
cfg.auth.allowed_keys_file = "/home/app/.ssh/authorized_keys";                     // and / or a file
```

C (C API 5):

```c
static int check_password(void* user_data, const char* user, const char* password) {
    return accounts_check((struct accounts*)user_data, user, password);   /* non-zero: allowed */
}
svkt_config cfg; svkt_config_init(&cfg);
cfg.auth_token = token;                     /* copied by svkt_init */
cfg.auth_required = 1;
cfg.auth_password_fn = check_password;      /* or auth_username + auth_password */
cfg.auth_user_data = &accounts;             /* must stay valid for the life of the process */
cfg.auth_allowed_keys = "ssh-ed25519 AAAA... alice@desk\nssh-ed25519 AAAA... bob@lab";
svkt_init(&cfg);
```

Python:

```python
svkt.init("inspection", auth_token=os.environ["SVKT_TOKEN"], auth_required=True)
svkt.init("inspection", auth_username="viewer", auth_password=pw)        # or auth_password_check=fn
svkt.init("inspection", auth_allowed_keys_file="/home/app/.ssh/authorized_keys")
```

Rules for the configuration:

* Set `required` (`auth_required`) whenever a credential comes from a file, the environment or a
  configuration list: then an empty value starts no server instead of silently turning
  authentication off.
* A configuration error never opens an unauthenticated port. C++ and C: `init()` still returns
  true and records, but no server is started, and stderr says `svkt: streaming server not
  started: auth: <reason>` (the reason never contains a credential). Python: `init()` raises
  `ValueError` / `TypeError`. Errors: `required` with no method; a check function together with
  the fixed value of its method; only one of user name and password; a fixed user name, password
  or token longer than 256, 1024 or 4096 bytes, not valid UTF-8 or containing U+0000; an
  `allowed_keys` entry that is not exactly a usable `ssh-ed25519 <base64> [comment]` line; no
  random source from the operating system (Python: `RuntimeError`). In C and Python also an empty string where a
  credential or path was given, and key text without a key line.
* The library keeps only SHA-512 digests of a fixed user name, password and token (C++: its
  copies of the strings are wiped before `init()` returns). Like the other server settings, the configuration of the
  first successful `init()` stays for the life of the process.
* The keys file is read at each key attempt whose key is not one of the configured keys, so keys can be added or removed while the
  application runs. A missing file is not an error (nobody gets in with a key until it exists).
  Only **unrestricted** `ssh-ed25519` lines count: a line with options (`restrict`, `from=`,
  `command=`, `cert-authority`, ...) is skipped as a whole, because sshd would restrict that key
  and SVKT cannot. So `allowed_keys_file = "/home/app/.ssh/authorized_keys"` means "every
  unrestricted `ssh-ed25519` key in that file", a convenient choice when viewers come through an
  SSH tunnel to that account anyway. The file and its directory must be writable only by the
  application's user (not checked). Other key types are skipped; the file may have at most 64 KiB.
* Check functions (`password_check`, `token_check`, the C callbacks, Python callables):
  * run on the library thread `svkt-auth`, one call at a time, never on an application thread
    or on the streaming thread; they may block (a database lookup): connected consumers keep
    streaming, only other logins wait; one that never returns blocks every later login;
  * are called for every attempt of **any peer that reaches the port**: up to 5 failed
    attempts at once per method, then one per second. Do not check accounts that lock after
    failed attempts (anybody who knows a user name could lock it);
  * return true (non-zero) to allow; an exception counts as "no"; empty passwords and tokens
    never reach them, an empty user name can; the strings are valid during the call only;
  * must not call `init()` / `shutdown()` (recording trace events is fine). After a `shutdown()`
    that waited its 3 s for a hung check, that check may still be running. A check function in
    a DLL that is unloaded while the library lives is not allowed.
* `Stats::auth_failures` (`svkt_stats.auth_failures`, Python `stats()["auth_failures"]`)
  counts the connections refused with a wrong credential since the first `init()`: something
  to alarm on.
* Limits: 5 failed attempts at once per method, then one per second (correct attempts and keys
  that are not in the allowed set cost nothing); a consumer has 10 s from connecting to log
  in; at most 8 consumers can be logging in at once (a newcomer closes the one that got least
  far), at most 2 from one address when the producer listens on the network. Consumers that
  are logging in never get *Busy* and never replace a consumer.

On the consumer side, the viewer and `svkt capture` take credentials from:

| | viewer | `svkt capture` |
|---|---|---|
| user name | `--auth-user NAME`, `SVKT_AUTH_USER`, the window | `--auth-user NAME`, `SVKT_AUTH_USER` |
| password | `SVKT_AUTH_PASSWORD`, the window | `--auth-password-stdin`, `SVKT_AUTH_PASSWORD` |
| token | `SVKT_AUTH_TOKEN`, the window | `--auth-token-stdin`, `SVKT_AUTH_TOKEN` |
| key file | `--auth-key FILE`, `SVKT_AUTH_KEY`, the window, *View > Settings*, then the default key file | `--auth-key FILE`, `SVKT_AUTH_KEY`, then the default key file |

No option takes a password or token itself (command lines show in the process list). The
command line and the environment go to every endpoint of `svkt capture` and to the viewer's
`--connect` endpoints only ([Sources and settings](#sources-and-settings)). When the producer
accepts several methods the key is tried first, then the token, then the password; a refused one
leads to one new connection per remaining method (`svkt capture --auth-method
password|token|key` uses only that one).

The default key file is `id_ed25519` in SVKT's configuration directory, next to the viewer's
settings: `%APPDATA%\svkt\id_ed25519` (Windows), `$XDG_CONFIG_HOME/svkt/id_ed25519` or
`~/.config/svkt/id_ed25519` (Linux). If it is missing or cannot be used it is skipped. Your ssh
key `~/.ssh/id_ed25519` is used only when you name it (`--auth-key`, `SVKT_AUTH_KEY`, the
settings): as a default it would be shown to, and sign challenges for, any producer that asks,
a fake one included. Key files must be OpenSSH Ed25519 keys **without a passphrase**; ssh-agent
is not used. Create one with `ssh-keygen`, which comes with OpenSSH (also with Windows):

```bash
mkdir -p ~/.config/svkt && ssh-keygen -t ed25519 -N "" -C "svkt viewer" -f ~/.config/svkt/id_ed25519
```

```bat
rem Windows, cmd.exe
mkdir "%APPDATA%\svkt" & ssh-keygen -t ed25519 -N "" -C "svkt viewer" -f "%APPDATA%\svkt\id_ed25519"
```

(Without `-N ""`, press Enter twice at the passphrase question.) Then add the line of
`id_ed25519.pub` to the producer's `allowed_keys` or keys file. A key file that cannot be used
is reported with the reason: protected by a passphrase (with the `ssh-keygen` command for a new
key at the default path above, never over another file you named; ssh-keygen asks before it
overwrites a file), not an Ed25519 key, not an OpenSSH
private key, not a regular file of at most 16 KiB, does not exist.

Examples:

```bash
SVKT_AUTH_TOKEN=... svkt capture 127.0.0.1:47474 -o run.svkt
cat ~/.svkt-token | svkt capture ssh://user@machine:47474 -o run.svkt --auth-token-stdin
svkt_viewer --connect ssh://user@machine:47474 --auth-key ~/.ssh/id_ed25519_svkt
```

When a capture fails it says why (`no data (authentication failed (token))`, or which options
and variables to set when it had no credential) and exits 1 without touching an existing output
file. To try it out, the example programs take `--auth-token T`, `--auth-password USER:PASS`
and `--auth-keys FILE` (the C++ examples that use `examples/example_common.hpp`, such as
`svkt_example_cv_pipeline` and `svkt_example_commands`, and `python/examples/asyncio_example.py`
and `wsgi_server.py`; `svkt_example_multi_process` passes them on to the processes it starts); a password or token on a command line is for demos only.

Versions: authentication is protocol minor revision 4. A consumer from before it (SVKT 0.1.x)
connecting to a producer that requires authentication gets `producer error: authentication
required (...): this consumer is too old to authenticate ...` and no data. New consumers work
with old producers as before.

## Capture, inspect, convert (CLI)

```bash
svkt discover                                         # list producers
svkt capture 127.0.0.1:47474 127.0.0.1:47475 -o session.svkt [--seconds 30]   # Ctrl+C stops
svkt info session.svkt [--tracks] [--bench] [--budget-mb M]   # streams, tracks, counts, alignment, wall-clock span
svkt info session.svkt --severity warning [--limit N] # list warnings and errors (--severity error: errors only)
svkt convert session.svkt -o session.json             # Chrome Trace Event JSON
svkt convert a.svkt -o out.svkt                       # re-save (one input; to merge files use the viewer)
svkt gen -o big.svkt --zones 10000000 --streams 3     # synthetic data for viewer testing
svkt --version
```

`capture` buffers received data in a queue of 256 MiB by default (`--queue-mb M`). Ctrl+C,
SIGTERM, SIGHUP, Ctrl+Break and closing the console window all stop it in order: the data still
queued is written and the file is closed complete; a second stop request skips the queued rest.
`convert` onto an existing regular file (also `convert a.svkt -o a.svkt`) replaces it only once
the new file is complete (a symlink or device is written in place). `discover`
also takes `--no-multicast` (local registry only, for hosts where multicast is blocked),
`--registry-dir DIR` and `--ssh user@machine` (the producers of another machine; `capture` takes
`ssh://` addresses: see [Remote access](#remote-access)). For producers that require
authentication `capture` takes `--auth-user NAME`, `--auth-password-stdin`,
`--auth-token-stdin`, `--auth-key FILE`, `--auth-method password|token|key` and
`--auth-allow-cleartext`, and the `SVKT_AUTH_*` variables ([Authentication](#authentication-optional));
a producer that refuses it, or is busy, leaves an existing output file untouched. `gen` further accepts `--threads`, `--fibers`, `--seed`, `--same-domain`
and `--quiet`; `svkt` without arguments prints the full usage. Text that a producer supplies
(process and host names, track, zone and counter names, message text, SystemInfo, error text) is
printed to the terminal with control characters replaced: tab, CR and LF by a space, other C0
bytes, DEL and C1 controls by `?`. JSON output is written unchanged.

Chrome JSON (from the CLI, `svkt::export_chrome_json`, `svkt.export_chrome_json`, or the
viewer's *File → Export Chrome JSON*) opens in [ui.perfetto.dev](https://ui.perfetto.dev)
and `chrome://tracing`; flows become `s`/`t`/`f` arrows, fibers separate threads, open
zones `B` events (mapping: PROTOCOL §9).

## Recording contract

What an application thread can expect from the C++ library (`svkt.hpp`, "Hot-path guarantees"):

* Recording a zone, instant, counter sample or message does no heap allocation, no system call
  and no I/O, and wakes no other thread.
* Events go into the thread's current chunk without a lock. About once per 1000 small events the
  thread switches chunks, lock-free in the common case. Only when no free chunk is left does it
  try the pool lock, spinning for at most ~50 µs (never sleeping or yielding); if it does not get
  it, the event is dropped and counted in `Stats::events_dropped_no_chunk`, and the thread backs
  off for 0.2-2 ms. Events are dropped with accounting, not waited for. How long the switch takes:
  [PERFORMANCE.md](PERFORMANCE.md#chunk-switch).
* The one exception: once per thread, the thread's attach to the pool (a slot in the thread table
  and a first chunk) waits for the pool lock if a library thread holds it. The attach happens at
  the thread's first event, or earlier when the thread first creates or enters an `svkt::Fiber`
  or calls `svkt::new_flow_id()`. Calling `svkt::register_thread()` at thread start moves that
  wait out of latency-critical code.
* A thread that finds the thread table full (`Config::max_threads`) records nothing until a slot
  is free again; its events are counted as dropped.
* Losses on the way to a consumer (a slow viewer, a full tier) are reported to it as `Dropped`
  ranges and in the coverage of each tier (PROTOCOL 3 and 4); the application is not slowed down.

The Python client has no chunk pool: application threads append to an intake queue and never wait
for the tracer lock ([python/README.md](../python/README.md), "How it works").

## Status and stability

* Version 0.1 (`<svkt/version.h>`, Python `svkt.__version__`). Until 1.0, the C++, C and Python
  APIs, the wire protocol and the `.svkt` file format may change between minor versions. The wire
  and file format carry their own version numbers ([PROTOCOL.md](PROTOCOL.md)).
* Open items, known issues and open design decisions are kept in
  [STATUS.md](STATUS.md); [Known limitations](#known-limitations-and-roadmap) below
  summarises the ones a user may meet.

## Platforms and toolchains

Only what is listed as tested has been built and run; nothing else is claimed.

* **Hosted CI** (every push to `master` and every pull request): Ubuntu 24.04 x86-64 with g++ 13 (Release and
  Debug), g++ 14, g++ 15 and clang 18 (with libstdc++, not libc++), Release; Windows (GitHub's
  `windows-latest`) with MSVC, Release; the Python client with Python 3.8 and 3.12 on both.
* **Docker image** (`docker/ci.sh`): Ubuntu 24.04 with g++ 13, g++ 14, g++ 15 and clang 18,
  including the integration tests and the viewer self-test under Xvfb.
* g++ 15 is not part of Ubuntu 24.04: both environments install 15.2 from the
  `ubuntu-toolchain-r/test` PPA, which also replaces the shared libstdc++ with a newer one. In the
  Docker image that holds for all four compilers, and clang 18 builds against libstdc++ 15 there
  (against libstdc++ 14 in hosted CI).
* **Built and tested locally**, not in CI: Windows 11 with MSVC 19.52 (Visual Studio 2026; the main
  development compiler) and, earlier, MSVC 19.38 (Visual Studio 2022); WSL2 Ubuntu 22.04 with
  g++ 11 and 12. These are not rebuilt for every change.
* **Not tested**: macOS (there is no macOS-specific platform code), clang with libc++, clang
  versions before 18 (the macro header was compiled by hand with clang 14 / 15 only), and every
  architecture other than x86-64 (on other CPUs timestamps come from the OS clock instead of
  `rdtsc`; that path has not been built). Every Linux measurement comes from WSL2 or Docker,
  not from native Linux hardware.
* The C++ headers need C++20 (`svkt.hpp` stops with an `#error` below it). The viewer on Linux is
  built for X11 (XWayland works).

## Platform notes

* **Windows firewall**: a producer binds `127.0.0.1:47474` by default, which needs no firewall
  rule. Windows Defender Firewall asks once per executable for a producer told to listen on the
  network (`bind_address`, see [Remote access](#remote-access)) and for the viewer, which joins the discovery
  multicast group on `0.0.0.0:47473`; `svkt_viewer --no-multicast` avoids that (the local registry
  file still finds local producers). Tests and automated modes only bind 127.0.0.1.
* **Containers**: a published port (`docker run -p`) reaches the container's network interface,
  not its loopback, so a producer in a container needs `bind_address = "0.0.0.0"`; publish it as
  `-p 127.0.0.1:47474:47474` to keep it local to the host. Discovery does not see it (its registry
  file is inside the container): connect by port, also over ssh (`ssh://user@host:47474`). On a
  Linux bridge network the host's consumers list it by its multicast announcement (on by default)
  at the container's address. A registry directory shared with the container (a bind mount) does not work: pids
  differ between PID namespaces, so consumers hide its entries, and one running as the same user
  deletes them after 60 s (`--pid host` avoids it). A producer in WSL2 needs nothing: its
  `127.0.0.1` port is reachable from Windows at `127.0.0.1:<port>` (WSL's localhost forwarding);
  it is not in the Windows registry, so connect by address.
* **Linux viewer packages**: OpenGL + X11 development packages (see [Build](#build)). GLFW is built
  for X11 only (works under XWayland). Headless: `xvfb-run -a svkt_viewer --selftest`.
* **Discovery** is IPv4 only. The local registry lives in `%TEMP%\svkt-registry` (Windows)
  and literally `/tmp/svkt-registry` (Linux, regardless of `TMPDIR`). `%TEMP%` is per user: a
  Windows producer running under another account (a service) is not in your registry directory:
  your viewer lists it by its multicast announcement (on by default; with the default loopback
  bind on loopback only), else connect to `127.0.0.1:<port>`.
* **WSL2**: its CLOCK_MONOTONIC changes rate against the TSC in steps of up to ~5 % and its
  wall clock is stepped by the host. SVKT compensates (10 Hz clock samples, consumers
  interpolate instead of extrapolating), which leaves a cross-process placement error of
  typically < 0.1 ms, at worst ~0.4 ms measured (bound ~1 ms), instead of up to 3 ms. For exact cross-process placement
  there, set `Config::use_tsc = false` (timestamps then come straight from
  CLOCK_MONOTONIC, ~10–20 ns more per zone). Snapshot files may show "realtime" alignment
  after the WSL wall clock was stepped; they stay exactly aligned among themselves.
* **Win32 fibers** (`ConvertThreadToFiber`/`SwitchToFiber`/`DeleteFiber`): job systems
  are supported. SVKT notices a thread's exit through fiber-local storage, backed by a
  `thread_local` destructor, so a thread is retired when it exits whichever fiber it runs
  then (also after `ConvertFiberToThread`, or when its first event was recorded in a job
  fiber), and deleting a fiber never retires a thread early. Win32 fibers are not traced
  as separate tracks: zones in a job fiber record on the OS thread that runs it; use SVKT
  fibers (`SVKT_FIBER_ZONE`, `svkt::FiberScope`) for per-job tracks.
* **Plugins (DLLs / shared objects)**: `svkt` is a static library. Every module that links
  it (the executable and each plugin) gets an independent tracer with its own pool,
  service thread, server port and instance id, and zones do not nest across modules. To
  get one tracer, link `svkt` into one module and route the other modules'
  instrumentation through it (e.g. wrapper functions exported by that module). Unloading a plugin that contains
  SVKT is supported: at unload the thread-exit hook (FLS index / pthread key) is removed,
  and on Windows the tracer's memory (pool, tables, server) is freed. On Linux, a shared object
  that links `svkt` needs `-DCMAKE_POSITION_INDEPENDENT_CODE=ON` (the library is not built
  position-independent by default).
* **`Config::lock_memory`** on Windows raises the process minimum working set by the pool
  size (and a soft maximum with it). A hard maximum working set
  (`QUOTA_LIMITS_HARDWS_MAX_ENABLE`) is respected, so locking then fails
  (`stats().memory_locked == false`); the previous limits are restored if locking fails.
* **Thread table full** (`Config::max_threads`): a thread that finds no free slot records
  nothing, and every one of its events is counted in `events_dropped_no_chunk`; it starts
  recording once another thread has exited and released its slot.
* **fork()** (POSIX): tracing is disabled in the child (no locks are inherited held; the
  child gets no server thread and `init()` returns false there).
* **Save directory** for `SaveRequest`s (and Python `svkt.save()` without a path): `%TEMP%\svkt` (Windows),
  `<TMPDIR or /tmp>/svkt-<euid>` (POSIX: created 0700, refused unless it is a real directory
  owned by the user). `Config::save_directory` overrides it.
* **Slow or stuck consumers**: the producer queues at most 8 MiB per connection; beyond that
  periodic messages wait and Pongs/Responses may be dropped. Consumers close a connection
  that delivers nothing for 15 s while they are reading.

## Known limitations and roadmap

* A thread's attach to the pool can wait for the pool lock, once per thread
  ([Recording contract](#recording-contract); STATUS item 5).
* A fiber's end record (`FiberEnd`) can be lost when its thread has no slot or chunk, or under
  pool overload; the loss is counted (internally), and the fiber's track then has no end
  (STATUS item 7, DESIGN 1.8).
* Destroying an `svkt::Fiber` while it is entered on another thread is a usage error (svkt.hpp);
  it is not detected (STATUS item 7).
* A save or connect history can still have a hole when a tier turns over completely while the
  snapshot walks it, at extreme rates only (e.g. ~20 M events/s from one thread through a 768 KiB
  last tier; DESIGN 1.5, STATUS item 10).
* Reader: a live span counts as full detail even when the viewer set a stream level, so a later
  connection's tier coverage for that time is discarded (display only, no data loss; STATUS item 14).
* Reader / viewer: a stream's payload arena (args, flows, message text) ends at 4 GiB; payloads
  beyond it are not stored, which is logged and counted (STATUS item 23).
* Viewer: after a fiber's track slot is reused, state that keeps a track index (selection, Find
  hits, the related search, flow caches) can refer to the new fiber until it is refreshed
  (STATUS item 25).
* One tracer per module that links `svkt` (Plugins under [Platform notes](#platform-notes)).
* A producer serves `max_consumers` consumers at once (default 4, up to 64; one more gets
  *Busy*), e.g. two viewers and `svkt capture` on the same process.
* Authentication ([Authentication](#authentication-optional)): no encryption (password and token
  travel in clear unless tunnelled), the producer does not prove its identity, logins (not
  streams) can be blocked by a local peer, key files must have no passphrase and ssh-agent is not
  used, the signature is not bound to the producer's port (a relay on the same machine is not
  prevented), there is no `svkt keygen` (use `ssh-keygen`), and the producer list does not show
  which producers require authentication. Consumers of SVKT 0.1.x cannot connect to a producer
  that requires it.
* History on connect copies all retained data (up to the pool size) on the producer's
  server thread before sending it, once per connecting consumer (consumers that connect at
  the same moment hold their copies at the same time); saves also copy it to the heap first.
* `svkt info` / `convert` load the whole file into memory (~37 bytes per zone).
* The viewer's file dialog is a built-in ImGui browser (Save asks before it replaces a file and
  refuses a file that is still being loaded; on Windows a file whose name is not valid UTF-16 is
  listed but cannot be opened); saving a big session blocks the UI for a few seconds; process groups are reordered from a context menu (no drag and drop);
  HiDPI scaling is untested on real HiDPI monitors.
* Python: FiberSlices only for `@svkt.traced` coroutines; tier budgets are in records, not bytes.
* Text limits (cut on a UTF-8 code point boundary and flagged `TRUNCATED`):
  * Python: names, arg keys and values and message text to 4096 bytes each.
  * C++: arg keys to 255 bytes; the run-time strings of one chained call share its budget (256
    bytes by default, `.args<N>(...)` raises it, up to the 32 KiB payload limit), and each string
    is cut to 4096 bytes on the wire (`svkt::export_chrome_json` writes it whole, STATUS decision 40);
    `SVKT_ZONE_NAMED` and `AsyncZone` have 256 bytes in all; message text (`SVKT_MESSAGE` /
    `SVKT_MESSAGEF`) 1 KiB.
* Python: `svkt.frame()` records at level `NORMAL` by default, C++ `SVKT_FRAME` always at
  `Important`, so a Python producer's frames are not kept in an Important-only tier and are
  removed by an Important stream filter, where a C++ producer's stay (pass
  `level=svkt.IMPORTANT` to match).
* Roadmap: IPv6 discovery, incremental (streamed) history on connect, a native file dialog, a
  shared C library (only a static one is built so far) as the base for other client languages,
  `install()` rules and a `find_package(svkt)` package.
