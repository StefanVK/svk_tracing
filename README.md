# SVKT — low-overhead tracing for latency-sensitive applications

SVKT is an instrumentation-based tracing framework in the spirit of Tracy and Perfetto,
built for applications that must never stall while being observed (industrial computer
vision, robotics, trading-style pipelines). It records always-on into a fixed shared
memory pool, keeps a detailed short-term and a coarser long-term history, streams live to
a GUI from several processes at once, and saves whatever is retained on demand.

* **Never stalls the application.** Recording is a lock-free append into a pre-faulted
  chunk; no heap allocation, no syscalls, no I/O on the hot path. A static zone costs
  21–24 ns (Linux, g++) / 22–23 ns (Windows, MSVC); 0 of 20 M events took longer than 1 ms
  even with the pool full and a concurrent 88 MiB save running. If trace memory cannot be
  obtained within ~50-100 µs (a bulk user descheduled while holding the pool lock) the
  event is dropped and accounted, never waited for.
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
  processes load in ~1.3 s and render at hundreds of fps (level of detail work is
  bounded by pixels, not events).
* **Interop.** C++ library, C API, pure-Python client (stdlib only), one documented wire
  protocol, `.svkt` files, Chrome Trace Event JSON for Perfetto / `chrome://tracing`.
* Windows and Linux.

Documentation: [docs/DESIGN.md](docs/DESIGN.md) (components) ·
[docs/PROTOCOL.md](docs/PROTOCOL.md) (normative wire/file format) ·
[python/README.md](python/README.md) (Python client) ·
[docs/STATUS.md](docs/STATUS.md) (project status, open items and decisions) ·
[docs/HISTORY.md](docs/HISTORY.md) (change log, review rounds, measurement history).

---

## Quick start

### Build

Requirements: CMake ≥ 3.21, a C++20 compiler (MSVC 2022 or 2026, g++ ≥ 11, clang ≥ 15), Python ≥ 3.8
for the integration tests. Third-party code (doctest, Dear ImGui, GLFW) is fetched by CMake
at pinned versions.

```bash
# Windows (Visual Studio 2026; needs CMake 4.x. For VS 2022: -G "Visual Studio 17 2022")
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release -j 8
ctest --test-dir build -C Release --output-on-failure

# Linux
sudo apt install build-essential cmake ninja-build git python3 pkg-config \
     libgl-dev libgl1-mesa-dev libglu1-mesa-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
     xvfb xauth libgl1-mesa-dri       # the last three only for headless viewer tests
                                      # (the list of docker/Dockerfile and the hosted CI)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Binaries land in `build/bin` (`build/bin/Release` with Visual Studio): `svkt_viewer`, `svkt`
(CLI), `svkt_example_*`, `svkt_bench`. Options: `SVKT_BUILD_{VIEWER,TOOLS,TESTS,EXAMPLES,BENCH}`
(the tests fetch doctest, the viewer Dear ImGui and GLFW from GitHub at configure time);
`SVKT_BUILD_SOAK` and `SVKT_BUILD_STRESS` (OFF by default) add the opt-in soak and stress harnesses;
`-DSVKT_ONLY="src/client;tests/client"` builds only the listed component directories (faster
for a single component).

Link your application against the static library target `svkt::svkt`:

```cmake
add_subdirectory(svk_tracing)        # path to this checkout
target_link_libraries(app PRIVATE svkt::svkt)
```

Embedded like this, only the libraries (`svkt::svkt`, `svkt::reader`) are built: the
`SVKT_BUILD_*` options default to OFF unless SVKT is the top-level project, so nothing is
downloaded and your build type is left alone. To also build e.g. the CLI or the viewer
inside your tree, `set(SVKT_BUILD_TOOLS ON)` / `set(SVKT_BUILD_VIEWER ON)` before
`add_subdirectory` (or pass `-DSVKT_BUILD_TOOLS=ON`).

A Linux container that builds everything and runs all tests (C++, integration, Python,
viewer self-test under Xvfb): `docker build -t svkt-linux -f docker/Dockerfile .` then
`docker run --rm svkt-linux` (script: [docker/ci.sh](docker/ci.sh); Ubuntu 24.04 with g++ 13,
about 5 minutes). The same run with g++ 14 or clang 18:
`docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux`,
`docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux`.

GitHub Actions ([.github/workflows/ci.yml](.github/workflows/ci.yml)) builds the full tree on
Linux (g++ 13, g++ 14 and clang 18, Ninja) and Windows (MSVC) for every push to `master` and
every pull request, fails on compiler warnings, and runs ctest without the `integration` label plus the
Python tests.

### Instrument a C++ application

From [examples/quickstart.cpp](examples/quickstart.cpp) (built and smoke-tested):

```cpp
#include <svkt/svkt.hpp>

int main() {
    svkt::Config cfg;
    cfg.process_name = "inspection";
    cfg.tiers = {                                   // one shared pool: 32 + 16 + 8 MiB
        {32ull << 20, svkt::Level::Detail},         // tier 0: most recent data, every level
        {16ull << 20, svkt::Level::Normal},         // tier 1: older data, Normal and above
        {8ull << 20, svkt::Level::Important}};      // tier 2: oldest data, Important and above
    // cfg.bind_address = "0.0.0.0";                // default 127.0.0.1:47474 (+15 probing): this machine only
    svkt::init(cfg);
    ...
}

void camera() {
    svkt::set_thread_name("camera");
    for (uint32_t frame = 0;; ++frame) {
        SVKT_FRAME("camera0");                               // frame boundary on a frame set
        SVKT_ZONE_NAMED(z, "acquire");                       // zone bound to a variable, for args known later
        const uint64_t fid = svkt::new_flow_id();
        z.arg("frame", frame).arg("exposure_us", 800.0).flow_begin(fid);   // args + arrow start
        {
            SVKT_ZONE("sensor readout", svkt::Level::Detail);  // option: kept only in tier 0
            readout();
        }
        queue.push({frame, fid});                            // the flow id travels with the work
        SVKT_PLOT("queue depth", double(queue.size()));      // counter track
    }
}

void worker(int index) {
    for (Task t; queue.pop(t);) {
        SVKT_ZONE("process frame").flow_end(t.flow).args("frame", t.frame, "worker", index);  // chained calls; arrow end: any thread / process
        { SVKT_ZONE("detect"); detect(t); }                  // static zone: 21-24 ns
        { SVKT_ZONE("classify").name(model_name); classify(t); }   // runtime name (the literal is its fallback)
        if (t.frame % 50 == 0) SVKT_MESSAGEF(svkt::Level::Important, "frame %u: checkpoint", t.frame);
        SVKT_INSTANT("defect found").args("frame", t.frame, "score", 0.93);
        if (!t.ok) SVKT_ERROR("classify failed").args("frame", t.frame);  // an error, kept long-term
    }
}

// Work that suspends and resumes on different threads gets its own fiber track:
svkt::Fiber conn("connection 1");
SVKT_FIBER_ZONE(conn, "request step");                       // recorded on conn's track

svkt::save("run.svkt");                                      // everything retained, any time
svkt::export_chrome_json("run.json");                        // Perfetto / chrome://tracing
```

* **Levels** (`Detail < Normal < Important < Critical`) drive tier retention, the runtime
  filter `svkt::set_min_level()`, the per-connection stream filter, and compile-time
  stripping (`-DSVKT_MIN_COMPILE_LEVEL=2` removes Detail and Normal macros entirely;
  `-DSVKT_ENABLED=0` removes all `SVKT_*` macros and the `svkt::coro::TracedPromise`
  instrumentation, which also compiles out with `SVKT_MIN_COMPILE_LEVEL` > 1; explicit API
  objects such as `svkt::Fiber`, `svkt::FiberScope`, `svkt::AsyncZone` and the functions stay
  functional).
* **Options and chained calls**: a zone, instant or message macro takes constant options after
  its name, in any order (`svkt::Level::X`, `svkt::Color{0xRRGGBB}`, for instants and messages
  `svkt::Severity::X`; combine with `|`), and zones, instants and `SVKT_ASYNC_BEGIN` take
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
  per source line.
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
  `SVKT_FLOW_BEGIN(id, "post")` does the same for flows drawn by hand). With one promise type for many coroutine functions
  (`Task<T>`), `svkt_set_site(std::source_location)` names each coroutine after its
  function (a lambda as `fn::<lambda:LINE>` with g++ and clang). See [include/svkt/coro.hpp](include/svkt/coro.hpp) and
  [examples/coroutines.cpp](examples/coroutines.cpp).
* **Across processes**: pass the flow id in your own IPC message; `flow_begin` in one
  process and `flow_step`/`flow_end` in another become one arrow chain
  ([examples/multi_process.cpp](examples/multi_process.cpp)).
* **Whole chains in the viewer**: the Selection panel counts a zone's *preceding* and *following*
  zones (as in Chrome's trace viewer: ancestors and incoming arrows, descendants and outgoing
  arrows, transitively, also through coroutine fibers) and highlights them on click.
  [examples/async_pipeline.cpp](examples/async_pipeline.cpp) shows post / callback chains with a
  fan-out, a join and a coroutine hop.
* **C API** for C code linked against the static library: [include/svkt/svkt_c.h](include/svkt/svkt_c.h)
  (bindings for other languages need a shared library you build yourself; see the header).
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
struct Command { std::string name; uint64_t id; svkt::AsyncZone trace; /* ... */ };

// when the command arrives: a bar in the group "Commands", named after the command
SVKT_ASYNC_BEGIN(cmd.trace, "Commands").name(cmd.name).arg("id", cmd.id);

// optional, while a thread works on it: that thread's zones go onto the command's row
if (svkt::Fiber* f = cmd.trace.fiber()) { svkt::FiberScope s(*f); execute(cmd); }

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
`~/.config/svkt/viewer.ini`; `--no-settings` starts from the defaults without touching it. A memory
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
  machine, ended with the connection; and, per host in the viewer's list, one login that prints
  that machine's registry directory every 2 s (a shell loop with `od` on Linux, PowerShell on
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
  machines matter, name the faster client: `SVKT_SSH_COMMAND="C:\Program Files\Git\usr\bin\ssh.exe"`.

The same by hand, for any other consumer: `ssh -N -L 47474:127.0.0.1:47474 user@machine`, then
connect to `127.0.0.1:47474` (left number: any free local port; right: the producer's port there).

Without SSH, on a network where everybody may read the trace: `cfg.bind_address = "0.0.0.0"` (or
one interface's address; Python `bind_address=`) makes the port reachable from that network, and
`cfg.discovery_multicast = true` (Python `discovery_multicast=True`) announces the process
(host, process name, pid, port) there every second, so that viewers on the network list it.

### Capture, inspect, convert (CLI)

```bash
svkt discover                                         # list producers
svkt capture 127.0.0.1:47474 127.0.0.1:47475 -o session.svkt [--seconds 30]   # Ctrl+C stops
svkt info session.svkt [--tracks] [--bench] [--budget-mb M]   # streams, tracks, counts, alignment, wall-clock span
svkt info session.svkt --severity warning [--limit N] # list warnings and errors (--severity error: errors only)
svkt convert session.svkt -o session.json             # Chrome Trace Event JSON
svkt convert a.svkt -o merged.svkt                    # re-save (several inputs -> use the viewer)
svkt gen -o big.svkt --zones 10000000 --streams 3     # synthetic data for viewer testing
```

`capture` buffers received data in a queue of 256 MiB by default (`--queue-mb M`). `discover`
also takes `--no-multicast` (local registry only, for hosts where multicast is blocked),
`--registry-dir DIR` and `--ssh user@machine` (the producers of another machine; `capture` takes
`ssh://` addresses: see Remote access). `gen` further accepts `--threads`, `--fibers`, `--seed`, `--same-domain`
and `--quiet`; `svkt` without arguments prints the full usage.

Chrome JSON (from the CLI, `svkt::export_chrome_json`, `svkt.export_chrome_json`, or the
viewer's *File → Export Chrome JSON*) opens in [ui.perfetto.dev](https://ui.perfetto.dev)
and `chrome://tracing`; flows become `s`/`t`/`f` arrows, fibers separate threads, open
zones `B` events (mapping: PROTOCOL §9).

---

## Architecture

```
 application threads ──► shared chunk pool (tier 0 → demotion → tier 1 → tier 2)
        │ lock-free append into the thread's current chunk         ▲  service thread:
        ▼                                                          │  demotion, clock log
   svkt-server thread ── TCP (up to 4 consumers) ──► svkt_viewer / svkt capture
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

`ctest` runs 26 tests on Windows, 25 on Linux (≈ 2 min): library unit/API/tier/no-allocation/server/coroutine/C-API
tests, a plugin-DLL unload/process-exit test (Windows), reader tests (incl. fuzzing and brute-force LOD checks), viewer unit tests and a GL
self-test, example smoke tests, and the end-to-end integration scenarios in
[tests/integration](tests/integration):

| scenario | what it checks |
|---|---|
| `cpp_capture` | C++ example → `svkt capture` → `svkt info` / `convert` → JSON validated |
| `mixed_capture` | Python + C++ producers in one capture: both streams, same clock domain, overlapping |
| `saves` | `svkt::save()`, Python `save()`/JSON, SaveRequest (native + JSON) via the reader's `Connection` |
| `multi_process` | 4 processes captured together: every cross-process flow chain complete and causally ordered |
| `viewer` | `svkt_viewer --open <capture> --screenshot` (Xvfb on headless Linux) |

Long-running soak and sanitizer stress harnesses are opt-in: [tests/soak](tests/soak/README.md),
[tests/stress](tests/stress/README.md) (`-DSVKT_BUILD_SOAK=ON` / `-DSVKT_BUILD_STRESS=ON`).

The Python client has its own suite: `cd python && python -m unittest discover -s tests`.

## Performance

Measured on one machine (12 hardware threads, invariant TSC 3.6 GHz), Release builds;
instrumentation cost and latency on 2026-11-24 with Windows 11 / MSVC 19.52 and Linux = Ubuntu
24.04 / g++ 13.3 in Docker (inside the WSL2 VM) (`svkt_bench`); the viewer and reader table with
MSVC 19.38 and WSL2 Ubuntu 22.04 / g++ 11.4 (`svkt info --bench`, `svkt_viewer --selftest`).

**Instrumentation cost** (single thread, per operation, incl. two timestamp reads per zone;
median of three `svkt_bench --quick` runs, which spread by about ±1 ns; WSL2 with g++ 11.4 is
within ±2 ns of the Linux column):

| | Windows | Linux |
|---|---:|---:|
| `now_ticks()` (rdtsc) | 9.5 ns | 9.4 ns |
| static zone `SVKT_ZONE` | 22.3 ns | 21.3 ns |
| zone + 2 numeric args, `SVKT_ZONE("x").args(...)` | 27.1 ns | 25.5 ns |
| zone + 1 `std::string` arg | 28.7 ns | 32.9 ns |
| runtime-named zone + 2 args, `.name(s).args(...)` | 35.0 ns | 34.0 ns |
| `SVKT_ZONE_NAMED` + 2 args added later | 35.5 ns | 29.3 ns |
| instant / plot | 13.1 / 14.7 ns | 11.6 / 12.3 ns |
| zone filtered out by level | 2.3 ns | 2.2 ns |
| throughput, 1 / 2 / 4 / 8 threads (M zones/s) | 44 / 79 / 157 / 223 | 47 / 87 / 159 / 240 |

Before the macros became chainable (2026-11-22) the "+ 2 args" rows cost 47.6 / 58.8 ns (named
zone) and 53.3 / 45.4 ns (runtime-named zone).

**Latency under load** (4 writer threads × 1 M static zones each, `svkt_bench --quick`, pool full
so demotion runs continuously; per-event p50 / p99 / p99.9 / p99.99 / max, median of three runs):

| | Windows | Linux |
|---|---|---|
| with background demotion | 29 / 49 / 189 / 399 ns / 141 µs | 30 / 50 / 220 / 520 ns / 118 µs |
| + concurrent 88 MiB `save()` loop | 29 / 49 / 189 / 1289 ns / 148 µs | 30 / 60 / 330 / 2090 ns / 158 µs |
| events slower than 1 ms | 0 | 0 |

The rare >100 µs outliers (4–5 of 4 M per run) coincide with OS preemption.

**Chunk switch** (once per ~1000 small events, the only slow path of a recording thread):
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
fibers, 10.2 M events, 317 MiB):

| | Windows | Linux (Xvfb, llvmpipe software GL) |
|---|---|---|
| generate the file | 1.9 s | 1.6 s |
| load into the model (`svkt info`) | 1.09 s, 9.4 M events/s, 357 MiB (37 B/zone) | 1.18 s, 8.6 M events/s, 356 MiB |
| LOD query, all 468 rows, 1920 px: full range / 1/10 / 1/100 / 1/1000 | 13.5 / 7.5 / 1.7 / 0.29 ms | 13.5 / 7.3 / 1.4 / 0.27 ms |
| open in the viewer (time-sliced ingest) | 1.33 s, frames p50 8.3 / p95 15.2 / max 22 ms | 1.80 s, p50 10.7 / p95 16.4 / max 50 ms |
| `--selftest --zones 1e7`: 600-frame zoom/pan sweep | p50 1.2 ms, p95 5.1 ms (≈ 540 fps) | p50 3.7 ms, p95 6.9 ms (≈ 240 fps) |
| range statistics over 10 M zones / over 1 % | 160 / 2.0 ms | 119 / 2.2 ms |

Against the design targets: static zones meet ≤ 25 ns with both compilers (the two
`rdtsc` cost ≈ 19 ns of it; the recording hot path is force-inlined, which removed the
≈ 10 ns of call overhead MSVC used to add). Zones with runtime name + 2 args meet
≤ 60 ns on both; the viewer stays well above 60 fps with 10 M zones in 3 processes.

## Platform notes

* **Windows firewall**: a producer binds `127.0.0.1:47474` by default, which needs no firewall
  rule. Windows Defender Firewall asks once per executable for a producer told to listen on the
  network (`bind_address`, see Remote access) and for the viewer, which joins the discovery
  multicast group on `0.0.0.0:47473`; `svkt_viewer --no-multicast` avoids that (the local registry
  file still finds local producers). Tests and automated modes only bind 127.0.0.1.
* **Containers**: a published port (`docker run -p`) reaches the container's network interface,
  not its loopback, so a producer in a container needs `bind_address = "0.0.0.0"`; publish it as
  `-p 127.0.0.1:47474:47474` to keep it local to the host. Discovery does not see it (its registry
  file is inside the container): connect by port, also over ssh (`ssh://user@host:47474`). A
  producer in WSL2 needs nothing: its
  `127.0.0.1` port is reachable from Windows at `127.0.0.1:<port>` (WSL's localhost forwarding);
  it is not in the Windows registry, so connect by address.
* **Linux viewer packages**: OpenGL + X11 development packages (see Build). GLFW is built
  for X11 only (works under XWayland). Headless: `xvfb-run -a svkt_viewer --selftest`.
* **Discovery** is IPv4 only. The local registry lives in `%TEMP%\svkt-registry` (Windows)
  and literally `/tmp/svkt-registry` (Linux, regardless of `TMPDIR`). `%TEMP%` is per user: a
  Windows producer running under another account (a service) is not listed by your viewer; connect
  to `127.0.0.1:<port>`, or set `discovery_multicast` on the producer (with the default loopback
  bind it announces on loopback only).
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
  and on Windows the tracer's memory (pool, tables, server) is freed.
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

## Limitations and roadmap

* A producer serves `max_consumers` consumers at once (default 4, up to 64; one more gets
  *Busy*), e.g. two viewers and `svkt capture` on the same process.
* History on connect copies all retained data (up to the pool size) on the producer's
  server thread before sending it, once per connecting consumer (consumers that connect at
  the same moment hold their copies at the same time); saves also copy it to the heap first.
* `svkt info` / `convert` load the whole file into memory (~37 bytes per zone).
* The viewer's file dialog is a built-in ImGui browser; saving a big session blocks the UI
  for a few seconds; process groups are reordered from a context menu (no drag and drop);
  HiDPI scaling is untested on real HiDPI monitors.
* Python: FiberSlices only for `@svkt.traced` coroutines; tier budgets are in records, not bytes.
* Text limits: names, arg keys/values and Python message text are cut to 4096 UTF-8 bytes,
  C++ message text (`SVKT_MESSAGE`/`SVKT_MESSAGEF`) to 1 KiB, on a code point boundary
  and flagged `TRUNCATED`.
* Roadmap: IPv6 discovery, incremental (streamed) history on connect, a native file dialog, a
  shared C library (only a static one is built so far) as the base for other client languages.
