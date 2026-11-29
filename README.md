# SVKT — low-overhead tracing for latency-sensitive applications

SVKT is an instrumentation-based tracing framework for C++ and Python applications that must never
stall while being observed (industrial computer vision, robotics, trading-style pipelines). It
records always-on into a fixed shared memory pool, keeps a detailed short-term and a coarser
long-term history, streams live to a viewer from several processes at once, and saves whatever is
retained on demand.

Version 0.1 for Windows and Linux on x86-64: the API, the wire protocol and the file format may
still change before 1.0. SVKT was written with heavy use of an AI coding assistant, under the
maintainer's direction and review; how it was checked is in [docs/HISTORY.md](docs/HISTORY.md)
(section 1), what is still open in [docs/STATUS.md](docs/STATUS.md).

## SVKT, Tracy and Perfetto

[Tracy](https://github.com/wolfpld/tracy) and [Perfetto](https://perfetto.dev) are mature, widely
used and have far richer tooling than SVKT: prefer them when you need what they offer. SVKT does a
few things differently:

| | SVKT | Tracy | Perfetto |
|---|---|---|---|
| Trace memory | one fixed pool shared by all threads (default 88 MiB); when it is exhausted, events are dropped and counted instead of waited for | kept in memory until a profiler connects (on-demand mode: recorded only while one is connected) | buffers of a tracing session, filled as a ring buffer or until full |
| Retention | tiers by level: the recent past in full detail, older data only from `Normal` / `Important` up, in the same memory | everything | everything that fits the buffers |
| Live view | connect at any time: the retained history first, then the live stream | live | the trace is opened after recording |
| Processes on one timeline | any number, C++ and Python side by side, also from other machines (clocks aligned) | one program per capture | system-wide on Linux and Android |
| Save from the traced process | any time, `svkt::save()`, or asked by the viewer | the profiler saves the capture | the tracing service writes the trace |
| Instrumentation | C++20, C API, pure-Python client | C, C++, Lua, Python, Fortran, third-party bindings | C/C++ SDK, Android and Linux system trace points |
| Flow arrows, coroutines | flows across threads and processes; a fiber track per C++20 coroutine, asyncio task or async command | fibers | flows, async tracks |
| Sampling, GPU, memory, locks, scheduling | — | CPU sampling, GPU zones (OpenGL, Vulkan, Direct3D, Metal, OpenCL, CUDA and more), memory allocations, locks, context switches, frame screenshots | callstack sampling, scheduling, CPU frequency (Linux, Android) |
| Analysis | viewer: range statistics, search in names and args, chains of related zones | statistics and comparisons in the profiler | SQL over the trace (trace processor) |
| File formats | `.svkt`, export to Chrome Trace Event JSON (opens in Perfetto) | `.tracy`, Chrome JSON import | protobuf traces; the browser UI opens many trace formats |
| Platforms | Windows, Linux (x86-64) | Windows, Linux, macOS, Android and more | Linux and Android; the SDK also on Windows and macOS |

The Tracy and Perfetto columns summarise their documentation; check there before you choose. No
claim is made that SVKT is faster than either tool: its own measurements are in
[docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Quick start

### Build

Requirements: CMake ≥ 3.21 (4.x for Visual Studio 2026), a C++20 compiler, Python ≥ 3.8.
Third-party code (GoogleTest, Dear ImGui, GLFW) is fetched by CMake at pinned versions.

```bash
# Windows (Visual Studio 2026; for VS 2022: -G "Visual Studio 17 2022")
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release -j 8

# Linux (packages for the viewer: docs/USER_GUIDE.md, "Build")
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

This builds the library, the viewer `svkt_viewer`, the CLI `svkt`, the examples and the tests
(in `build/bin`, with Visual Studio `build/bin/Release`). To use the library in your own CMake
project:

```cmake
include(FetchContent)
FetchContent_Declare(svkt
  GIT_REPOSITORY https://github.com/StefanVK/svk_tracing.git
  GIT_TAG        master)                     # better: a commit hash or a release tag
FetchContent_MakeAvailable(svkt)             # or add_subdirectory(path/to/svk_tracing svkt)
target_link_libraries(app PRIVATE svkt::svkt)
```

### Instrument a C++ application

Condensed from [examples/quickstart.cpp](examples/quickstart.cpp), which is built and run by the
tests (this block itself is not; `// ...` marks left-out lines):

```cpp
#include <svkt/svkt.hpp>

void camera() {
    svkt::set_thread_name("camera");
    for (uint32_t frame = 0; running(); ++frame) {
        SVKT_FRAME("camera0");                                   // frame boundary
        const uint64_t fid = svkt::new_flow_id();
        SVKT_ZONE("acquire").args("frame", frame, "exposure_us", 800.0).flow_begin(fid);  // args; arrow starts here
        {
            SVKT_ZONE("sensor readout", svkt::Level::Detail);    // Detail: kept only in the short-term tier
            // ...
        }
        // ... (hand frame and fid to a worker)
        SVKT_PLOT("queue depth", static_cast<double>(queue_size()));  // counter track
    }
}

void worker(Task t) {
    SVKT_ZONE("process frame").flow_end(t.flow).args("frame", t.frame);  // arrow ends here
    // ...
    if (!t.ok) SVKT_ERROR("classify failed").args("frame", t.frame);    // an error instant, kept long-term
}

int main() {
    svkt::Config cfg;
    cfg.process_name = "inspection";           // listens on 127.0.0.1:47474: this machine only
    if (!svkt::init(cfg)) return 1;
    // ... (run camera and workers)
    svkt::save("run.svkt");                    // everything retained, any time
    svkt::export_chrome_json("run.json");      // Perfetto / chrome://tracing
    svkt::shutdown();
}
```

A static zone costs no lock, no allocation and no system call. Levels, options, warnings,
coroutines, async zones for commands and requests, the C API and the process metrics recorded for
free: [docs/USER_GUIDE.md](docs/USER_GUIDE.md#instrument-a-c-application).

### Python

```python
import sys; sys.path.insert(0, "python")        # or: pip install ./python
import svkt
svkt.init(process_name="inspection")            # TCP 127.0.0.1:47474.., listed by local viewers

with svkt.zone("load_image", path=p) as z:      # kwargs become args
    z.arg("bytes", len(img))

@svkt.traced                                     # sync and async; each asyncio task = fiber track
async def infer(img): ...

svkt.plot("queue_depth", q.qsize())
svkt.save("run.svkt")
```

Python and C++ processes appear side by side on the same timeline. Details:
[python/README.md](python/README.md).

### View, capture, convert

```bash
svkt_viewer                                    # lists running producers; click Connect
svkt_viewer --open run.svkt                    # a saved trace
svkt_viewer --demo                             # synthetic data, no producer needed
svkt_viewer --remote-host user@machine         # producers on another machine, through an SSH tunnel

svkt capture 127.0.0.1:47474 -o session.svkt   # record a live stream to a file (Ctrl+C stops)
svkt info session.svkt                         # streams, tracks, counts
svkt convert session.svkt -o session.json      # Chrome Trace Event JSON
```

Timeline: wheel = zoom, drag = pan, right-drag = select a range (statistics), double-click = zoom
to a zone, Ctrl+F = find. Everything else about the viewer, remote access and the CLI:
[docs/USER_GUIDE.md](docs/USER_GUIDE.md#viewer).

## Performance

A static zone costs 14 to 43 ns depending on the CPU (14–23 ns on five AMD CPUs from Zen 2 to
Zen 5, 29–43 ns on three Intel Xeon generations); one thread records 23 to 69 million zones per
second. With the pool full and background demotion running, the p99.99 latency of a single event
is 0.2–2.8 µs on the machines measured. The viewer loads 10 million zones from 3 processes in
about 1.3 s and draws them at hundreds of frames per second. Tables per machine, how they were
measured, and the slow paths: [docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Documentation

* [docs/USER_GUIDE.md](docs/USER_GUIDE.md): build options, embedding, the full instrumentation
  API, viewer, remote access, CLI, what a recording thread can rely on, platforms and platform
  notes, known limitations and roadmap.
* [python/README.md](python/README.md): the Python client.
* [docs/PERFORMANCE.md](docs/PERFORMANCE.md): measurements on eight machines.
* [docs/DESIGN.md](docs/DESIGN.md): architecture, design and rationale of every component.
* [docs/PROTOCOL.md](docs/PROTOCOL.md): the wire and file format (normative).
* [docs/STATUS.md](docs/STATUS.md): current state, open items and open decisions;
  [docs/HISTORY.md](docs/HISTORY.md): review rounds and change log.
* [CONTRIBUTING.md](CONTRIBUTING.md): building, testing and CI for contributors.

## Security

A producer's stream has no authentication and no encryption: whoever can connect reads the whole
retained trace, and a loopback peer can ask it to save a snapshot (`allow_remote_save`). By
default a producer therefore listens on `127.0.0.1` only; listening on the network
(`bind_address`) and multicast discovery (`discovery_multicast`) are opt-in, and the way to a
viewer on another machine is an SSH tunnel
([docs/USER_GUIDE.md](docs/USER_GUIDE.md#remote-access)). The reader, CLI and viewer must not
crash on malformed input from the network or from files. Reporting a vulnerability:
[SECURITY.md](SECURITY.md).

## Licence

MIT, see [LICENSE](LICENSE). Third-party components and their licences are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
