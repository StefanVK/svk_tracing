# SVKT — low-overhead tracing for latency-sensitive applications

SVKT is an instrumentation-based tracing framework in the spirit of Tracy and Perfetto,
built for applications that must never stall while being observed (industrial computer
vision, robotics, trading-style pipelines). It records always-on into a fixed shared
memory pool, keeps a detailed short-term and a coarser long-term history, streams live to
a GUI from several processes at once, and saves whatever is retained on demand.

* **Never stalls the application.** Recording is a lock-free append into a pre-faulted
  chunk; no heap allocation, no syscalls, no I/O on the hot path. A static zone costs
  14 to 43 ns depending on the CPU (14–23 ns on five AMD CPUs from Zen 2 to Zen 5, 29–43 ns on
  three Intel Xeon generations, see [Performance](#performance)); one of 480 M measured zones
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

Version 0.1: the API, the wire protocol and the file format may still change before 1.0
([Status and stability](#status-and-stability)).

Documentation: [docs/DESIGN.md](docs/DESIGN.md) (components) ·
[docs/PROTOCOL.md](docs/PROTOCOL.md) (normative wire/file format) ·
[python/README.md](python/README.md) (Python client) ·
[docs/STATUS.md](docs/STATUS.md) (current state, open items and open decisions) ·
[docs/HISTORY.md](docs/HISTORY.md) (change log, review rounds, measurement history).

Contents: [Quick start](#quick-start) ·
[Using SVKT in your project](#using-svkt-in-your-project) ·
[Instrument a C++ application](#instrument-a-c-application) · [Python](#python) ·
[View it live](#view-it-live) · [Remote access](#remote-access) ·
[CLI](#capture-inspect-convert-cli) · [Recording contract](#recording-contract) ·
[Status and stability](#status-and-stability) ·
[Platforms and toolchains](#platforms-and-toolchains) · [Architecture](#architecture) ·
[Tests](#tests) · [Performance](#performance) · [Platform notes](#platform-notes) ·
[Known limitations and roadmap](#known-limitations-and-roadmap) · [Security](#security) ·
[SVKT, Tracy and Perfetto](#svkt-tracy-and-perfetto) ·
[How this was built](#how-this-was-built) · [Licence](#licence)

---

## Quick start

### Build

Requirements: CMake ≥ 3.21, a C++20 compiler (what is tested: [Platforms and
toolchains](#platforms-and-toolchains)), Python ≥ 3.8 for the integration tests and the Python
client. Third-party code (GoogleTest, Dear ImGui, GLFW) is fetched by CMake at pinned versions.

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

A Linux container that builds everything and runs all tests (C++, integration, Python,
viewer self-test under Xvfb): `docker build -t svkt-linux -f docker/Dockerfile .` then
`docker run --rm -v svkt-ccache:/ccache svkt-linux` (script: [docker/ci.sh](docker/ci.sh); Ubuntu
24.04 with g++ 13; the volume keeps the compiler cache between runs). Variants:

```bash
docker run --rm -v svkt-ccache:/ccache -e CC=gcc-14 -e CXX=g++-14 svkt-linux        # g++ 14
docker run --rm -v svkt-ccache:/ccache -e CC=gcc-15 -e CXX=g++-15 svkt-linux        # g++ 15
docker run --rm -v svkt-ccache:/ccache -e CC=clang-18 -e CXX=clang++-18 svkt-linux  # clang 18 (libstdc++)
docker run --rm -v svkt-ccache:/ccache -e BUILD_TYPE=Debug svkt-linux               # Debug build
docker run --rm -v svkt-ccache:/ccache -e SANITIZE=asan-ubsan svkt-linux            # ASan + UBSan, serial ctest
docker run --rm -v svkt-ccache:/ccache -e PERF=1 svkt-linux                         # + timing gates, svkt_bench (idle machine)
```

Every mode first checks that the public headers are ASCII and fails on any compiler warning
outside `_deps`; the default run (g++ 13, Release) also runs cppcheck
([tools/cppcheck.py](tools/cppcheck.py)) and fails on any finding. The other settings are listed
at the top of `docker/ci.sh`.

GitHub Actions ([.github/workflows/ci.yml](.github/workflows/ci.yml)) runs for every push to
`master` and every pull request: the full tree on Linux (g++ 13, g++ 14, g++ 15 and clang 18 in
Release, g++ 13 in Debug; Ninja) and Windows (MSVC, Release), failing on compiler warnings; ctest
without the `integration` and `perf` labels (on Windows also without `viewer_selftest`, which
needs OpenGL), a failed test rerun once; the Python tests with Python 3.8 and 3.12 on Linux and
Windows; the ASCII check of the public headers; and cppcheck over the repository's sources.

### Using SVKT in your project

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

### Instrument a C++ application

An excerpt of [examples/quickstart.cpp](examples/quickstart.cpp), which is built and run by the
smoke test `svkt_example_quickstart_smoke` (`// ...` marks left-out lines; `spin_us()` stands for
work, `example::` for the examples' command-line and reporting helpers):

```cpp
#include <svkt/svkt.hpp>

void camera(int seconds) {
    svkt::set_thread_name("camera");
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (uint32_t frame = 0; std::chrono::steady_clock::now() < t_end && !example::stop_flag(); ++frame) {
        SVKT_FRAME("camera0");  // frame boundary on the "camera0" frame set
        const uint64_t fid = svkt::new_flow_id();
        SVKT_ZONE("acquire").args("frame", frame, "exposure_us", 800.0).flow_begin(fid);  // args; arrow starts here
        {
            SVKT_ZONE("sensor readout", svkt::Level::Detail);  // Detail: kept only in the short-term tier
            spin_us(300);
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_queue.push_back({frame, fid});
            SVKT_PLOT("queue depth", static_cast<double>(g_queue.size()));  // counter track
        }
        // ...
    }
    // ...
}

void worker(int index) {
    svkt::set_thread_name("worker " + std::to_string(index));
    for (;;) {
        Task t;
        // ... (wait for the next Task from the queue; return when the camera has stopped)
        SVKT_ZONE("process frame").flow_end(t.flow).args("frame", t.frame, "worker", index);  // arrow ends here
        {
            SVKT_ZONE("detect");  // static zone: ~20-45 ns, no lock, no allocation
            spin_us(1500 + static_cast<int>(t.frame % 7) * 200);
        }
        const std::string stage = t.frame % 2 ? "classify/odd" : "classify/even";
        {
            SVKT_ZONE("").name(stage);  // runtime-named zone
            spin_us(400);
        }
        if (t.frame % 50 == 0) SVKT_MESSAGEF(svkt::Level::Important, "frame %u: checkpoint", t.frame);
        if (t.frame % 97 == 0) SVKT_INSTANT("defect found").args("frame", t.frame, "score", 0.93);
    }
}

// A unit of work that is suspended and resumed on different threads (e.g. a coroutine or a callback chain):
// its own fiber track keeps depth and zones correct wherever it runs.
void fiber_demo() {
    svkt::Fiber conn("connection 1");
    for (int step = 0; step < 3; ++step) {
        std::thread([&conn, step] {
            svkt::set_thread_name("io " + std::to_string(step));
            SVKT_FIBER_ZONE(conn, "request step");  // recorded on conn's track, not the thread's
            spin_us(200);
        }).join();
    }
}

int main(int argc, char** argv) {
    // ... (command-line options)
    svkt::Config cfg = example::make_config(o, "quickstart");
    cfg.tiers = {                                    // one shared pool: 32 + 16 + 8 MiB
        {32ull << 20, svkt::Level::Detail},          // tier 0: the most recent data, every level
        {16ull << 20, svkt::Level::Normal},          // tier 1: older data, Normal and above
        {8ull << 20, svkt::Level::Important}};       // tier 2: oldest data, Important and above
    if (!svkt::init(cfg)) return 1;
    // ... (run camera, two workers and fiber_demo, join them)
    example::save_and_report(o.save);  // svkt::save("x.svkt") or svkt::export_chrome_json("x.json")
    svkt::shutdown();
    return 0;
}
```

A few more calls that the example does not make (this block is not compiled by the tests):

```cpp
svkt::Config cfg;                                   // without the examples' helper
cfg.process_name = "inspection";
// cfg.bind_address = "0.0.0.0";                    // default 127.0.0.1:47474 (+15 probing): this machine only
svkt::init(cfg);

SVKT_ZONE_NAMED(z, "acquire");                      // a zone variable, for args known later
z.arg("frame", frame).arg("exposure_us", exposure);
if (!ok) SVKT_ERROR("classify failed").args("frame", frame);   // an error instant, kept long-term

svkt::save("run.svkt");                             // everything retained, any time
svkt::export_chrome_json("run.json");               // Perfetto / chrome://tracing
```

* **Levels** (`Detail < Normal < Important < Critical`) drive tier retention, the runtime
  filter `svkt::set_min_level()`, the per-connection stream filter, and compile-time
  stripping (`-DSVKT_MIN_COMPILE_LEVEL=2` makes the Detail and Normal macros record nothing; the
  chained calls of a stripped `SVKT_ZONE` / `SVKT_FUNCTION` / `SVKT_FIBER_ZONE` and the calls on a
  stripped `SVKT_ZONE_NAMED` variable are still evaluated, those of instants, messages, plots,
  frames, flows and `SVKT_ASYNC_BEGIN` are not; `-DSVKT_ENABLED=0` removes all `SVKT_*` macros
  and the `svkt::coro::TracedPromise` instrumentation, which also compiles out with
  `SVKT_MIN_COMPILE_LEVEL` > 1; explicit API objects such as `svkt::Fiber`, `svkt::FiberScope`
  (in `<svkt/coro.hpp>`), `svkt::AsyncZone` and the functions stay functional).
* **Options and chained calls**: a zone, instant or `SVKT_ASYNC_BEGIN` macro takes constant
  options after its name, a plot after its value (`SVKT_PLOT("name", value[, options])`), in any
  order (`svkt::Level::X`, `svkt::Color{0xRRGGBB}`, for instants
  and messages `svkt::Severity::X`; combine with `|`). `SVKT_MESSAGE(options, text)` and
  `SVKT_MESSAGEF(options, fmt, ...)` take them first, and need them:
  `SVKT_MESSAGE(svkt::Level::Normal, "camera reconnected")`. Zones, instants and `SVKT_ASYNC_BEGIN` take
  chained calls: `.args("k", v, ...)`, `.arg("k", v)`, `.name(runtime_name)`,
  `.flow_begin/step/end(id)`, `.severity(sev)`:
  `SVKT_ZONE("decode", svkt::Level::Detail, svkt::Color{0xff8000}).name(src).args("bytes", n);`.
  `.name()` also takes an invocable (`.name([&] { return std::format(...); })`), called only
  for an active zone. Chained arguments are evaluated before the zone begins, also when it
  is filtered at run time (not with `SVKT_ENABLED=0`). A zone without chained calls is the
  light 32-byte one; each call adds exactly the room it needs, and the run-time strings of one
  call share a 256-byte budget (cut and flagged `TRUNCATED` when it runs out;
  `.args<1024>(...)` raises it). `SVKT_ZONE_NAMED(var, "name"[, options])` declares a zone
  variable for args added later (`var.arg(k, v)`), with a fixed 256-byte buffer. One zone macro
  per source line, and braces around a zone in an `if` / `else` / loop body: an unbraced
  `if (x) SVKT_ZONE("a");` does not compile (instants, messages and plots are single statements
  and need no braces).
* **Warnings and errors**: `SVKT_WARN("name")`, `SVKT_ERROR("name").args("k", v)`,
  `SVKT_MESSAGEF(svkt::Severity::Warning, fmt, ...)`, `.severity(svkt::Severity::Error)` on a
  zone (a message's severity is a constant option; for a run-time one use the C API
  `svkt_message_sev`). The severity is separate from the level; instants and messages with a
  severity default to `Level::Critical` so they survive demotion, and an explicit level option
  wins: `SVKT_WARN("slow", svkt::Level::Normal)`, `SVKT_MESSAGE(svkt::Level::Detail | svkt::Severity::Error, "text")`
  (PROTOCOL 5.1).
* **Coroutines**: derive your promise from `svkt::coro::TracedPromise<P>` and every
  coroutine gets its own fiber track automatically, with arrows from the zone that created
  it, from a `co_await` through the awaited coroutine's completion back to the resumption
  (the awaiter names the awaited coroutine with `svkt_awaited()`), and from the thread that
  woke it (`svkt::coro::note_wake`, or `SVKT_NOTE_WAKE(handle, "post")` to name that point yourself;
  `SVKT_FLOW_BEGIN(id, "post")` does the same for flows drawn by hand; these flow names are
  provisional, see [Status and stability](#status-and-stability)). With one promise type for many
  coroutine functions (`Task<T>`), `Task get_return_object(svkt::coro::Site site = {}) {
  svkt_set_site(site); ... }` names each coroutine after its function (a lambda as
  `fn::<lambda:LINE>` with g++ and clang; what each compiler reports is listed in coro.hpp). See
  [include/svkt/coro.hpp](include/svkt/coro.hpp) and [examples/coroutines.cpp](examples/coroutines.cpp).
* **Across processes**: pass the flow id in your own IPC message; `flow_begin` in one
  process and `flow_step`/`flow_end` in another become one arrow chain
  ([examples/multi_process.cpp](examples/multi_process.cpp)).
* **Whole chains in the viewer**: the Selection panel counts a zone's *preceding* and *following*
  zones (as in Chrome's trace viewer: ancestors and incoming arrows, descendants and outgoing
  arrows, transitively, also through coroutine fibers) and highlights them on click.
  [examples/async_pipeline.cpp](examples/async_pipeline.cpp) shows post / callback chains with a
  fan-out, a join and a coroutine hop.
* **C API** for C code linked against the static library: [include/svkt/svkt_c.h](include/svkt/svkt_c.h)
  (bindings for other languages need a shared library you build yourself; see the header). The
  caller sets `struct_size` in `svkt_config` (`svkt_config_init()` does) and in `svkt_stats`
  before `svkt_get_stats()`, so a binding built against an older header keeps working;
  `svkt_c_api_version()` returns the C API version of the library actually loaded
  (`SVKT_C_API_VERSION` is the header's, now 4). A `svkt_config` filled by hand is zeroed first
  (its last field, `reserved0`, must be 0); `svkt_init()` fails for a `struct_size` that does not
  reach `process_name`, 0 included.
* **Process metrics** come for free: a library thread records the process's memory, CPU time,
  page faults, I/O and (per OS) handles or threads and context switches, plus the CPU and RAM
  use of the whole machine (`sys.machine.cpu %`, `sys.machine.mem.used MiB`), as `sys.*`
  counters every 100 ms, one per second of them for the long-term tier (`Config::metrics_interval_ms`, 0 = off;
  [DESIGN 1.11](docs/DESIGN.md)). The viewer shows them under "process metrics"; right-click a
  plot to pin it (in its process or in all processes) to a band at the top of the timeline that
  does not scroll, or to hide it. Each producer (C++ and Python) also reports its machine once
  per connection (OS, CPU model, logical CPUs, RAM; PROTOCOL 4 SystemInfo): shown in the process
  header's tooltip, the Sources panel and `svkt info`, and used as the top of the
  whole-machine plots.
* **Your own lines in that system info**: `svkt::set_system_info("version", "2.3.1")` (C
  `svkt_set_system_info`, Python `svkt.set_system_info`), e.g. the build, the configuration in
  use or the camera serial. Callable before `init()` and from any thread; setting a key again
  replaces its value, an empty value removes it, and a connected viewer sees the change within
  about 100 ms. Saves and Chrome exports carry the entries too.

#### Commands, requests, jobs: async zones

Something that is not a scope (it begins in one place, ends in another, perhaps on another
thread, and others of its kind run at the same time) is an `svkt::AsyncZone`. Keep one in the
object it traces:

```cpp
#include <svkt/svkt.hpp>   // svkt::AsyncZone, SVKT_ASYNC_BEGIN
#include <svkt/coro.hpp>   // svkt::FiberScope
#include <optional>

struct Command { std::string name; uint64_t id; svkt::AsyncZone trace; /* ... */ };

// when the command arrives: a bar in the group "Commands", named after the command
SVKT_ASYNC_BEGIN(cmd.trace, "Commands").name(cmd.name).arg("id", cmd.id);

// optional, while a thread works on it: that thread's zones go onto the command's row
// (fiber() is null while tracing is off or the zone is filtered out: execute() runs either way)
{
    std::optional<svkt::FiberScope> s;
    if (svkt::Fiber* f = cmd.trace.fiber()) s.emplace(*f);
    execute(cmd);
}

// when it is done, on any thread (destroying the Command does the same)
cmd.trace.end();
```

The viewer shows the group "Commands" with an amber A (async) chip; overlapping commands are packed
into as many rows as needed, the header strip counts how many are in flight, and each bar runs
from `SVKT_ASYNC_BEGIN` to `end()`, so the gap before its first zone is the time it waited.
Rules: the group is a string literal; begin and end may run on different threads but not at the
same time; an `AsyncZone` cannot be copied or moved (hold the command in a `std::unique_ptr` if
it travels between queues) and can be begun again after it ended. The command's name and args
are written when it ends, so a running command in a live view is labelled with the group name.
Under the hood each one is a fiber of kind async ([DESIGN 1.8](docs/DESIGN.md) "Async zones";
Chrome JSON tracks `async: Commands`): about 110 ns and
two records per command (a runtime-named zone alone: ~35 ns); an `AsyncZone` holds its fiber and a
zone with a fixed 256-byte buffer in place; at most
`Config::max_fibers` (4096) running at once keep their own name. Full example:
[examples/commands.cpp](examples/commands.cpp).

### Python

```python
import sys; sys.path.insert(0, "python")        # or: pip install ./python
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
one host). Details: [python/README.md](python/README.md).

### View it live

```bash
svkt_viewer                      # lists running producers (local registry; multicast if they announce); click Connect
svkt_viewer --connect 127.0.0.1:47474 --connect 127.0.0.1:47475
svkt_viewer --open run.svkt other.svkt
svkt_viewer --demo               # realtime synthetic data, no producer needed
```

Timeline basics: wheel and W/S = zoom around the cursor, A/D = pan, drag = pan, right-drag / Shift+drag =
select a range (statistics), double-click = zoom to a zone, Ctrl+drag on a process header =
shift its time offset, *Follow live*, *All flows in view*. The mouse's back / forward buttons (or Alt+Left /
Alt+Right, or the arrows at the left of the toolbar) go to the previous / next selection, as in a browser. Drag the divider right of the track
names to make room for long names (double-click resets it); a chip in front of a name marks a
thread (T), a fiber (F) or an async group such as commands (A). *Find* (Ctrl+F) searches zone names and, with *args*, argument
keys and values (`camera=left`), in the shown processes (*hidden processes*: in all). In the bottom panels every name that stands for a zone (flow
points, related zones, Find results, the selected zone's name) marks that zone in the timeline while
hovered; double-click shows it there without changing the selection, right-click opens the zone menu.
Double-click a flow's header in Selection > Flows to bring both its ends into view. Flow points recorded with a name
(coroutines: create, await, suspend, wake, done, resume) show it there and next to the points of a hovered flow in the timeline (with *View > Flow point names* (N): of every flow drawn). The selection
and what is under the mouse pulse (*View > Animate highlights* turns that off). The Selection panel counts
the zones preceding / following the selected one (through nesting and flow arrows) and
highlights them; *arrange tracks* (R) moves their threads and fibers to the top of the
timeline in flow order (also a thread that a flow only passes outside any zone), and *only these* (O) hides everything else while they are arranged. *Threads and fibers* in the Sources panel lists every thread name
and fiber group with a text filter, to show or hide them one by one or all listed at once
(right-click a track label to hide it directly); double-click a name there (or right-click it,
*Go to in timeline*) to scroll the timeline to it, again for its next track below. Threads of one name in a process, such as the
workers of a thread pool, are grouped under a header whose strip shows how many of them are busy;
click it to collapse them all into that one row (each thread keeps its own track when expanded;
*Collapse all thread groups* in a process's menu). Right-click a thread, fiber group or counter
label to pin it to a band at the top of the timeline that does not scroll (one thread, every
thread of its name, or an item in this process or in all processes); drag the labels in the
band to put them in the order you want. *Hide idle tracks* (H, on by default, as in
Tracy) lays out only the threads, fibers and depth rows that have something in the visible
time range; while you pan or zoom, rows that go idle stay for a second before they are hidden
(View > Settings, "keep idle tracks"), so that panning back and forth does not make them
flicker. Warnings and errors (`SVKT_WARN`, `SVKT_ERROR`, ...) stand out in orange and red:
zones get a striped band, also when merged into a block of tiny zones at low zoom; instants,
messages and frames are drawn in their colour; track labels and the toolbar count them (hover a
count for the first of them) and the overview strip marks where they are. E / Shift+E (or the toolbar arrows) go to the next / previous
one, select it and centre the view on it (*errors only* in the toolbar, *this track only* in the
View menu); Find and Messages filter by severity. Right-click the time ruler (or *View > Time axis*) to label it
with the wall clock (local time or UTC) instead of seconds from the first event; hovering
the ruler and the Selection panel show the date and time either way, and so does resting
the mouse on any time in the bottom panels (flow points, related zones, Messages, Find); the Messages
list and the message tooltips show their times as the ruler does. Hovering a group of message markers
on a process header lists its first messages. A process's header (with its message markers) stays at
the top while its threads scroll past (*View > Sticky process headers*), and *Messages window* (M)
opens a movable window with the messages of the selected range, or of the visible time while there is
none. Wall-clock times come
from the producers' clock samples: approximate (as good as that machine's clock), while
times between events stay exact. The Sources panel shows each
connection's rate, queue, drops and clock alignment and can ask a producer to save a
snapshot on its side ("save on producer"). The View menu's settings and those in *View > Settings*
are remembered between runs, in `%APPDATA%\svkt\viewer.ini` (Windows) or
`$XDG_CONFIG_HOME/svkt/viewer.ini` (Linux; `~/.config/svkt/viewer.ini` when it is not set); `--no-settings` starts from the defaults without touching it. A memory
budget typed there applies on Enter or when the field loses focus, not while it is being typed.

### Remote access

The stream has no authentication and no encryption: whoever can connect to a producer's port
reads the whole retained trace and takes one of its consumer slots. So by default a producer listens
on `127.0.0.1` only and makes itself known only through a registry file on its own machine;
nothing is reachable or announced on the network unless the application asks for it.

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

### Capture, inspect, convert (CLI)

```bash
svkt discover                                         # list producers
svkt capture 127.0.0.1:47474 127.0.0.1:47475 -o session.svkt [--seconds 30]   # Ctrl+C stops
svkt info session.svkt [--tracks] [--bench] [--budget-mb M]   # streams, tracks, counts, alignment, wall-clock span
svkt info session.svkt --severity warning [--limit N] # list warnings and errors (--severity error: errors only)
svkt convert session.svkt -o session.json             # Chrome Trace Event JSON
svkt convert a.svkt -o out.svkt                       # re-save (one input; to merge files use the viewer)
svkt gen -o big.svkt --zones 10000000 --streams 3     # synthetic data for viewer testing
```

`capture` buffers received data in a queue of 256 MiB by default (`--queue-mb M`). Ctrl+C,
SIGTERM, SIGHUP, Ctrl+Break and closing the console window all stop it in order: the data still
queued is written and the file is closed complete; a second stop request skips the queued rest.
`convert` onto an existing regular file (also `convert a.svkt -o a.svkt`) replaces it only once
the new file is complete (a symlink or device is written in place). `discover`
also takes `--no-multicast` (local registry only, for hosts where multicast is blocked),
`--registry-dir DIR` and `--ssh user@machine` (the producers of another machine; `capture` takes
`ssh://` addresses: see Remote access). `gen` further accepts `--threads`, `--fibers`, `--seed`, `--same-domain`
and `--quiet`; `svkt` without arguments prints the full usage. Text that a producer supplies
(process and host names, track, zone and counter names, message text, SystemInfo, error text) is
printed to the terminal with control characters replaced: tab, CR and LF by a space, other C0
bytes, DEL and C1 controls by `?`. JSON output is written unchanged.

Chrome JSON (from the CLI, `svkt::export_chrome_json`, `svkt.export_chrome_json`, or the
viewer's *File → Export Chrome JSON*) opens in [ui.perfetto.dev](https://ui.perfetto.dev)
and `chrome://tracing`; flows become `s`/`t`/`f` arrows, fibers separate threads, open
zones `B` events (mapping: PROTOCOL §9).

---

## Recording contract

What an application thread can expect from the C++ library (`svkt.hpp`, "Hot-path guarantees"):

* Recording a zone, instant, counter sample or message does no heap allocation, no system call
  and no I/O, and wakes no other thread.
* Events go into the thread's current chunk without a lock. About once per 1000 small events the
  thread switches chunks, lock-free in the common case. Only when no free chunk is left does it
  try the pool lock, spinning for at most ~50 µs (never sleeping or yielding); if it does not get
  it, the event is dropped and counted in `Stats::events_dropped_no_chunk`, and the thread backs
  off for 0.2-2 ms. Events are dropped with accounting, not waited for.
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
for the tracer lock ([python/README.md](python/README.md), "How it works").

## Status and stability

* Version 0.1 (`<svkt/version.h>`, Python `svkt.__version__`). Until 1.0, the C++, C and Python
  APIs, the wire protocol and the `.svkt` file format may change between minor versions. The wire
  and file format carry their own version numbers ([PROTOCOL.md](docs/PROTOCOL.md)).
* The flow interface is provisional and its names may change before 1.0: `SVKT_FLOW_BEGIN` /
  `SVKT_FLOW_STEP` / `SVKT_FLOW_END`, `SVKT_NOTE_WAKE`, in C `svkt_flow`, `svkt_zone_flow`,
  `svkt_args_flow`, `SVKT_FLOW_PHASE_*` and `svkt_fiber_note_wake`, in Python `svkt.flow_begin` /
  `flow_step` / `flow_end`.
* Open items, known issues and open design decisions are kept in
  [docs/STATUS.md](docs/STATUS.md); [Known limitations](#known-limitations-and-roadmap) below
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

---

## Architecture

```
 application threads ──► shared chunk pool (tier 0 → demotion → tier 1 → tier 2)
        │ lock-free append into the thread's current chunk         ▲  service thread:
        ▼                                                          │  demotion, clock log
   svkt-server thread ── TCP (4 consumers, up to 64) ──► svkt_viewer / svkt capture
        │  history snapshot + live chunk tailing,                  (svkt_reader library:
        │  Dropped/recovery, ClockSync 10/s, OpenZone sets           decoder, connection,
        └─ svkt-save thread: save()/SaveRequest → .svkt / JSON       model, LOD, export)
```

* **Library** (`src/client`, target `svkt::svkt`): shared chunk pool with per-tier FIFOs,
  16-byte record headers with 40-bit per-thread sequence numbers (deduplication and gap
  detection through demotion), a fair-to-application-threads pool lock, background
  demotion, clock log (TSC with piecewise-linear mapping to the OS monotonic clock),
  streaming server with loss recovery from lower tiers, discovery, save worker.
* **Reader** (`src/reader`, target `svkt::reader`): incremental decoder, multi-stream
  `.svkt` files, TCP connection with bounded backpressure queue, discovery, the trace model
  (chunked per-depth lanes with block summaries, LOD iteration, flows, statistics, memory
  budget), Chrome JSON exporter.
* **Viewer** (`viewer/`), **CLI** (`tools/cli`), **Python client** (`python/`), examples,
  benchmarks and tests.

DESIGN.md describes each component, PROTOCOL.md the wire and file format every client and
consumer implements.

## Tests

`ctest` runs, each as its own process: the library tests (`svkt_client_*`: unit, API and macro
patterns, chained calls, tiers, record sizes, chunk pool, fiber metadata, no allocation on the
recording path, streaming server, coroutines, process metrics, version, C API compiled as C), a
plugin-DLL unload / process-exit test (Windows), the reader tests (incl. fuzzing, brute-force LOD
checks and the CLI's output), a CLI smoke test, the viewer unit tests and a GL self-test, the
example smoke tests, and the end-to-end integration tests in [tests/integration](tests/integration)
(label `integration`; integration tests that cannot run, e.g. without a display, report "skipped"):

| scenario | what it checks |
|---|---|
| `cpp_capture` | C++ example → `svkt capture` → `svkt info` / `convert` → JSON validated |
| `mixed_capture` | Python + C++ producers in one capture: both streams, same clock domain, overlapping |
| `saves` | `svkt::save()`, Python `save()`/JSON, SaveRequest (native + JSON) via the reader's `Connection` |
| `multi_process` | 4 processes captured together: every cross-process flow chain complete and causally ordered |
| `viewer` | `svkt_viewer --open <capture> --screenshot` (Xvfb on headless Linux) |
| `embed_add_subdirectory` | SVKT added to another project with `add_subdirectory`: only the libraries are configured, nothing is downloaded, the parent's build type and output directories stay; a C and a C++ program build and link against `svkt::svkt` |

The entries ending in `_perf` (label `perf`: four client test programs and the reader tests) rerun
the test cases with wall-clock timing gates and enforce them; they run serially and belong on an
idle machine (see Build).

Long-running soak and sanitizer stress harnesses are opt-in: [tests/soak](tests/soak/README.md),
[tests/stress](tests/stress/README.md) (`-DSVKT_BUILD_SOAK=ON` / `-DSVKT_BUILD_STRESS=ON`).

The Python client has its own suite: `cd python && python -m unittest discover -s tests`.

## Performance

**Instrumentation cost and latency** are measured with `svkt_bench` on several machines; the
full tables, how they were measured and what is still missing (an Intel desktop CPU, Windows on
a second machine) are in [docs/PERFORMANCE.md](docs/PERFORMANCE.md), generated from the result
files in `bench/results`. In short (2026-11-29, Release builds, single thread, median of five
runs; the cloud rows are one g++ 13 binary):

| CPU (where) | timestamp read | static zone `SVKT_ZONE` | zone + 2 numeric args | runtime-named zone + 2 args | zone filtered out by level | M zones/s, 1 / 4 threads |
|---|---:|---:|---:|---:|---:|---:|
| AMD Ryzen 9 9950X, Zen 5 (desktop PC, Linux on the hardware, GCC 15.3) | 7.0 ns | 14.3 ns | 15.0 ns | 16.1 ns | 0.8 ns | 69 / 269 |
| AMD Ryzen 5 3600, Zen 2 (desktop PC, Windows, MSVC 19.52) | 9.4 ns | 23.3 ns | 28.0 ns | 36.6 ns | 2.3 ns | 42 / 145 |
| AMD EPYC 9B45, Zen 5 (cloud VM) | 9.3 ns | 18.8 ns | 19.4 ns | 19.8 ns | 1.2 ns | 53 / 211 |
| AMD EPYC 9B14, Zen 4 (cloud VM) | 10.3 ns | 21.1 ns | 22.1 ns | 28.1 ns | 2.4 ns | 47 / 183 |
| AMD EPYC 7B13, Zen 3 (cloud VM) | 10.6 ns | 23.0 ns | 25.0 ns | 32.9 ns | 2.3 ns | 43 / 165 |
| Intel Xeon, Cascade Lake (cloud VM) | 8.0 ns | 29.1 ns | 34.8 ns | 45.5 ns | 2.1 ns | 34 / 136 |
| Intel Xeon Platinum 8581C, Emerald Rapids (cloud VM) | 11.9 ns | 32.3 ns | 37.2 ns | 61.7 ns | 1.2 ns | 30 / 111 |
| Intel Xeon Platinum 8481C, Sapphire Rapids (cloud VM) | 16.1 ns | 43.1 ns | 49.0 ns | 82.0 ns | 1.9 ns | 23 / 91 |

* A zone reads the timestamp counter twice, so its cost depends first on what that read costs
  on the CPU. Measure on your own hardware before relying on a number
  ([CONTRIBUTING](CONTRIBUTING.md#benchmark-results-of-a-machine)).
* On every AMD CPU measured the timestamp counter advances in steps of 10 ns: durations in a
  trace recorded there are multiples of 10 ns. On the Intel CPUs the step is below 1 ns.
* Latency of single events with 4 writer threads, the pool full and background demotion running:
  median 20–61 ns, p99.99 0.2–2.8 µs (0.8–4.3 µs with a concurrent 88 MiB `save()` loop). One
  of 480 M measured zones took longer than 1 ms (2.6 ms, in a cloud VM). The library's own slow
  path, a chunk switch that has to recycle a chunk itself (next paragraph), took at most 74 µs
  in all but one of 468 K switches (102 µs, in a cloud VM); nearly all events above 100 µs are
  the operating system or the hypervisor preempting the thread, and how many there are depends
  on the machine: at most 2 per 20 M on Linux without a hypervisor and on most cloud nodes,
  16–51 on a desktop PC running Windows with Hyper-V, up to 92 on a noisy cloud node.
* Above about 500 M zones/s in total (16 or more threads of the Zen 5 desktop at full speed) the
  default 88 MiB pool is outrun and events are dropped and counted: 0.07 % at 16 threads, 5 %
  at 32.

**Chunk switch** (once per ~1000 small events, the only slow path of a recording thread after its
attach, see [Recording contract](#recording-contract)):
it takes no lock in the common case (lock-free free stack and closed list, no syscall).
Only when the free stack is empty does a thread recycle a chunk itself: it spins at most
50 µs for the pool lock (never parks, sleeps or yields) and copies at most 64 KiB; if it
cannot get the lock in time the event is dropped and counted (`events_dropped_no_chunk`)
and the thread backs off for 0.2–2 ms, during which it only takes free chunks lock-free.
Nothing in the library ever wakes another thread on this path. `svkt_switch_latency`
measures it while a bulk lock holder is descheduled for milliseconds under CPU contention
(`--hold-ms`, `--hogs`, `--cpus 4`); it and `svkt_bench` print the slow-path counters:
self-recycles, lock timeouts, backoff drops, coverage ranges applied without the lock,
records lost mid-demotion, the longest closed-list drain and the service thread's current
free-chunk headroom.
Live streaming keeps up with about 7.6–10 M events/s (≈ 190–290 MB/s) over loopback; above
that, losses are reported as `Dropped` and the application is unaffected. Python: ≈ 3 µs per
zone (pure Python).

**Viewer and reader** (`svkt gen --zones 10000000 --streams 3`: 3 processes × 8 threads +
fibers, 10.2 M events, 317 MiB; measured on the desktop PC of the table above only, with MSVC
19.38 and WSL2 Ubuntu 22.04 / g++ 11.4, `svkt info --bench` and `svkt_viewer --selftest`):

| | Windows | Linux (Xvfb, llvmpipe software GL) |
|---|---|---|
| generate the file | 1.9 s | 1.6 s |
| load into the model (`svkt info`) | 1.09 s, 9.4 M events/s, 357 MiB (37 B/zone) | 1.18 s, 8.6 M events/s, 356 MiB |
| LOD query, all 468 rows, 1920 px: full range / 1/10 / 1/100 / 1/1000 | 13.5 / 7.5 / 1.7 / 0.29 ms | 13.5 / 7.3 / 1.4 / 0.27 ms |
| open in the viewer (time-sliced ingest) | 1.33 s, frames p50 8.3 / p95 15.2 / max 22 ms | 1.80 s, p50 10.7 / p95 16.4 / max 50 ms |
| `--selftest --zones 1e7`: 600-frame zoom/pan sweep | p50 1.2 ms, p95 5.1 ms (≈ 540 fps) | p50 3.7 ms, p95 6.9 ms (≈ 240 fps) |
| range statistics over 10 M zones / over 1 % | 160 / 2.0 ms | 119 / 2.2 ms |

Against the design targets (a static zone ≤ 25 ns, a zone with a runtime name and 2 args
≤ 60 ns): both are met on the five AMD CPUs measured (the recording hot path is force-inlined,
which removed the ≈ 10 ns of call overhead MSVC used to add). On the three Intel Xeons measured
the first is missed: 29 ns on Cascade Lake, 32 ns on Emerald Rapids and 43 ns on Sapphire
Rapids, where the timestamp read alone takes 16 ns; the second is missed on the two newer ones
(62 and 82 ns). The viewer stays well above 60 fps with 10 M zones in 3 processes.

## Platform notes

* **Windows firewall**: a producer binds `127.0.0.1:47474` by default, which needs no firewall
  rule. Windows Defender Firewall asks once per executable for a producer told to listen on the
  network (`bind_address`, see Remote access) and for the viewer, which joins the discovery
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
* **Linux viewer packages**: OpenGL + X11 development packages (see Build). GLFW is built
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

## Security

* Each producer runs an in-process TCP server. The stream has no authentication and no
  encryption: whoever can connect reads the whole retained trace, and a loopback peer can ask the
  producer to save a snapshot on its machine (`allow_remote_save`, on by default for loopback).
* By default the server listens on `127.0.0.1` only; listening on the network (`bind_address`)
  is opt-in. Multicast discovery (`discovery_multicast`, opt-out) follows the bind address, so a
  producer with the default bind announces on loopback only.
* For a viewer on another machine, use an SSH tunnel to the loopback port ([Remote
  access](#remote-access)).
* The reader, CLI and viewer parse data from the network and from files and must not crash on
  malformed input. How to report a vulnerability: [SECURITY.md](SECURITY.md).

## SVKT, Tracy and Perfetto

[Tracy](https://github.com/wolfpld/tracy) and [Perfetto](https://perfetto.dev) are mature, widely
used and have far richer tooling than SVKT. Prefer them when you need what they offer:

* Tracy: a frame and sampling profiler with CPU zones, GPU zones (OpenGL, Vulkan, Direct3D, Metal,
  OpenCL, CUDA and more), memory allocations, locks, context switches and frame screenshots, with
  direct support for C, C++, Lua, Python and Fortran and third-party bindings for other languages.
* Perfetto: system-wide tracing on Linux and Android (scheduling, CPU frequency, callstack
  sampling), a C/C++ tracing SDK, SQL analysis of traces with its trace processor, and a browser UI
  that opens many trace formats.

SVKT has no sampling, no GPU zones, no memory or lock profiling and no OS scheduling data. What it
does differently:

* It records always, into one fixed pool of chunks shared by all threads (no per-thread buffers),
  and drops with accounting when the pool is exhausted instead of waiting. A Tracy client, by
  default, keeps its events in memory until a profiler connects (or, in on-demand mode, records
  only while one is connected).
* Older data is demoted through tiers by level: the recent past is kept in full detail, older
  data only from a configured level up (by default `Normal`, then `Important`), all within the
  same fixed memory.
* A viewer or `svkt capture` can connect at any time, gets the retained history first and then
  the live stream; the viewer shows several processes (C++ and pure-Python producers) on one
  timeline, and a process can save what it retains on demand.
* Traces export to Chrome Trace Event JSON, which the Perfetto UI opens.

No claim is made that SVKT is faster than either tool; its own measurements are under
[Performance](#performance).

## How this was built

SVKT was written with heavy use of an AI coding assistant, under the maintainer's direction and
review. How it was checked (details in [docs/HISTORY.md](docs/HISTORY.md) section 1 and
[docs/STATUS.md](docs/STATUS.md)):

* six review rounds; in the last one (58 findings) the fixes were re-reviewed adversarially by
  separate reviewers and fixed again;
* ThreadSanitizer and AddressSanitizer + UndefinedBehaviorSanitizer runs of the client tests and
  the stress harness, stress runs that check the history for silent holes (`tests/stress`), and
  a 30-minute contention soak on Windows (`tests/soak`);
* C++ and Python clients tested against each other: independent test decoders in both languages,
  and integration tests that capture both kinds of producer together;
* CI on three Linux compilers and MSVC that fails on any compiler warning, and on any cppcheck
  finding.

Gaps: TSan, ASan + UBSan and the soak have not been rerun on the current tree (TSan last on
2026-11-23, ASan + UBSan only in round 6), a contention soak on Linux was never run, hosted CI
has not run on the current tree, and the most recent changes were checked mostly on Windows;
[docs/STATUS.md](docs/STATUS.md) ("State" and item 1) lists what is open.

## Licence

MIT, see [LICENSE](LICENSE). Third-party components and their licences are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
