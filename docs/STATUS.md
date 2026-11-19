# SVKT status after review round 5

Written at the end of round 5 (round 5 was cut short; committed
as 487615b). Toolchain update 2026-11-15: see section 8. Related zones (viewer feature,
branch `related-flows`, 2026-11-16): section 9. Fiber groups in the viewer (2026-11-16):
section 10. Arrange tracks by flow (2026-11-17): section 11. Wall-clock date and time (2026-11-17):
section 12. Track filter by name (2026-11-17): section 13. Hide idle tracks (2026-11-17): section 14.
Focus on arranged tracks (2026-11-17): section 15. Read this first in a new session.

## 1. What exists

* `src/client` (`svkt`): C++20 instrumentation library: shared chunk pool with 3 tiers
  (demotion by level), lock-free chunk handoff, streaming server (TCP, loopback by default),
  snapshots/saves (`.svkt`, Chrome JSON), fibers/coroutines (`svkt/coro.hpp`), C API.
* `src/reader` (`svkt_reader`), `tools/cli` (`svkt` CLI), `viewer` (Dear ImGui timeline).
* `python/svkt`: pure-Python client with the same wire protocol.
* Contract: `docs/DESIGN.md` (design and rationale), `docs/PROTOCOL.md` (normative wire
  format), `README.md` (usage and measured performance).
* Platforms: Windows 11 (MSVC 2026 19.52 with CMake 4.5 as the primary build, MSVC 2022
  19.38 earlier; /W4 /permissive-, warning-clean) and Linux via WSL2 Ubuntu 22.04 (g++-11
  and g++-12, -Wall -Wextra -Wpedantic, warning-clean), plus the Docker image (Ubuntu 24.04,
  g++ 13.3, CMake 3.28, Python 3.12; `docker/ci.sh` passes in a real container since
  2026-11-15, section 8). macOS and native Linux hardware untested.
* Harnesses kept in the repo, opt-in and out of CI: `tests/soak/` (CV-application soak
  with ground truth, driver and validators) and `tests/stress/` (concurrency stress for
  sanitizers, hot-path and throughput harnesses). Latency: `bench/switch_latency.cpp`
  (`svkt_switch_latency`) and `bench/bench.cpp` (`svkt_bench`).

## 2. Review history

| round | commit | scope / notable criticals |
|---|---|---|
| 0 | d160cc9 | v1 implementation (client, reader + CLI, viewer, Python, integration tests) |
| 1 | f4eadd2 | 45 confirmed defects fixed. Criticals: unbounded per-connection output buffer; Python self-drain stalling app threads 10-110 ms |
| 2 | f7319c1 | 32 findings: sanitizer, fuzzing, concurrency audit, new-user review |
| 3 | c440e48 | 43 findings: latency, Windows-native, viewer robustness. Criticals: `PoolMutex::lock()` parking = ms stalls on app threads; FLS index never freed (crash on DLL unload) |
| 4 | 821682b | lock policy (R1 bulk users never park), DLL-teardown use-after-free, hot path, soak findings |
| 5 | 487615b | see below |

Round 5 (cut short; planned adversarial verification and a 20-minute re-soak NOT done):

* Client latency: lock-free chunk handoff (ABA-tagged Treiber free stack + closed list),
  bounded self-recycle (R2: 50 us spin, accounted drop + 0.2-2 ms backoff, single try inside
  the backoff), polled service thread with lateness-aware period and dynamic headroom,
  snapshot without waiting (pending-recycle registry). Switch p50 0.1-0.6 us. Fixed in
  closing: R5-HP-1 (backoff dropped events after the lock was already free; mean drop at 8
  writers 0.048% -> 0.0005% WSL), R5-HP-2 (service period ignored lateness: sustained
  self-recycles 1500-2650 -> 0), R5-DIFF-CORE-1 (g++-11 SLP vectorizer regression),
  R5-DIFF-CORE-2 (snapshot waited 20 ms for in-flight recycles), R5-DIFF-CORE-3 (snapshot
  allocator header).
* Fiber metadata: FiberEnd record (names, parents and ends travel with the data), dense
  next-fit fiber table, tri-state reads, slot rule for TrackEnd. 15 criticals/majors from
  the design critique fixed (unbounded create scan, track-id overflow, lost level bit, ...).
* Consumer: TrackEnd t=0 = ended at unknown time (reader, save, viewer tooltip); ingest
  epochs for flow de-duplication; `data_generation` bump at source end; budget parsing
  hardening (CLI, viewer).
* Python: async-exception-safe tracer locks (`run`/`try_run` + repair), O(1) ended-track
  scan hold (< 0.3 ms vs 12-32 ms before).

## 3. Test and sanitizer status (end of round 5)

See section 7 (final verification log) for the numbers of the last run.

## 4. Open items

1. **Round-5 verification not done**: the adversarial concurrency review and a contention
   re-soak (`tests/soak`, 4 constrained CPUs + hogs, 20+ min) of the new chunk switch and
   fiber-metadata code. Two 16-minute `svkt_stress` runs (TSan and ASan, 12 writers + 3 mixed +
   4 fiber workers, 100-chunk pool) finished after the round stopped: **0 ThreadSanitizer
   warnings, 0 ASan/UBSan reports in the library** (the only LSan report is the harness' own
   vector in `pure_writer`, stress.cpp:188). Both runs hit the silent-hole check of open item
   10 (TSan run: 1 hole; ASan run: ~13.6k). Logs: `build/r5-verify-concurrency/tsan-long.log`,
   `asan-long.log`.
2. **Fixed 2026-11-17 (bug in the example, not in the library):** `svkt_example_coroutines_flows`
   was flaky under CPU load ("waker flows dangling on 'legacy conn' fibers"). The legacy
   connection steps in `examples/coroutines.cpp` scheduled the next step while still inside
   their `FiberScope`. A preemption between the post and the end of the scope (longer than the
   250-400 us step delay) let another pool thread start the next step while the first thread
   still owned the fiber: `fiber_enter` correctly refused (`Context::owner` held), the step
   recorded on the thread track, and its `note_wake()` replaced the pending flow id, so the
   earlier arrow never ended. Now every step notes the wake-up inside the scope, leaves the
   fiber, then posts. Verified: a 1 ms sleep after the post reproduced the failure on Windows
   and no longer does; WSL (g++-11, 12 CPUs + 24 busy-loop hogs) HEAD example 10 of 10 failed
   (1-11 dangling), fixed example 0 of 10. The rule is documented in `svkt/coro.hpp` and
   DESIGN 1.8. The test is back in the Linux job of `.github/workflows/ci.yml` (not yet
   confirmed on the hosted runner). Left as is: `tests/soak/fm_soak.cpp` and
   `tests/soak/soak_app.cpp` have the same post-inside-the-scope pattern in their
   `LegacyConnection` (their step delays are 1-3 ms, so it takes a longer preemption; their
   validators do not check waker flows).
3. R5-HP-2 residual: **burst-after-idle** self-recycles above ~11 chunks/ms (~350 MB/s) at
   the defaults, because writers never wake the polled service. Options: shorter idle poll
   period, larger headroom cap than pool/16, or a writer wake-up (syscall on the switch
   path). Needs your decision (section 5).
4. R2 residual: single tries in the backoff window do not register as waiters, so a bulk
   user making a long run of short holds can win most of them (a time-bounded "app in
   backoff" hint for `lock_bulk` is proposed, unimplemented).
5. Follow-ups from the design (DESIGN 1.3): `attach_slow` should use `try_lock_until` with
   backoff instead of `lock()`; `set_thread_name` should defer under `try_lock`;
   `on_thread_exit`'s 200000x yield loop should become `try_lock_until(1 ms)` + a lock-free
   list of exited slots. (App threads can still park in these rare paths.)
6. `BlockSeries` (instants/messages/frames/counters) still tolerance-dedupes across ingests
   of one session (flows were fixed with epochs). Fix: epoch in the item padding.
7. Producer may lose a FiberEnd (no slot / no chunk: `fiber_meta_lost`; under pool overload
   also mid-demotion or with a younger tier's dropped chunk, see DESIGN 1.8 residual 5), cross-thread
   fiber destruction has a small skew residual (0% idle, ~1.3% under heavy WSL contention);
   a static `Fiber` destroyed at DLL detach may take `PoolMutex::lock()` (hazard if a killed
   thread holds it).
8. One tracer per DLL/process image (separate copies of the library in two DLLs are not
   supported); Windows concurrent-save tail latency (a save while the app runs shows in the
   p99.9 of the writer threads on the same cores).
9. Docker image/CI script: passes in a real container since 2026-11-15 (section 8). macOS
   untested; no native-Linux hardware numbers (every Linux number so far is from the WSL2 VM).
10. **Triage the stress harness failures** (section 7): either the harness' accounting is
    too strict for records aged out of the last tier / skipped by a failed snapshot copy
    ("snapshot missed N aged M" in the FAIL lines), or `TierCoverage` over-claims under
    extreme overload (a gap of thousands of seqs inside a claimed tier-0 range, e.g.
    `writer 10000d seq 4303 ... neighbours 4302 and 8367`). Repro: `svkt_stress --seconds=10
    --hook` (tests/stress). **Not a round-5 regression:** the round-5 verifier ran the same
    harness against the round-4 library (821682b) and it shows the same failures (40-s runs:
    71-551 holes at HEAD vs 72-764 with the round-5 tree; logs `*-head.log` vs `*-rel.log` in
    `build/r5-verify-concurrency/`). With a realistic pool (772 chunks) one run was clean and
    one had 57 holes. The ctest `test_tiers` no-silent-holes test passes because it uses a
    gentler setup. Also `fiber_orphans` 4-5 per run in the cross-thread fiber test (the
    documented skew residual).
11. Python client has no chunk pool, so no counterpart to `events_dropped_no_chunk`
    semantics; documented in python/README.md.
12. **Unexplained latency observations with g++ 13 (Docker image), 2026-11-15** (details in
    section 8). Not reproduced reliably; not investigated further:
    * The R2 test case in `svkt_client_pool_tests` ("chunk switch never waits for a
      descheduled pool-lock holder") failed once in 3 full container ctest runs: one emit of
      8.76 ms wall time against the 5 ms gate. 30 isolated reruns in the container passed
      (max emit 54-413 us). The gate measures wall time, so preemption counts.
    * `svkt_switch_latency --seconds 20 --hold-ms 50 --hogs 4 --cpus 4 --oncpu`: in the
      container the worst > 1 ms event had 2.3-8.1 ms *on-CPU* in 4 of 5 runs; on WSL
      (g++-11, same commit, same VM, run back to back) 28 us, 59 us and 1.35 ms in 3 runs.
      Inside a Hyper-V VM on-CPU time can include host preemption (steal time reads 0), so
      this needs native Linux or a profiler to settle.
    * Both environments now show 54-99 events > 1 ms per 20 s run, against <= 2 in the
      round-5 baseline (tests/stress/README.md): the host was noisier than at baseline time,
      and the on-CPU numbers above are the part that does not fit that explanation.
    * `svkt_bench --quick` named zone + 2 args 47.7 ns with g++ 13.3 (one run) against
      34-37 ns with g++-11/12. Same range as the g++-11 SLP-vectorizer regression
      (R5-DIFF-CORE-1), whose workaround (`-fno-tree-slp-vectorize`) only applies to GCC < 12:
      check whether g++ 13 needs it too.

## 5. Open decisions for the user

Please confirm or change them.

1. **Overload behaviour: drop vs wait.** A producer that cannot get trace memory within
   ~50-100 us drops the event (accounted: seq gap, `events_dropped_no_chunk`, `Dropped`
   ranges) and backs off 0.2-2 ms, instead of ever waiting for another thread. Reduces
   worst-case app latency from tens of ms to tens of us at the cost of ~16% drops during a
   200 ms-long lock-holder stall in the harness (0.0005-0.01% at saturation). If you prefer
   "never lose, sometimes stall", the spin budget and the backoff are the knobs.
2. **Defaults for pool/tier sizes**: tiers 64/16/8 MiB (and the reserve of 16 chunks plus
   a dynamic headroom capped at pool/16 taken from tier 0). Too small for a 4-camera
   high-rate system? The headroom cap drives the burst-after-idle behaviour (open item 3).
3. **Fiber-metadata retention design**: names/parents/ends are stored in trace memory as a
   FiberEnd record per fiber that recorded anything, instead of the earlier "table only"
   design. Memory cost: 64 B per fiber per tier with data; ~2-3% / 7% / 11-16% of tiers
   0/1/2 at 3100 fibers/s, 5.5% / 20% of tiers 0/1 for tiny coroutines (~24% of the fiber
   data). Per-fiber cost +6 ns without records, +35-50 ns with. `max_fibers` (default 4096)
   now bounds only alive fibers. Accept, or make FiberEnd optional / sampled?
4. **Service thread is polled, never woken** (1-16 ms adaptive, 62 idle passes/s): saves a
   syscall on the app path but costs ~0.6% of a core idle and the burst limitation above.
5. **API shape**: macros (`SVKT_ZONE...`), `svkt::Fiber` / `FiberScope` / `coro::TracedPromise`,
   levels (Normal/Important/...), `Config` fields, C API. No change was made in round 5;
   decide after you try it in your application.
6. **Coroutine-name retention**: fibers keep names only if a record (or the table) still
   holds them; a fiber whose only data aged out of all tiers disappears (by design).
7. **Python parity**: the Python client is a reference/secondary implementation; do you
   need production-grade performance there?
8. **GCC < 12 workaround**: `core.cpp` is compiled with `-fno-tree-slp-vectorize` (per-file
   flag) to avoid a 10 ns regression; acceptable?
9. **Network exposure**: `Config::bind_address` defaults to `0.0.0.0` (all interfaces),
   the stream is unauthenticated, and multicast discovery is on by default
   (`enable_discovery = true`). `SaveRequest` is accepted from loopback peers
   (`allow_remote_save`), not from the network. For a production machine you probably
   want `bind_address = "127.0.0.1"` or an explicit interface by default: confirm.

## 6. How to run things

* Default build and tests: see README (`cmake -S . -B build/x`, `ctest --test-dir build/x -C Release`).
  Windows: `-G "Visual Studio 18 2026" -A x64` needs a CMake 4.x that knows this generator
  (verified with 4.5; 3.23 does not have it).
  Linux CI script: `docker/ci.sh` (`BUILD=...` to choose the directory). In a container, from
  the repo root: `docker build -t svkt-linux -f docker/Dockerfile .` then `docker run --rm
  svkt-linux` (~5 min; `.dockerignore` is an allowlist, so the context is only the sources:
  add new top-level source directories there).
* GitHub Actions: `.github/workflows/ci.yml`, on push to `master`, pull requests and manual
  dispatch. Linux (ubuntu-24.04, g++, Ninja) and Windows (windows-latest, MSVC): full Release
  build, fails on warnings outside `_deps`, `ctest -LE integration` (serial, a failed test
  executable is rerun once for the wall-time gates), Python tests. The integration tests
  and the benchmark run only in `docker/ci.sh`. Excluded: `viewer_selftest` on Windows (no
  OpenGL on the hosted runner).
* Soak: `tests/soak/README.md` (CV simulation with consumer chaos; fiber ground-truth soak).
* Stress / sanitizers / hot path / throughput: `tests/stress/README.md`.
* Lock latency under contention: `svkt_switch_latency --hold-ms 50 --hogs 4 --cpus 4`
  (bench/), `svkt_bench --quick`.
* Python: `cd python && python -m unittest discover -s tests`.
* WSL builds: put them in the WSL home (`~/...`), not `/mnt/d`; TSan needs g++-12 AND gcc-12.
* Disk: D: was filled to 0 bytes by builds in round 4: build under `build/` and delete
  scratch directories afterwards.

## 7. Final verification log (end of round 5, uncommitted tree on top of 821682b)

* Windows 11, MSVC 2022 Release, full tree, `/W4 /permissive-`: 0 warnings; ctest 25/25.
* WSL Ubuntu 22.04, g++-11 Release, full tree: ctest 24/24 (DISPLAY unset; the viewer tests
  use xvfb); `docker/ci.sh` (BUILD in the WSL home): rc 0 (24/24 ctest, 105 Python tests,
  viewer selftest PASS, bench ran).
* TSan (g++-12 + gcc-12, full ctest): 24/24, 0 ThreadSanitizer reports. ASan+UBSan
  (full ctest, `LIBGL_ALWAYS_SOFTWARE=1`): 24/24, 0 ASan/UBSan/LSan reports.
* Python suite: Windows py3.11 105 tests OK (4 skipped); WSL py3.10 105 tests OK (1 skipped).
* `svkt_bench --quick`, 3 runs each (quiet machine):

| | Windows (MSVC) | WSL2 (g++-11) |
|---|---|---|
| static zone | 22.2 / 23.7 / 23.8 ns | 20.9 / 20.9 / 21.2 ns |
| named zone + 2 args | 42.6 / 48.7 / 49.1 ns | 34.9 / 36.1 / 37.1 ns |
| 4 writers, background demotion: p99.99 | 389 / 699 / 589 ns | 540 / 630 / 680 ns |
| same, max | 259 / 131 / 128 us | 269 / 198 / 487 us |
| events > 1 ms | 0 / 0 / 0 | 0 / 0 / 0 |
| + concurrent save: p99.99 | 1.6 / 1.7 / 1.9 us | 2.4 / 1.9 / 2.6 us |
| 8-thread throughput: dropped events | 575 / 0 / 0 | 0 / 0 / 5218 (accounted) |

* `tests/soak` smoke: `driver.py --minutes 1.5` on Windows: 0 problems, all captures/saves
  validated. `tests/stress` builds on Windows and WSL without warnings (after one fix).
* **Stress harness result that is NOT clean** (see open item 10): `svkt_stress` in a Release
  build reports unaccounted "silent holes" under its extreme-overload default (100-chunk
  pool, all writers at full speed, 5-10M lost-demotions): Windows `--seconds=10 --hook`
  104-515 holes per run, WSL `--seconds=20` 1026-1619. The verifier's 16-minute TSan run
  reported 1 (slow under TSan, so less overload) and its ASan run ended with a
  harness-side vector leak report (`pure_writer`, stress.cpp:188, 29 MB, harness only).
  The library tests that check the same property (`test_tiers` no-silent-holes with the
  loss hook) pass.

## 8. Toolchain update (2026-11-15)

* Windows dev machine now has Visual Studio 2026 (MSVC 19.52.37029), CMake 4.5, GitHub CLI
  and a working Docker Desktop (29.9.3). VS 2022 (MSVC 19.38) is still installed.
* Two fixes were needed for CMake 4: doctest bumped v2.4.11 -> v2.4.12 (older tags declare
  `cmake_minimum_required(VERSION 3.0)`, which CMake 4 rejects); `tests/reader/cli_smoke.cmake`
  regex `\[` -> `\\[` (CMake's string escape ate the backslash, CMake 4 rejects the bare `[`).
* Verified: `-G "Visual Studio 18 2026" -A x64`, Release, full tree: 0 warnings outside
  `_deps`; ctest 25/25 (`reader_cli_smoke` after the regex fix); Python 105 tests OK (4 skipped).
* Docker container (first real-container run; Ubuntu 24.04, g++ 13.3, clang 18 installed but
  unused, CMake 3.28, Python 3.12.3; image from 9817651 plus the test fix below):
  * Build warning-clean; ctest 24/24 in 2 of 3 runs (the third: R2 timing gate, open item 12);
    Python 105 tests OK (1 skipped); viewer selftest PASS; `svkt_bench --quick`: static zone
    20.7 ns, named zone + 2 args 47.7 ns, 4 writers with demotion + concurrent save p99.99
    2.3 us, 0 events > 1 ms; `CI OK`.
  * Python 3.12 exposed a test-harness bug: `test_robustness` "one async exception at any
    bytecode" got no opcode trace events on the first traced call of a code path (Python
    3.12.3 behaviour; 3.10/3.11 deliver them), took that for "operation finished before
    bytecode 1" and stopped with 0 injections. Fixed with one non-injecting warm-up run per
    operation; passes on 3.11 (Windows) and 3.12 (container). Library code unaffected.
* WSL Ubuntu 22.04 g++-11.4 at 9817651: client + bench build; `svkt_switch_latency` numbers
  in open item 12. Full WSL ctest not re-run.
* Not re-verified with the new toolchain: VS 2022 + CMake 4.5, full WSL ctest, sanitizers,
  soak/stress runs, benchmark numbers in README (MSVC 19.38, g++-11).

## 9. Related zones in the viewer (2026-11-16, branch `related-flows`)

* Feature requested: Chrome-trace-viewer style *preceding / following* zones
  (DESIGN 4 "Related zones"). `reader::RelatedSearch` (`src/reader/.../related.hpp`) computes
  the transitive closure over nesting (ancestors precede, descendants follow) and flow arrows;
  the Selection panel shows "N preceding / M following / all connected", a click outlines the
  zones, draws their flow chains and lists them in time order. Works through coroutine fibers
  (waker flows), which Chrome cannot do for async slices. `svkt_viewer --screenshot ...
  --focus NAME --related prec|fol|all` for checks.
* New example `examples/async_pipeline.cpp` (post / callback chains in the style of
  boost::asynchronous: fan-out, callbacks to a servant, a join, a coroutine hop, publish on
  an io servant) with a smoke test. Join callback of a frame: 3 preceding, 5 following,
  10 connected (the whole frame).
* Review: one adversarial review of search + viewer integration. No crash/UB/hang
  found; fixed: unbounded per-step work (ancestor walk over 16-bit depths, quadratic arrow
  visit for a zone with many points of one chain, `zone_flows` of a long zone, descendant
  enumeration), live refresh without cost backoff and for hidden panels, the list cache key
  (stale order after a selection change), eviction not restarting a search, queued open
  zones that close mid-search, shortcut flags on malformed nesting, chain build budget order,
  overflow in the `--related` view fit; tests extended (ingest between steps, an open zone
  closing mid-search, equal begins in overflow rows, long and truncated chains, a
  deterministic per-call bound). The new tests caught one more bug in the fix itself
  (re-skipping charged to the budget: no progress at `run(m, 1)`), fixed.
* Verified (VS 2026, Release): 0 warnings; ctest 26/26; reader tests 97 cases; viewer
  selftest PASS (sweep p95 3.2 ms, unchanged); worst case 150000 children with arrows:
  longest `run(1024)` 1.3 ms. Not verified: Linux / Docker build of this branch, a live
  session with the panel open (refresh path is only unit-reasoned).
* Known semantics (documented in DESIGN): a `TracedPromise` wake-up ends in the innermost
  zone open at resumption (usually the lifetime zone), so "following" a long-lived coroutine
  includes all its zones; with `FiberScope` alone the wake-up end is unbound and the chain
  stops; a join links only the callback that triggered it.
* Follow-up (user request after trying it): the highlights are sticky and combinable.
  Each of preceding / following / connected toggles independently (own outline color),
  stays on for the next selection (no scrolling down to re-enable it) and the list merges
  the highlighted directions with a direction tag; `--related both`. Headless UI test
  "related-zone highlights stay on across selections".

## 10. Fiber groups in the viewer (2026-11-16)

* Requested after integrating SVKT into an application: a burst of up to 270
  concurrently alive coroutines (chains of nested coroutines: load -> fetch -> request ->
  wait) was unreadable, because fibers were packed into at most 12 (max 64) rows per
  process and the rest drawn on top of each other. Their fiber names are
  `__PRETTY_FUNCTION__` cut at 47 bytes (`async::Task<bool> Media::PreviewRenderer::rende`).
* Now (DESIGN 4 "Timeline"): one group per coroutine function (full name from the depth-0
  zone when the track name is its cut-off prefix; `fiber_short_name` / `fiber_group_key` in
  `viewer/src/format.cpp`), a header row per group with an alive-count strip, and expanded
  groups packed into as many rows as needed (no overlap). Setting "expand fiber groups up to
  N alive" (default 4) replaces "max fiber rows per process". Fiber labels use the full or the
  short name instead of the cut-off track name. The synthetic generator names two thirds of
  its fibers like that (`--fibers N`).
* Tests: unit test of the name reduction (GCC/MSVC signatures, operators, templates, cut-off
  names, plain names); headless UI test with 2 x 150 concurrent fibers (collapsed by
  default, reveal expands one group, every fiber in its own row, all 300 distinct with the
  threshold raised). Verified (VS 2026, Release): 0 warnings outside `_deps`, ctest -R viewer
  4/4, screenshots with `--fibers 300`. Not verified: Linux / Docker build, a live session
  with fiber churn (packing cost with thousands of fibers per group is O(n log n) per re-pack,
  rate-limited as before), and the user's real trace.
* Possible follow-ups, not done: "running" share in the strip (needs a fiber -> FiberSlice
  index; the strip counts alive, not running, fibers); grouping by parent fiber; a compact
  one-line-per-fiber mode for expanded groups of hundreds; Statistics / Find still group
  fiber slices by the cut-off track name.

## 11. Arrange tracks by flow in the viewer (2026-11-17)

* Requested: with dozens of threads and hundreds of fibers, following a flow
  meant a lot of vertical scrolling. "arrange tracks" (Selection panel next to the related
  buttons, key R, zone context menu, View menu; Shift+R or the section's "clear" undoes it)
  moves every track holding a zone of the highlighted related directions (preceding +
  following, turned on, when none is) into a "by flow: NAME" section at the top of the
  timeline: threads and fibers of any process, ordered by their first related zone, the
  selection's track at the selection (tinted), so earlier hops sit above it and the next
  hop right below. DESIGN 4 "Arrange by flow".
* A snapshot on purpose: later selections and live data do not reorder it (rows would jump
  under the mouse); arranging again replaces it. Applied when the searches finish; a
  selection change before that cancels it. Arranged fibers leave a gap in their packed fiber
  row; hidden processes stay hidden. `svkt_viewer --screenshot ... --focus NAME
  [--related ...] --arrange`.
* Tests: headless UI test "arranging related tracks puts them on top in flow order" (thread
  chain with a fiber hop and unrelated tracks between them: order, arrow anchors, snapshot,
  cancel, re-arrange, following only, clear). Verified (VS 2026, Release): 0 warnings outside
  `_deps`, viewer tests 27/27, ctest -R viewer 4/4, screenshots of the async_pipeline example
  with 16 pool threads (the four tracks of a `detect` chain on top). Not verified: a live
  session, the user's real trace.
* Possible follow-ups, not done: hide the unrelated tracks while arranged; keep the arrangement
  in sync with the selection (an option, at the cost of rows moving); order processes too.

## 12. Wall-clock date and time (2026-11-17)

* Requested: approximate date and time of events. No protocol change: ClockSync
  samples already carry `realtime_ns` and producers retain them for their history. Reader:
  `ClockMap::realtime_offset_at` (nearest sample), `Stream::wall_clock_ns`,
  `TraceModel::timeline_wall_clock_ns`, `svkt/reader/wall_clock.hpp` (formatting, local zone
  offset). Viewer: Selection panel row "wall clock" (begin, local time, µs; hover: UTC and
  whose clock); ruler hover shows local time and UTC from the trace's own clock samples (it used
  the viewer's current clock offset before, wrong after a wall-clock step); right-click on the
  ruler / View > Time axis / `--time-axis` labels the ruler with the wall clock, local or UTC.
  `svkt info` prints the wall-clock span. DESIGN 4 "Wall clock".
* Tests: reader "wall clock: nearest clock sample, wall-clock steps, model fallback" and
  "wall clock: formatting"; viewer "wall-clock axis: steps on clock boundaries and labels".
  Verified (VS 2026, Release): 0 warnings outside `_deps`, ctest 26/26, screenshots (local
  and UTC axis on a generated file, live `--demo`), Docker Linux CI: build warning-clean, 24/25
  (`svkt_client_pool_tests` "chunk switch never waits..." failed its wall-time gate once, max emit
  10.7 ms; the case passed 3/3 when rerun alone, max emit < 0.1 ms; client code untouched).
* Possible follow-ups, not done: wall clock in zone hover tooltips and in the flow / message
  tables; per-tick wall-clock offsets so a step inside the view bends the ruler; persisting
  the time-axis choice (the viewer has no settings file yet).

## 13. Track filter by name in the viewer (2026-11-17)

* Requested: a dynamic list of known thread and fiber names to toggle, with a
  filter inside the widget and "toggle all listed" (there can be hundreds of fiber names).
* Sources panel section "Threads and fibers": every thread name (one entry per name across
  processes) and fiber group key (the groups of section 10), with track / process counts; a
  text filter (`a, b` any of, `-c` excludes, case-insensitive), all / threads / fibers, "hidden"
  (list only hidden names); *show listed*, *hide listed*, *only listed*; a checkbox per name.
  Right-click on a track label, a fiber group label or a zone hides that name. Toolbar: "N names
  hidden" + *Show all*. `svkt_viewer --screenshot ... --hide TEXT` (repeatable). DESIGN 4
  "Track filter".
* Semantics: hidden names are a set (late tracks of a hidden name are hidden, the set survives
  a cleared model; new names are shown, also after *only listed*). Hidden tracks are not laid
  out, so flow arrows and related highlights skip them; revealing a zone on one (Find, related
  list) un-hides its name.
* Tests: headless UI test "hiding thread names and fiber groups" (entries and counts, thread
  name across two processes, fiber groups, the fibers section disappearing, a late track of a
  hidden name, arrangement, reveal, show all). Verified (VS 2026, Release): 0 warnings outside
  `_deps`, viewer tests 29/29, ctest -R viewer 4/4, screenshots of synthetic data with `--hide`.
  Not verified: Linux / Docker build, a live session, the user's real trace, a model with
  ~100k tracks while a name is hidden (per-layout cost is O(tracks) then).
* Possible follow-ups, not done (see the reply of 2026-11-17 for the list): persisting the filter
  (no settings file yet), grouping thread names by pattern (`worker_2`, `worker_4` -> `worker_#`),
  a zone-name / duration / level filter that dims zones, Statistics and Find restricted to shown
  tracks. (Hiding idle tracks: section 14; hiding unrelated tracks while arranged: section 15.)

## 14. Hide idle tracks in the viewer (2026-11-17)

* Requested (Tracy's default): only rows with something in the visible time range.
  Setting "Hide idle tracks", on by default (toolbar, View menu, H; `--all-tracks` turns it off
  for screenshots). Threads and fibers with nothing in view are not laid out, depth rows stop at
  the deepest zone in view, overflow rows only when one has a zone in view, fiber rows / groups
  only with a fiber alive in view. The selection's track (all its rows) and arranged tracks stay.
  Process header: "N idle tracks hidden"; fibers header: "N idle". DESIGN 4 "Hide idle tracks".
* Scroll anchoring (all layout rebuilds): the selection's track when on screen, else the first
  track / process header at the top, keeps its screen position, so rows appearing or vanishing
  above the viewport while panning do not move the content.
* `screen_pos_of` now reports a zone in a depth row that is not laid out as not shown (it
  returned a position inside the next track before; only reachable with "max depth shown").
* Tests: headless UI test "hide idle tracks lays out only what is in view, keeping the scroll
  anchored" (threads in and out of view, depth rows, the selection's track, fiber rows and groups,
  off, scroll anchoring with 30 tracks vanishing above). Verified (VS 2026, Release): 0 warnings
  outside `_deps`, viewer tests 30/30 (all existing UI tests pass with the new default), ctest -R
  viewer 4/4, selftest sweep p95 3.16 ms (3.2 ms before), screenshots on / off.
* Not verified: Linux / Docker build, a live session, the user's real trace, layout cost while
  panning with thousands of tracks (rebuilds then follow the view at most every max(100 ms,
  20 x their cost), so rows lag behind a fast pan).
* Known: flow arrows into a track with nothing in view are not drawn (as for hidden processes);
  turn the setting off to follow a long arrow.

## 15. Focus on the arranged tracks in the viewer (2026-11-17)

* Requested (follow-up 5 of section 13): a mode that shows only the arranged tracks.
  "only these" in the arranged section's header and next to "arrange tracks" in the Selection
  panel, View > Only arranged tracks, key O; `--arrange-only` for screenshots. While tracks are
  arranged, only the section is laid out (no processes); flow arrows between arranged tracks are
  drawn, arrows to other tracks are not. Sticky: the next arrangement is focused at once.
  Revealing a zone on a track outside the arrangement (Find, related list) turns it off.
  DESIGN 4 "Arrange by flow".
* Tests: headless UI test "focus on the arranged tracks hides everything else" (no effect
  without an arrangement, the five chain tracks only, arrows, off / on, leaving by reveal,
  sticky across clear and re-arrange). Verified (VS 2026, Release): 0 warnings outside `_deps`,
  viewer tests 31/31, ctest -R viewer 4/4, screenshot of synthetic data with `--arrange-only`.
  Not verified: Linux / Docker build, a live session, the user's real trace.

## 16. Zoom to zone scrolls vertically too (2026-11-18)

* Requested: Selection > "Zoom to" only zoomed the time axis. Now every zoom to
  zone (Selection panel, zone context menu, double-click, Find) also scrolls the zone's row into
  view, and a reveal from a panel scrolls to the zone's row rather than to its track header
  (a deep zone could stay below the window before). DESIGN 4 "Reveal".
* Review follow-up: a row that is fully on screen never scrolls (before, the first and the last
  one or two rows of the view counted as hidden, so a double-click there made the view jump); a
  row cut off by an edge moves by less than a row. The frame that finishes a reveal forces a
  layout rebuild: with hide idle tracks and a layout costing more than 1 ms (rate-limited
  rebuild) the reveal was spent on the rows of an earlier view and could miss the zone.
* Tests: headless UI tests "zoom to zone scrolls the zone's row into view" (the deepest of 60
  nested rows under an on-screen header, the last of 40 tracks, back up, no scroll when already
  visible, the rows at both edges of the view) and "zoom to zone reveals a track that the layout
  did not show yet" (30000 threads, a zone on a track that is idle in the view before the zoom);
  both fail without the changes. The second one only exercises the rate limit where that layout
  takes more than 1 ms (it does on the development machine). Verified (VS 2026, Release): 0
  warnings outside `_deps`, viewer tests 34/34, ctest -R viewer 4/4. Not verified: Linux /
  Docker build, by hand in the viewer.

## 17. Viewer tooltips (2026-11-19)

* Requested: tooltips wherever they help, and a review of the existing ones.
  Added to the toolbar, View and File menus, status bar (what each field means), Settings,
  the bottom panel tabs, Selection rows (begin / end, depth, level, flags, children, self
  time) and buttons, flows, Statistics / Find / Messages controls and column headers, the
  Log, the Sources panel (discovery, address field with a `host:port` hint, live session
  queue / offsets / save / stream level, processes, alignment, offsets) and the file dialog;
  in the timeline the counter and frame rows and the hide / offset context-menu items.
  A message cut off by its column shows its full text.
* Existing control tooltips now use `SetItemTooltip` (short delay, shown on disabled
  controls too); they and the new ones are checked against the code (e.g. follow live stops
  on panning, not on zooming). DESIGN 4 "Tooltips".
* Verified (VS 2026, Release): 0 warnings outside `_deps`, ctest -R viewer 4/4, screenshot of
  the Selection panel; Docker Linux CI OK (25/25). Not verified: hovering by hand (tooltips
  need the mouse).
