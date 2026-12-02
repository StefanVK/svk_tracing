# SVKT — low-overhead tracing for latency-sensitive applications

SVKT is an instrumentation-based tracing framework for C++ and Python applications that must never
stall while being observed (industrial computer vision, robotics, trading-style pipelines). It
records always-on into a fixed shared memory pool, keeps a detailed short-term and a coarser
long-term history, streams live to a viewer from several processes at once, and saves whatever is
retained on demand.

![The viewer: three processes on one timeline; a selected zone with its tooltip, its arguments and the zones connected to it](docs/images/viewer.png)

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

The Tracy and Perfetto columns summarise their documentation; check there before you choose. SVKT
has not been measured against either tool; its own measurements are in
[docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Quick start

### Viewer and CLI without building

```bash
pip install svkt-viewer        # svkt_viewer and svkt, prebuilt for Windows x64 and Linux x86_64
```

The same binaries are attached to each [GitHub release](https://github.com/StefanVK/svk_tracing/releases)
from 0.1.1 on (`svkt-<version>-windows-x64.zip`, `svkt-<version>-linux-x86_64.tar.gz`: unpack
and run). Requirements (Windows 10/11; Linux with glibc 2.28 or later and an X11 or XWayland
display): [docs/USER_GUIDE.md](docs/USER_GUIDE.md#prebuilt-viewer-and-cli). The C++ library is
built from source with your application, as below.

### Build

Requirements: CMake ≥ 3.21 (4.x for Visual Studio 2026), a C++20 compiler, Python ≥ 3.8.
Third-party code (GoogleTest, Dear ImGui, GLFW) is fetched by CMake at pinned versions;
Monocypher (for the optional key authentication) is in the tree (`third_party/`).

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

### First trace

[examples/minimal.cpp](examples/minimal.cpp), built and run by the tests
(`svkt_example_minimal`):

```cpp
#include <svkt/svkt.hpp>
#include <chrono>
#include <thread>

int main() {
    svkt::init();  // start recording; a viewer on this machine can connect live
    {
        SVKT_ZONE("work");  // a zone: from here to the end of the scope
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    svkt::save("run.svkt");  // then: svkt_viewer --open run.svkt
}
```

Before `init()` (or without it) every macro records nothing and `save()` returns false. When the
process exits, the library stops its own threads: `svkt::shutdown()` is only needed to stop
recording earlier. What is not saved by then is gone.

### Usage

One scheme at a time; the full API is in [docs/USER_GUIDE.md](docs/USER_GUIDE.md#instrument-a-c-application).

**Zone with arguments** (shown in the viewer's Selection panel):

```cpp
SVKT_ZONE("decode").args("frame", frame, "bytes", size);
```

**Thread name** (otherwise the thread's track is labelled with a number):

```cpp
svkt::set_thread_name("camera");
```

**Counter** (a plot track):

```cpp
SVKT_PLOT("queue depth", static_cast<double>(queue.size()));
```

**Instant, message, error** (points on the timeline):

```cpp
SVKT_INSTANT("defect found");
SVKT_MESSAGE(svkt::Level::Normal, "camera reconnected");
SVKT_ERROR("classify failed");
```

**Flow** (an arrow from one zone to another, across threads or processes):

```cpp
const uint64_t id = svkt::new_flow_id();
{
    SVKT_ZONE("acquire").flow_begin(id);   // producer: the arrow starts here
    queue.push({image, id});
}

// on another thread
{
    SVKT_ZONE("process").flow_end(item.id);   // consumer: the arrow ends here
}
```

**Async zone** (a command or request that begins in one place and ends in another, perhaps on
another thread; each gets a bar of its own in the group):

```cpp
struct Request { svkt::AsyncZone trace; /* ... */ };

SVKT_ASYNC_BEGIN(req.trace, "Requests");   // when it arrives
req.trace.end();                          // when it is done, on any thread
```

**Level** (what is kept how long: `Detail` only in the short-term history):

```cpp
SVKT_ZONE("sensor readout", svkt::Level::Detail);
```

Further in the user guide: C++20 coroutines, fibers, warnings, the C API, compile-time stripping,
configuration, and the process metrics the library records without any instrumentation.

### Python

```python
import svkt                      # pip install svkt (PyPI), pip install ./python, or put python/ on sys.path
svkt.init()

with svkt.zone("work"):
    do_work()

svkt.save("run.svkt")
```

Python and C++ processes appear side by side on the same timeline. Everything else (decorators,
asyncio tasks, counters, flows): [python/README.md](python/README.md).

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
[docs/USER_GUIDE.md](docs/USER_GUIDE.md#viewer). A producer can require viewers to authenticate
with a password, a token or an Ed25519 key (off by default;
[docs/USER_GUIDE.md](docs/USER_GUIDE.md#authentication-optional)).

## Performance

A static zone costs 14 to 43 ns depending on the CPU (14–23 ns on five AMD CPUs from Zen 2 to
Zen 5, 29–43 ns on three Intel Xeon generations); one thread records 23 to 69 million zones per
second. With the pool full and background demotion running, the p99.99 latency of a single event
is 0.2–2.8 µs on the machines measured. The viewer loads 10 million zones from 3 processes in
about 1.3 s and draws them at hundreds of frames per second. Tables per machine, how they were
measured, and the slow paths: [docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Documentation

* [CHANGELOG.md](CHANGELOG.md): the releases and their main changes.
* [docs/USER_GUIDE.md](docs/USER_GUIDE.md): build options, embedding, the full instrumentation
  API, viewer, remote access, CLI, what a recording thread can rely on, platforms and platform
  notes, known limitations and roadmap.
* [python/README.md](python/README.md): the Python client.
* [docs/PERFORMANCE.md](docs/PERFORMANCE.md): measurements on eight machines.
* [docs/DESIGN.md](docs/DESIGN.md): architecture, design and rationale of every component.
* [docs/PROTOCOL.md](docs/PROTOCOL.md): the wire and file format (normative).
* [docs/STATUS.md](docs/STATUS.md): current state, open items and open decisions;
  [docs/HISTORY.md](docs/HISTORY.md): review rounds and every change in detail.
* [CONTRIBUTING.md](CONTRIBUTING.md): building, testing and CI for contributors.

## Security

A producer's stream has no encryption, and no authentication unless the application turns it on
(password, token or Ed25519 key; it is not encryption and the producer does not prove its own
identity): without it whoever can connect reads the whole retained trace, and a loopback peer can
ask it to save a snapshot (`allow_remote_save`). By default a producer therefore listens on
`127.0.0.1` only; listening on the network
(`bind_address`) is opt-in, multicast discovery (on by default) follows the bind address, so a
producer with the default bind announces on loopback only, and the way to a
viewer on another machine is an SSH tunnel
([docs/USER_GUIDE.md](docs/USER_GUIDE.md#remote-access)). The reader, CLI and viewer must not
crash on malformed input from the network or from files. Reporting a vulnerability:
[SECURITY.md](SECURITY.md).

## Licence

MIT, see [LICENSE](LICENSE). Third-party components and their licences are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
