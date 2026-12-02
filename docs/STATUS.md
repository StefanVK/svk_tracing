# SVKT status (updated 2026-12-02)

Current state, known open items and open decisions. Version 0.1.1: the source API may still change
between 0.x versions (see the decisions below). History (change log, review rounds, old baselines,
the evidence behind every item below as of 2026-11-23) is in `docs/HISTORY.md`. Item and decision
numbers are stable (cited from `coro.hpp`, the soak recipe, HISTORY.md); a closed item is removed
here and keeps its number, and its closing note goes into the HISTORY change log. Evidence levels:
"verified" names the platform and the tree; anything not named was not run.

## State

* 2026-12-02 (branch `consumer-auth`, HISTORY 6 "optional consumer authentication"): producers
  (C++, C API 5, Python) can require consumers to authenticate with a password, a token or an
  Ed25519 key (PROTOCOL 3.3, minor revision 4; Monocypher 4.0.2 vendored); reader, `svkt
  capture` and viewer authenticate. Off by default. Final tree verified (2026-12-02): Windows
  MSVC 19.52 full tree warning-clean, ctest 46/46 (incl. the cross-implementation
  `integration_auth_cpp` / `_python` / `_cli_mixed`), perf ctest 6/6 on an idle machine;
  Docker g++ 13 (cppcheck 0), 14, 15 and clang 18 (clang-tidy 18 0) each ctest 46/46 and
  Python 226 (3.12), `PERF=1` g++ 13 6/6, ASan + UBSan `integration_auth*` 45/45 repeated;
  Python 226 tests on 3.10 and 3.8 (Windows); `svkt-ssh-e2e` through a real sshd without
  authentication, with a token, with a key, and a wrong token refused. Not run: MSVC 19.38
  (VS 2022), the release build check (`tools/release`), the Windows non-loopback cleartext test
  (`SVKT_TEST_NONLOOPBACK=1`; it runs on Linux). Open points: item 34.
* The tree of 2026-11-29 has six review rounds and the pre-release review with its fixes (HISTORY 1
  and 6: 52 confirmed findings, 14 major, all fixed except the failed-save half of one, decision
  25), the features since (severity, async
  zones, process metrics, SystemInfo, loopback-by-default with ssh tunnels, several consumers per
  producer, the chainable macros, decision 33), the 2026-11-24 to 2026-11-26 changes (snapshot
  over-claims, streamer accounting, reader speed, a memory budget of 10-20 GB without frame stalls,
  retirement of dead fibers, viewer thread groups and selection history) and the changes before
  publication (2026-11-28 / 29, HISTORY 6): a cap on record payloads, the seq floor for threads
  attached before a connect (decision 34 closed), coroutine sites through `svkt::coro::Site` (item
  20 closed), `<svkt/version.h>` and a forward-compatible C `svkt_stats`, zone macros that reject an
  unbraced `if`, load-sensitive tests made deterministic or moved behind the perf gate, CLI output
  without control bytes, doctest pinned by hash, the build leaving an embedding project's settings
  alone, and new CI jobs. Hosted CI, all 13 jobs (the new ones included), green on 86a50fe
  (2026-11-29, cold caches: 14 min) and e0b4d8d (2026-11-30: 5 min).
* 2026-12-01 (HISTORY 6): a test race and loose ends fixed (STATUS 26 (c), 28, 29 (a), 30 (d), 32
  (d)), MSVC 19.38 builds again, Debug hang guards scaled. Checks of that tree under "Checks of the
  2026-12-01 tree" below.
* Each change of 2026-11-28 / 29, the review fixes included, was built and tested on Windows (MSVC
  19.52, Release) on its own; what each one did not run is listed in its HISTORY entry.
* The C++ tests use plain GoogleTest 1.18.0 since 2026-11-29 (doctest before) and no longer depend
  on their order (HISTORY 6, "tests: GoogleTest instead of doctest" and "tests independent of their
  order"). Verified on the final tree: Windows MSVC 19.52 warning-clean, ctest 33/33, perf gates 5/5,
  every binary shuffled with 3 seeds; Docker g++ 13, g++ 14, clang 18 warning-clean, ctest 32/32
  (clang 18: one failure of `Server.MaxConsumersStreamAtOnce...` under three parallel runs, a race
  in the test, fixed 2026-12-01). Debug, ASan + UBSan, MSVC 19.38 and hosted CI: 2026-12-01 below.
* g++ 15 is a test environment since 2026-11-29 (15.2 from the `ubuntu-toolchain-r/test` PPA;
  HISTORY 6, "g++ 15 in the test environments"). Verified on that tree: the rebuilt Docker image
  with g++ 13, g++ 14, g++ 15 and clang 18 side by side, each warning-clean, ctest 32/32, Python
  165, `CI OK`. In the image all four now run with the PPA's shared libstdc++ (a GCC 16 snapshot)
  and clang 18 builds against libstdc++ 15. The hosted g++ 15 job is green since 2026-11-29.
  **Not run:** g++ 15 in Debug or with ASan + UBSan, the perf gates.
* clang-tidy since 2026-11-29 (`.clang-tidy`: defect checks only, `tools/clang_tidy.py`; HISTORY 6,
  "clang-tidy"): 0 findings with clang-tidy 18 (CI) and 22 (Visual Studio 2026). CI checks only the
  Linux side; code under `#ifdef _WIN32` is not covered.

* Checks of the 2026-12-01 tree (branch `loose-ends`, verified). Final tree: Windows MSVC 19.52
  full build warning-clean outside `_deps`, ctest 34/34 plus the new `bench_report_tests`; Docker
  g++ 13 alone (ba9f98d): warning-clean, cppcheck 0 findings, ctest 34/34 (`bench_report_tests`
  included), Python 166; Docker clang 18 alone, on the tree before the bench test: warning-clean,
  clang-tidy 0 findings, ctest 33/33, Python 166. On dad8aac (before
  the reader-file / viewer-text fix and the bench test): perf gates 5/5 on Windows (serial, quiet
  machine; fiber table claim on a full table p99 100 ns, item 32 (c)); MSVC 19.38 (VS 2022)
  warning-clean, ctest 34/34; Python 166 tests with 3.11 and 3.8 (Windows); Docker g++ 13 with
  `PERF=1` alone: warning-clean (cppcheck included), ctest 33/33, perf gates 5/5, Python 166,
  `svkt_bench` static zone 20.4 ns. Before the reader range fix: g++ 14 (and clang 18); before the
  Python gap fix: g++ 15; before dad8aac: ASan + UBSan with g++ 13 (no sanitizer report); each
  warning-clean, ctest 33/33, Python 166. The server and bind tests shuffled with 3 seeds. g++ 13
  Debug failed one hang guard (5.5 s of 5 s, under load; the guards are scaled since, dad8aac).
  **Not run** (stopped by Claude Code's memory reaper at ~4 GB free, three builds at once): the
  g++ 13 Debug rerun with the scaled guards, a Windows Debug build and ctest (STATUS 17 / 31
  (d)). TSan (WSL, g++ 12,
  RelWithDebInfo) on dad8aac: ctest 31/31 and 300 s `svkt_stress` on 4 CPUs, 0 TSan warnings, 0
  holes. On dad8aac, the 30-minute Windows contention soak (CPUs 0-3 + 4 hogs, the machine
  otherwise idle), judged by the FIFO validator: 1975 s, no `PROBLEM:`, 39 captures and saves all valid
  (unexplained flows 0), drops 0, self-recycles 29, max chunk switch 945 us, one app call > 1 ms
  (1.9 ms wall, 5 us on the CPU: preempted, not svkt), handles 112-114 and RSS 114-237 MB after
  warm-up. The same soak on Linux (WSL, g++ 12, CPUs 0-3 + 4 hogs): 1839 s, no `PROBLEM:`, 37
  captures and saves valid, drops 0, self-recycles 26, max chunk switch 4.0 ms; 49 app calls
  > 1 ms, all preempted (involuntary switch, ~10 us on the CPU; 6 of them outside svkt), none
  with a chunk switch; fds 11-13, RSS ~300 MB after warm-up (412 MB during a capture).

* Checks of the 2026-11-29 tree (c21c663, branch `oss-prep`, verified): Windows MSVC 19.52 full
  build warning-clean outside `_deps`, ctest 33/33 and perf gates 5/5 (serial; the machine had the
  usual desktop load, no builds); Docker g++ 13, g++ 14 and clang 18 each warning-clean, ctest
  32/32; g++ 13 Debug (`BUILD_TYPE=Debug`) warning-clean, ctest 32/32; ASan + UBSan with g++ 13
  (`SANITIZE=asan-ubsan`) ctest 32/32 with no sanitizer report; Python 165 tests in each Linux run
  (3.12), 162 on Windows with 3.11 and 3.8 before the last two Python commits. The test-only Python
  change after the first Linux runs was rerun in the g++ 14, Debug and ASan runs.

* Last complete check before that, the 2026-11-24 tree (6b7d910 plus the review corrections,
  HISTORY): Windows MSVC full build, changed sources warning-clean, ctest 30/30; Docker g++ 13,
  g++ 14 and clang 18 each warning-clean, ctest 29/29, Python 148 tests. On c286a54: perf gates
  4/4, tier tests 20x, `svkt_stress --hook` 10 runs 0 holes.
* Earlier: TSan full ctest and 300 s `svkt_stress` on 5f9f44c, 0 warnings (WSL, 2026-11-23);
  30-minute Windows contention soak on 4dfaeed, drops 0, no stall attributed to svkt (its flows
  were judged by a validator rule replaced since; rerun 2026-12-01 above); ASan + UBSan (g++ 13, RelWithDebInfo)
  on 9848553, the tree before the review fixes (2026-11-29): no sanitizer report, 30 of 31 tests
  passed, the failure a wall-time hang guard (scaled for sanitizer builds since).
* Closed items (notes in HISTORY): 1, 2, 6, 11, 13, 15, 16, 18, 20, 21, 22, 28. Done decisions: 21, 34.

## 1. Open items

3. **Burst-after-idle self-recycles (R5-HP-2 residual).** Writers never wake the polled service, so
   the first poll can come up to 16 ms after a burst starts. After > 10 s of low rate the headroom
   target is 0 and the free stack sits at the reserve (16 chunks): bursts above about 1 chunk/ms
   (~32 MB/s) self-recycle for their first 16 ms (bounded switches, not drops). Options: a longer
   peak memory, a larger reserve, a shorter idle poll cap (16 -> 4 ms). Measured 2026-11-24 (DESIGN
   1.3): cold-start bursts 0-675 self-recycles per `svkt_bench` run; `svkt_tp5` bimodal (0-99 or
   23-37 K per 24 reps, cause unknown). No harness measures a burst after > 10 s idle yet. Needs
   decisions 2 / 4.
4. **R2 residual:** single tries in the backoff window do not register as waiters, so a bulk user
   making a long run of short holds can win most of them. Proposed, not implemented: a
   time-bounded "app in backoff" hint for `lock_bulk` (clear on success; measure with
   `svkt_switch_latency --hold-ms 50 --hogs 4 --cpus 4`).
5. **Thread attach waits for the pool lock** (5a; 5b / 5c closed). The first event of a thread,
   Fiber create / enter and `new_flow_id` wait with `PoolMutex::lock()`. A non-parking attach
   exists as an internal switch (`detail::g_attach_never_waits`), off because it lost whole
   short-lived threads under load and records without a Dropped range under TSan (decision 10).
   Other `lock()` users: `register_thread` / `current_slot`, `flush_current_thread` (tests),
   `atfork_prepare`. After an exit hand-off, lock-free readers see the slot Active for up to one
   service pass.
7. **FiberEnd can be lost** (no slot / no chunk, counted in `fiber_meta_lost`; under pool overload
   also mid-demotion, DESIGN 1.8 residual 5); cross-thread fiber destruction has a small skew
   residual (0% idle, ~1.3% under heavy WSL contention). A DLL detach with a killed lock holder is
   untested. From the 2026-11-24 review: DESIGN 1.8's "where the fiber's data is retained, so is
   its definition" holds only for records written by the destroying thread (records of the fiber
   in another thread's chunks can outlive its FiberEnd, or the reverse). Since 2026-11-29 an
   untracked fiber (table full) takes its context from a never-freed side pool of max(64,
   `max_fibers` / 4), so destroying one while it is entered elsewhere (still a usage error) no
   longer writes to freed memory; beyond the pool a Fiber is inert (`Global::fibers_inert`,
   decision 42). A coroutine whose exception escaped through a rethrowing `unhandled_exception()`
   is left at the enclosing suspension; events between the catch and it still record on the
   escaped fiber's track (DESIGN 1.8; a fix needs a hook in the resumer).
8. **Known limitations:** one tracer per DLL / process image; a save while the app runs shows in
   the p99.9 of writer threads on the same cores (Windows).
9. **Platforms and where the numbers come from:** macOS and CPUs other than x86-64 untested.
   Since 2026-11-29 the cost and latency numbers come from result files of eight machines
   (`bench/results`, tables in `docs/PERFORMANCE.md`, HISTORY): the development PC (Ryzen 5 3600;
   Windows, and Linux in Docker), a Ryzen 9 9950X PC with Linux on the hardware, and six cloud VMs
   (AMD Zen 3 / 4 / 5, Intel Cascade Lake / Sapphire Rapids / Emerald Rapids). A static zone costs
   14-23 ns on AMD and 29-43 ns on the Intel Xeons.
   Open: (a) Intel: a zone with a string argument or a runtime name costs 16 ns more than a plain
   zone on Cascade Lake, 28 ns on Emerald Rapids, 38 ns on Sapphire Rapids (60 and 82 ns per
   zone; +1 to +15 ns on AMD): not investigated, probably ours to fix (the copy of the string);
   (b) at 500-590 M zones/s in total (16 and 32 threads of the 9950X) the default 88 MiB pool
   drops 0.07 % and 5 % of the events (accounted): expected at that rate, but it is the first
   measurement of where the default pool ends (decision 2); (c) not measured: an Intel desktop CPU
   (P and E cores), Intel without a hypervisor, Windows on a second machine, one machine with
   each compiler (the 9950X row is the only GCC 15 one); (d) the viewer / reader table of
   PERFORMANCE.md, `tests/stress/README.md` and HISTORY 4 are still hand-copied numbers of the
   development PC. ((e), a test of `bench_report.py`, done 2026-12-01.) Next: (a).
10. **Stress "silent holes": root-caused and fixed 2026-11-24** (HISTORY): snapshot over-claims at
    tier k >= 1 cuts (staleness now decided from where each copy's source is at the cut, DESIGN
    1.5) and a test accounting gap (`reclaim_drop` losses not reported to the loss hook). Windows
    `svkt_stress --seconds=10 --hook`: unchanged code 3 of 10 runs with holes, fixed 0 of 10.
    Open: (a) the documented remaining risk (DESIGN 1.5: a copy kept because tier k removed
    nothing is not re-checked at tier k+1; a tier turning over completely during the snapshot;
    a thread with no newer-tier data whose tier-k range ends at a discard read after the copies);
    (b) the cut now holds tier k's mutex while it reads every copy's source position (pool lock in
    batches of 256): estimated 40-200 us at the default 64 MiB tier 0, 0.6-3 ms at 1 GiB; while
    held, app threads that must recycle fall back to `reclaim_drop` (accounted drops): measure with
    a large pool (a perf-gated test) and, if it matters, read generations as atomics in the hold
    and the tier only when tier k removed chunks; (c) `SeqDedup::commit` / `remove` are quadratic
    with sparse seqs (outside all locks); (d) the F1 test reads its "tier 1 removed nothing" base
    after the writing hook's fills (robustness); (e) WSL / Linux stress not rerun. Not part of
    (a): the clang 18 CI failure of 2026-11-29 of "snapshots under concurrent demotion have no
    silent holes inside the retained history" was a test accounting race (a drop whose loss
    reports were still in flight), fixed in the test with a deterministic case (HISTORY); the
    library was correct.
12. **g++ 13 latency outliers in Docker, unexplained.** (a) The R2 test "chunk switch never waits
    for a descheduled pool-lock holder" emitted 6-11 ms against its 5 ms gate about five times
    (mostly while the host compiled; never on hosted runners; isolated reruns pass);
    (b) `svkt_switch_latency --oncpu` shows 2.3-8.1 ms on-CPU for the worst event in the container
    vs. 28 us - 1.35 ms in WSL; (c) 54-99 events > 1 ms per 20 s vs. <= 2 at the round-5 baseline:
    explained 2026-11-24 as machine state, not the library (on Windows the round-5 commit and HEAD
    both give ~330 events > 1 ms today, worst on-CPU < 60 us). Hyper-V hides steal time: (a) and
    (b) need native Linux or a profiler.
14. **Reader: live spans ignore the stream level (RD-4).** A live span counts as full detail even
    when the viewer set a stream level, so a later connection's `TierCoverage` for that time is
    discarded. Plan (all in `src/reader`): `ConnectionStatus::stream_level`, a level on
    `Stream::live_spans_`, `on_tier_coverage` keeps pieces inside a filtered span with
    `min_level = min(piece.min_level, L)`; test with a manual source. Decision 20.
17. **CI coverage gaps.** The jobs added 2026-11-29 (a Linux g++ 13 Debug job, Python 3.8 next
    to 3.12 on Linux and Windows, "Source checks", actions pinned by SHA, cppcheck) are green on
    hosted runners since 2026-11-29: cold caches 14 min in all (Windows the longest; cppcheck 3.5
    min with its build, Debug 6.5 min), warm 5 min. `docker/ci.sh` gained `BUILD_TYPE` (e.g. `Debug`)
    and `SANITIZE=asan-ubsan`. The sanitizer mode ran with g++ 13 (State; its libstdc++
    `-Warray-bounds` false positives are not fatal there, the plain builds stay the warning check),
    not with clang 18 (the image may lack the ASan runtime). Linux-only tests added 2026-11-29
    (fork with a churning system-info lock, `capture` stopped by SIGTERM / SIGHUP, `convert`
    under `ulimit -f`, a FIFO in the registry, `FD_CLOEXEC` of a save file) run in the Docker and
    hosted Linux jobs only.
    Still not in CI: clang with libc++, clang 14/15, g++ 11/12 (the macro header was checked by hand
    with those), sanitizer builds, a Windows Debug build (MSVC `/RTC`, iterator debugging) or an
    MSVC `/Od` compile of the coroutine sources, `viewer_selftest` on the hosted Windows runner (no
    OpenGL), integration tests and perf gates on hosted runners (local / `docker/ci.sh` only).
    clang 18 runs with libstdc++ 14 only.
19. **Not verified:** ASan + UBSan ran once since round 6 (g++ 13, 2026-11-29, State), on the
    tree before the review fixes; on the fixed tree it is part of the verification in progress
    (`docker run --rm -v svkt-ccache:/ccache -e SANITIZE=asan-ubsan svkt-linux`). The CLI's
    console close / logoff / shutdown path (Windows) has no automated test. By hand in the
    viewer: the file dialog's replace question and refused save, a name with control bytes, the
    name click in the related list, zoom to range with follow live in a live session, the ruler at the deepest zoom-out on a wall-clock axis, tooltips, a live session
    with a real trace, the mouse's back / forward buttons (the headless test injects ImGui buttons
    3 / 4). Load-sensitive tests (2026-11-29, HISTORY): the headless viewer tests now lay out and
    re-pack every frame; the reader connection test's rtt and time checks and the metrics test's
    `sys.cpu %` are perf gates, and the metrics sample-count gates are enforced for the first time
    (`svkt_client_metrics_tests_perf`, new `reader_tests_perf`). With `SVKT_PERF_GATES=1` they
    passed on 2026-12-01 (Windows and Docker g++ 13, each alone on a quiet machine); the changed
    tests ran in parallel Docker runs without a failure. Seen once under parallel load, not repeated: one
    `svkt_client_pool_tests` run in 38, one `svkt_viewer_tests` run in 16 (probably the layout rate
    limits fixed above; not shown); 2026-12-02 one `svkt_client_metrics_tests` run (Windows, ctest
    `-j 8`): the plain check `important * 2 <= all` of `MetricsPerf.ProcessMetrics...`
    (`test_metrics.cpp`) failed with 10 > 8, passed alone and in the next full run. If it repeats:
    make it a perf gate like the counts next to it.
23. **Viewer at a 10 GB budget: what is left after sliced eviction (2026-11-25, HISTORY).**
    Eviction now costs only what it evicts and runs in ~4 ms slices; at 1.5M events/s the worst
    frame was 32-66 ms from 200 MiB to 10 GB (was up to 8.4 s). Left: (a) at 7-10 GB under that
    rate, `flush_all` merges 25-280K late zones of one lane per frame (10-25 ms over the 8 ms
    ingest budget; also in the old code; cause not confirmed: probably the overloaded producer's
    re-sent history); (b) eviction itself costs ~1.5 ms per MB at 10 GB (cache misses), i.e. ~15 %
    of the main thread at 100 MB/s of data; (c) per-step O(tracks) work: measured 2026-11-26 on a
    coroutine-heavy application (5.3k fiber tracks/s) and fixed by held lists and fiber
    retirement (item 25); (d) a stream's payload arena still ends at 4 GiB (now logged and
    counted); (e) flow points inside zones that never close are never evicted (unchanged rule;
    long-lived coroutines); (f) no test raises the level threshold with several streams at
    different low horizons (the guarded case). Next: measure (a) at realistic rates and (c) with
    the coroutine example.
24. **Severity leftovers (2026-11-25, HISTORY).** (a) The overview strip is one pass now, but
    `find_next_severity` / `find_prev_severity` still check every track's counts per call: E /
    Shift+E ~0.12 ms per step with 23k tracks (3000 with errors), and the chip / toolbar tooltips
    (`Timeline::problem_list`) search once per problem track. Next, if it shows: a list of problem
    tracks kept in `count_severity`. (b) The headless UI test "zoom to zone reveals a track that
    the layout did not show yet" failed 5 of 10 runs, then 2 of 10, on a loaded Linux PC (g++ 15,
    Release). Fixed 2026-11-29 (HISTORY): the frames before its "idle in this view" check now lay
    out anew; the frames after the zoom keep the viewer's rates, since the reveal must lay out by
    itself. Not rerun on Linux under load. (c) A live run on the same application (~4M zones,
    1 GiB budget) had frames of 250-420 ms outside ingest and budget calls of 240-356 ms, but swap
    was nearly full then (other viewers running on the machine); a rerun without that pressure (2M
    zones, 150 s, under the budget) had p95 4.8 ms and nothing above 119 ms. Over the budget
    without memory pressure (2026-11-26): the per-track walks of item 25.
25. **Short-lived fibers under a budget (2026-11-26, HISTORY).**
    Held lists, incremental `memory_usage()` and retirement of dead fibers (slot reuse) keep a
    1 GiB budget at ~6k fibers/s (load_gen `--fiber-every 2`: flat at ~455k slots, budget calls
    4-9 ms). Left: (a) not yet rerun against the application that showed it; (b) with
    tens of thousands of fiber rows in view the frame is draw-bound (~10 fps in that load_gen run,
    as on master): `draw_lane` / `zone_color` / ImGui; (c) only ended fibers retire: fibers without
    TrackEnd (lost FiberEnd, item 7) and short-lived threads stay (the Python client no longer
    loses TrackEnd pseudo-records for a backpressured consumer, 2026-11-29); a TrackEnd or TrackDef
    re-sent for a retired id (snapshot after a reconnect) creates a new, empty track (bounded per
    reconnect); (d) viewer state that keeps a track index (selection, find hits, the related
    search's reference, flow caches) may name the new fiber of a reused slot until it is refreshed
    (its zones no longer resolve). Checked by producer id since 2026-11-29: the arranged set and
    the problem items of the selection history; the fiber packing is invalidated
    (`track_reuse_generation`). A producer that reuses a retired fiber's id for a new one in the
    same slot still matches (a per-slot creation generation on `reader::Track` would tell them
    apart).
26. **Seq floor residuals (decision 34 closed 2026-11-29, HISTORY).** (a) Accepted, not handled: in
    one contrived interleaving (a chunk closed after the counter hold, a pinned tier-0 head, a
    discard-only recycle of the next chunk, the snapshot ageing the chunk out, recycling stopping
    before it) records still in tier 0 are skipped by the floor; they stay accounted as
    `TierCoverage`, not silent (DESIGN 1.7). Found by reading the code, not reproduced. Handle it /
    keep it accepted. (b) Behaviour change: records at or below a floor lost between the cut and
    the snapshot's copies are reported only through `TierCoverage`, no longer also as `Dropped`.
    (c) Python, checked 2026-12-01: no such gap (its live queues are filled under the lock that
    fills the tiers, and a lost record is counted when it is lost); a gap that starts before any
    of a thread's records was streamed live is sent with `t_from` 0 ("unknown", PROTOCOL 4), where
    C++ sends the history start. (d) The Linux compilers, TSan and the perf gates ran on it
    (2026-11-29 / 12-01, State); the `ThreadSlot` layout (the floor next to `chunk`) was not
    re-measured.
27. **Fiber packing delay in a live session.** A fiber whose track record arrives before its zones
    stays out of its group's rows for up to 500 ms: `pack_fibers` takes new data of known fibers in
    at most twice per second, and the count signature counts empty fibers, so the first data does
    not count as a new fiber. Seen while fixing the headless tests (2026-11-29); the tests now force
    the re-pack. Keep as designed / count a fiber's first data as a count change.
29. **Discovery limits (pre-release review, 2026-11-29, HISTORY).** (a) A producer bound to one
    interface's address writes no registry file and is found by multicast only; one bound to
    another loopback address (127.0.0.2, Python `::1`) sends no announcement and writes no registry
    file since 2026-12-01, so it is not discovered (PROTOCOL 7.2; listed and refused before);
    (b) a consumer of the same uid in another PID namespace (a container run
    with the host's uid, rootless podman) hides a live producer's registry entry and deletes it
    after 60 s; (c) after the ssh listing's silence watchdog ends a login, the remote shell loop
    may stay blocked there (no remote `timeout` wrapper). (a) and (b) need the listen address or
    a PID-namespace id in the announcement, or a lock held by the producer: a protocol change.
    Next: decide whether it is wanted before 1.0.
30. **Reader and CLI residuals (pre-release review, HISTORY).** (a) `ZoneLane::merge` compares a
    late zone with at most the last 16 emitted zones: a re-sent copy more than 16 places back in a
    run at one timestamp is kept twice; (b) `try_insert`'s overlap scan of an already overlapping
    row is O(window) for a direct caller (the model no longer reaches it); (c) out-of-order
    overflow inserts into a large block cost a block move each (time-sliced, total work
    unchanged); ((d), range queries at the timeline ends, fixed 2026-12-01, HISTORY); (e) `svkt convert x.svkt -o x.svkt` of a file with a corrupt
    frame replaces it with the part before the corruption and exits 0: refusing that needs a
    load-error kind that tells a truncated tail (a legitimate re-save) from corruption. Next: (e).
31. **Viewer residuals (pre-release review, HISTORY).** (a) A file whose name holds an unpaired
    surrogate (Windows) is listed but cannot be opened or saved under that name:
    `FileDialog::paths()` and the reader's open functions take UTF-8 (`std::filesystem::path`
    through them is an API change); (b) Statistics and Find counts can differ when Statistics is
    limited to a range or a process; ((c), C1 controls in one-line text, fixed 2026-12-01); (d)
    the `std::clamp` fix of the ruler and histogram labels
    has run in Release only, which cannot detect the old bug (a Debug or `_GLIBCXX_ASSERTIONS`
    build can).
32. **Client residuals (pre-release review, HISTORY).** (a) A thread slot reused while the
    snapshot reads its discard range can credit a small `TierCoverage` over-claim to the exited
    thread (re-reading the slot's track after the loads not done; the harmful torn read is
    fixed); ((b), inheritable files, fixed 2026-12-01); (c) not measured: the identity check of
    `svkt_leave` per suspension (the side-pool claim on a full fiber table was measured on
    2026-12-01: creating a fiber on a full table p99 100 ns, on a nearly full one 3.1-4.1 us,
    Windows, perf case "fiber table claim ... full table is O(1)"). ((d), the Python replace rule,
    fixed 2026-12-01, HISTORY.) Next: measure (c) on an idle machine.
33. **Prebuilt viewer and CLI (2026-11-30, HISTORY).** `binaries.yml` builds and tests
    `svkt_viewer` and `svkt` for Windows x64 and Linux x86_64 (archives, wheels of the PyPI
    project `svkt-viewer`), `pypi.yml` publishes them with the next tag (0.1.1). ((a)
    `svkt-viewer` as a pending publisher on pypi.org and (b) a hosted run of "Binaries", green
    on PR #1, done 2026-12-01.) Left: (c) not done: code signing (SmartScreen warns
    on a downloaded `.exe`; SignPath Foundation or Azure Artifact Signing), a winget manifest,
    Linux aarch64 (`ubuntu-24.04-arm` with `manylinux_2_28_aarch64`), an installer with a
    `.svkt` file association; (d) not checked: Windows 10 and 11 before 24H2, where the viewer
    frees the console it was started with (with Windows Terminal as the default terminal the tab
    may stay open), and a TestPyPI upload. Next: the 0.1.1 release run, then (d) on a Windows
    10 machine.
34. **Consumer authentication: follow-ups and residuals (2026-12-02, HISTORY).** Possible
    follow-ups, not done (design decisions D3, D5, D11, D12, decision 45): (a) ssh-agent
    support (signs plain Ed25519, no wire change; about 300 lines per platform path: Unix socket,
    Windows OpenSSH named pipe) and passphrase-protected key files (bcrypt-pbkdf + AES-CTR); (b)
    the signature does not cover the producer's port, so a relay on the same machine is not
    prevented (adding it needs a new method id or context string, and breaks every port
    translation: `ssh -L` with another local port, container mappings, NAT); (c) `svkt keygen`
    (about 150 lines; `ssh-keygen -t ed25519 -N ""` does the same today); (d) a mark
    "authentication required" in discovery (announcement, registry file, ssh listing, both test
    decoders, PROTOCOL 7) for a lock icon in the producer list. Residuals: ((e), the integration
    pass, done 2026-12-02); (f) C++ / Python differences, by choice of each package (DESIGN
    5): the no-header phase ends after 10 s in C++ and 5 s in Python; ((g), `multi_process`
    forwarding the `--auth-*` options, fixed 2026-12-02); ((h), the 16 KiB bound before the
    verdict, now stated in PROTOCOL 3.3 producer rule 7, 2026-12-02); ((i), the C++ keys-file lookup by `auth::file_has_key`, fixed
    2026-12-02). Next: the maintainer's choice among (a) - (d).

## 2. Open decisions

Each: what is done now / the alternative. The defaults stand until a decision changes them. The
full text of each as of 2026-11-23 is in HISTORY 3.

1. **Overload: drop vs. wait.** A producer that cannot get trace memory within ~50-100 us drops
   the event (accounted) and backs off 0.2-2 ms (~16% drops during a 200 ms lock-holder stall in
   the harness, 0.0005-0.01% at saturation) / "never lose, sometimes stall". Exception: thread
   attach (decision 10).
2. **Pool / tier defaults:** tiers 64 / 16 / 8 MiB, reserve 16 chunks, headroom capped at pool/16.
   Enough for a 4-camera high-rate system? Drives item 3.
3. **Fiber-metadata retention:** one 64 B FiberEnd record per fiber per tier with data (~2-16% of
   the tiers at 3100 fibers/s); `max_fibers` (4096) bounds only alive fibers / FiberEnd optional
   or sampled.
4. **Service thread polled, never woken** (1-16 ms adaptive, ~0.6% of a core idle) / a wake-up from
   writers (a syscall on the switch path). Item 3.
5. **API shape** (macros, `Fiber` / `FiberScope` / `TracedPromise`, levels, `Config`, C API):
   decide after use in a real application. Macros reworked (decision 33). Version 0.x: the public
   headers say the source API may change between minor versions (`<svkt/version.h>`). Also open:
   differences between the C++, C and Python APIs (a zone's runtime name is `.name()` in C++ and
   `set_name()` in Python; `init()` while active returns true in C++ and False in Python;
   `Stats::client_connected` is one bool with several consumers; Python `zone()` / `instant()`
   take `level`, `color`, `severity` as keywords next to `**args`).
6. **Coroutine-name retention:** a fiber whose data aged out of all tiers disappears (by design).
7. **Python parity:** reference implementation; production-grade performance needed? See 18.
8. **GCC < 12 workaround:** `-fno-tree-slp-vectorize` on `core.cpp` only for GCC < 12 (g++ 13.3
   measured: no gain). Confirm the gate.
10. **Non-parking thread attach as a public `Config` option (CA-1)** / keep it internal (item 5).
    Also to confirm: `current_slot()` parks; exit hand-off spins 50 us; `ThreadSlot` +80 bytes; a
    failed implicit attach consumes no seq; a Fiber created in a backoff window gets parent 0.
11. **Exit / create time stamps** are sampled under the pool lock (a handed-off exit shows up to one
    service pass late) / stamp at the real exit and compare close sequences in the streamer.
12. **VIEW-5: Hide idle tracks keeps only the selected zone's row** / revert (pieces listed in the
    2026-11-20 change-log entry).
13. **Discovery follows `bind_address`** (loopback bind announces on 127.0.0.1 only; multicast is
    on by default, `discovery_multicast = false` opts out; since 2026-11-29 the registry file is
    written only for 0.0.0.0 and 127.0.0.1, where consumers connect, item 29; an empty address is
    refused). Confirm.
14. **Handshake snapshot rate limit (LC-5):** none, a peer can keep the server copying / limit per
    peer per second. With authentication on (2026-12-02) only an authenticated consumer causes a
    snapshot; the question remains for producers without it.
15. **TracedPromise layout (API-1):** TUs sharing a promise type must agree on `SVKT_ENABLED` and the
    `SVKT_MIN_COMPILE_LEVEL` side (documented; a mix corrupts memory silently: on g++ 13 x86-64 a
    promise is 200 bytes enabled, 8 disabled) / pad the compiled-out promise (+192 B per frame) /
    detect a mix on MSVC only with `#pragma detect_mismatch` in `coro.hpp` (link error LNK2038,
    with an opt-out macro; no g++ / clang equivalent).
16. **Shared C library (API-5):** static only, a self-built DLL / .so described / an opt-in shared
    target with an export macro.
17. **Install / export rules (API-6):** no `install()` / `find_package(svkt)` (`cmake --install`
    installs nothing; consumers use `add_subdirectory`) / add them, before or after 1.0. Adding
    them later breaks nobody; installing the reader headers implies a promise about that API.
18. **Python `>= 3.8`** with an approximate Windows 3.8 / 3.9 clock / raise to `>= 3.10`. 3.8 and
    3.9 are past end of life; raising the minimum later breaks users, lowering it never does. 3.8
    is tested: Windows 3.8.10, 148 tests OK (7 skipped), and CI now runs 3.8 and 3.12 on Linux and
    Windows (not yet run on hosted runners; Linux 3.8 not run locally). Also `flow_step(None)` /
    `flow_end(None)` record nothing silently / `TypeError`. Tied to it: since 2026-11-29
    `pyproject.toml` needs `setuptools>=77` (licence as an SPDX expression, HISTORY), which runs on
    Python >= 3.9: on 3.8 the published wheel installs, a build from source does not.
19. **`init()` after `shutdown()`** applies only `min_level` / apply network and save fields, or warn.
20. **RD-4:** when a stream-level change takes effect on the stream-local timeline (item 14).
23. **`SVKT_ENABLED=0` macros name their arguments** in a discarded statement (nothing evaluated;
    a variable declared only under `#if SVKT_ENABLED` no longer compiles disabled) / an opt-out
    "expand to nothing" switch.
24. **Runtime-filtered macros still evaluate their arguments** (and a zone's chained calls) /
    an inline runtime gate in the public header or one more out-of-line call per event.
25. **Save semantics (LC-2):** `noexcept`, removes only a file it created; a throwing save over an
    existing file leaves it truncated / temp file + rename. Since 2026-11-29 `svkt convert`
    replaces an existing regular file through a temp file and a rename (DESIGN 3); still in place:
    `svkt::save` / `export_chrome_json` and the reader's `save_svkt` / Chrome exporter (the viewer's
    saves, which now ask before replacing a file and refuse one still being loaded; the reader
    itself does not check for an unfinished source). Trade-offs: symlinks, permissions, device
    targets, rename over an open file on Windows.
26. **Snapshot conservatism (item 10):** at tier k >= 1 cuts copies whose source left are dropped
    and re-taken, older kept copies are aged; under overload a few more records are aged than
    strictly necessary (counted, never claimed). Confirm, together with item 10's open risks.
27. **Reader / CLI choices** (clock-log thinning at 100 us, floor vs. truncate, `svkt capture`
    file creation, `--help` anywhere, 16 epoch bits): confirm (details in HISTORY 3).
28. **Viewer choices** (name click reveals without selecting, ruler limits, "1 hidden" wording,
    flow "go" buttons centre only): confirm. Back / forward through the selections reveals the
    zone and does not restore the view it was left at: on trial (DESIGN 4 "Back / forward";
    storing the view per entry is a small change).
29. **CI:** master pushes are never cancelled; a failed attempt gets a `::warning::`; `--repeat
    until-pass:2` for every test / only for the wall-time-gate tests.
32. **Process metrics** are on by default (decided); defaults not confirmed separately: 100 ms
    samples at Detail and 1 s at Important, the `sys.` prefix with the unit in the name, the header
    starts collapsed. Not done: Python metrics, the library's own counters as plots.
33. **Chainable macros** (decided); details not confirmed separately: `SVKT_ZONE_NAMED` keeps its
    name and 256-byte buffer, 256 bytes per chained call, constant message severities,
    `SVKT_THREAD_NAME` removed; a zone begins after its chained arguments are evaluated. Not
    measured: Debug-build and compile-time cost.
35. **Message macro argument order:** `SVKT_MESSAGE(options, text)` and `SVKT_MESSAGEF(options,
    fmt, ...)` take the options first, while every other macro takes the name first and the options
    last (so a message always names a level) / a text-first `SVKT_MESSAGE` (`SVKT_MESSAGEF` needs
    the options before its varargs). Changing it later breaks every call site.
36. **Frame level:** Python `frame()` defaults to `NORMAL`, C++ `SVKT_FRAME` always records at
    Important, so a Python producer's frames are removed by an Important-only tier or stream filter
    / Python defaults to `IMPORTANT`, or `SVKT_FRAME` takes the options of the other macros.
37. **Position-independent client library:** `svkt` is built without PIC, so linking it into a
    Linux shared object fails (`R_X86_64_TPOFF32 ... recompile with -fPIC`, g++ 11.4) unless the
    consumer sets `CMAKE_POSITION_INDEPENDENT_CODE=ON` / an `SVKT_PIC` option / PIC by default
    (general-dynamic TLS in the hot path: cost not measured).
39. **Size of `docs/HISTORY.md`** (~2700 lines of change log and evidence) / keep it whole /
    trim it to closing notes and measurements / move it out of the published tree.
40. **Chrome export of strings over 4096 bytes:** the C++ in-process export
    (`svkt::export_chrome_json`) writes names and arg values whole, while the wire (and so the
    reader's export of a stream) cuts them at 4096 bytes, flagged TRUNCATED, as the Python
    client does / cut them in the in-process export too, so both C++ outputs of a record agree.
41. **`FiberScope(Fiber*)`:** none; code that has a Fiber only while tracing is active uses
    `std::optional<svkt::FiberScope>` (USER_GUIDE AsyncZone snippet) / an overload where `nullptr`
    gives a scope that does nothing (decision 5).
42. **`fibers_inert`:** Fibers left inert (fiber table and side pool full, item 7) are counted
    internally only (`Global::fibers_inert`) / a field in `svkt::Stats` and `svkt_stats` (an API
    addition; `svkt_stats` is size-versioned).
43. **Fork handlers before `init()`:** `pthread_atfork` is registered at the first successful
    `init()`, so a process that calls `set_system_info()` before `init()` and forks while another
    thread is inside it can hang in the child on the system-info mutex / register them when the
    system-info state is created (needs one registration shared with `init()`: registering twice
    would lock `init_mutex` twice in the prepare handler).
44. **`svkt-viewer` holds the viewer and the CLI** (item 33; `pip install svkt-viewer` also puts
    `svkt` on `PATH`) / the CLI in a PyPI project of its own (a second trusted publisher). The
    Python client `svkt` defines no `svkt` command, so the two do not collide; a future one must
    not either.
45. **Consumer authentication (2026-12-02):** built as the design recommended (D1-D13; rationale
    in DESIGN 1.7 and 2, HISTORY); to confirm: Monocypher 4.0.2 vendored (the first third-party
    source in the tree; its 4.x verification is not the audited code) / TweetNaCl or no key method;
    checks on a third thread `svkt-auth` / inline on the server thread; one throttle bucket per
    method (5, then 1/s), no per-peer budget, keys that are not allowed cost nothing; at most 8
    pending connections, 2 per source on a network bind; no loopback exemption; `~/.ssh` keys
    only when named; the viewer keeps passwords and tokens in memory only; password / token not
    sent to a non-loopback peer without the user's consent; a fixed `token` besides the callback;
    `RtlGenRandom` rather than `BCryptGenRandom`; `#include <functional>` in `svkt.hpp` (+65-78 ms
    per translation unit) / function pointer + `void*`. Not done (item 34): agent and passphrase
    keys, `svkt keygen`, a discovery mark, the producer port in the signature.

Decided, nothing left open: 9 (network exposure: loopback default, multicast opt-out since
2026-11-29 and only where the server listens, ssh tunnels; optional authentication on top since
2026-12-02, decision 45),
30 (`TracedPromise` creation / await flows on by default).

## 3. How to run things

[`CONTRIBUTING.md`](../CONTRIBUTING.md) has the build, test, Docker CI and perf-gate commands
(`CLAUDE.md` has them too, in short). In addition:

* Soak: `tests/soak/README.md` (CV simulation with consumer chaos; fiber ground truth:
  `fm_soak <seconds> <prefix>`, then `analyze_truth.py <prefix>`; recipe also in
  `.claude/skills/soak`). Run it alone: soaks next to WSL / Docker work have been killed for lack
  of memory (captures of 150-700 MiB, validation peaks ~2 GB). Stress, sanitizers, hot path,
  throughput: `tests/stress/README.md` (recipe also in `.claude/skills/sanitize`). Lock latency
  under contention: `svkt_switch_latency --hold-ms 50 --hogs 4 --cpus 4`, `svkt_bench --quick`.
* Docker: `docker run --rm -v svkt-ccache:/ccache -e BUILD_TYPE=Debug svkt-linux` for a Debug
  build, `-e SANITIZE=asan-ubsan` for ASan + UBSan (RelWithDebInfo, serial ctest unless
  `CTEST_JOBS` is set); `PERF=1` only in the default Release mode.
* WSL: build in the Linux file system, not under `/mnt`. TSan needs g++-12 and gcc-12, and on a
  kernel with `vm.mmap_rnd_bits=32` (the WSL2 kernel used so far) every TSan binary must start
  under `setarch x86_64 -R`.
* Docker Desktop shares the WSL2 VM: never run latency benchmarks in WSL and Docker at once.
* README image `docs/images/viewer.png`: `python tools/readme_images.py` (CONTRIBUTING "README
  images"); reproducible, rewritten only when its bytes change.
* Hosted CI (`.github/workflows/ci.yml`, 2-core runners, actions pinned by commit SHA): Linux
  g++ 13 / g++ 14 / g++ 15 (PPA) / clang 18 Release and g++ 13 Debug, Windows MSVC, all Ninja +
  ccache, `ctest -LE "integration|perf"` in parallel, a failed test rerun once; Python 3.8 and 3.12 on
  Linux and Windows; a "Source checks" job (public headers ASCII); a "clang-tidy 18" job (configure
  only); a cppcheck job (`tools/cppcheck.py`, configure only, cppcheck built from source by
  `docker/build_cppcheck.sh` and cached); `viewer_selftest` excluded on
  Windows. Warm cache ~2 min, cold ~11 min before the Debug job was added (timing history:
  HISTORY 5).

## 4. What exists

* `src/client` (`svkt`): C++20 library: shared chunk pool with 3 tiers (demotion by level),
  lock-free chunk hand-off, streaming server (TCP, loopback by default, several consumers,
  optional consumer authentication), snapshots / saves (`.svkt`, Chrome JSON), fibers /
  coroutines (`svkt/coro.hpp`), process metrics, C API (static library only).
* `third_party/monocypher`: vendored Monocypher 4.0.2 (Ed25519, SHA-512), compiled into both
  libraries in namespace `svkt_mc`.
* `src/reader` (`svkt_reader`), `tools/cli` (`svkt` CLI, incl. ssh discovery), `viewer` (Dear ImGui
  timeline), `python/svkt` (pure-Python client, same protocol).
* Contract: `docs/DESIGN.md`, `docs/PROTOCOL.md` (normative), `docs/USER_GUIDE.md` (usage, platforms,
  limitations), `docs/PERFORMANCE.md`; `README.md` is the short overview.
* Platforms: Windows 11 (MSVC 19.52 / VS 2026 primary, 19.38 / VS 2022 earlier), WSL2 Ubuntu 22.04
  (g++ 11 / 12), Docker Ubuntu 24.04 and hosted CI (g++ 13, g++ 14, g++ 15, clang 18).
* Opt-in harnesses outside CI: `tests/soak/`, `tests/stress/`, `bench/` (`svkt_bench`,
  `svkt_switch_latency`). Baselines: `docs/PERFORMANCE.md`, the two harness READMEs, HISTORY 4.

## 5. Possible follow-ups (viewer), not done

* Slice ↔ fiber marks: marking slices merged into a sub-pixel block (the slice index can find
  them); with a zone open across several slices, links to its later slices too (only the one it
  began in is linked from the menu and the "ran on" row).
* Fiber groups: a "running" share in the alive strip (`Track::fiber_slices` exists); grouping by
  parent fiber; a compact one-line-per-fiber mode for expanded groups of hundreds; Statistics /
  Find still group fiber slices by the cut-off track name; packing cost with thousands of fibers
  per group is O(n log n) per re-pack (rate-limited).
* Arrange: hide the unrelated tracks while arranged (partly: "only these"); keep the arrangement
  in sync with the selection (an option); order processes too.
* Time origin: the same data can show the same zone's begin 50-100 ns apart between two
  interactive viewer runs (`--synth 200000`: 3 values in 6 screenshot runs, 2026-11-30). The
  origin only moves earlier, and the first event's timeline time can be later at the end of a
  time-sliced load than during it. Screenshots re-take it after loading (`Timeline::reset_origin`,
  identical images since); next step: the same once an interactive file / synthetic load is
  complete (not after a live session ends: its labels must not shift).
* Wall clock: wall clock in the timeline's zone hover tooltips; per-tick wall-clock offsets so a
  step inside the view bends the ruler.
* Find: instants and messages by argument (zones only so far); a name-only search from "Find all
  with this name" while *args* is on (it also lists zones holding the name in an argument).
* Track filter: persisting the filter and the label column width (the settings file holds the
  View settings only); grouping thread names by pattern (`worker_2`, `worker_4` -> `worker_#`); a
  zone-name / duration / level filter that dims zones; Statistics restricted to shown processes,
  Statistics and Find to shown track names (Find skips hidden processes only); unloading a
  process for the session; layout cost with ~100k tracks while a name is hidden is O(tracks).
* Hide idle tracks: flow arrows into a track with nothing in view are not drawn (turn the
  setting off to follow a long arrow); with thousands of tracks rebuilds follow the view at most
  every max(100 ms, 20 x their cost), so rows lag behind a fast pan.
* Related zones: a live session with the panel open (the refresh path is only unit-reasoned).
* Statistics speed: the viewer's `StatsJob` (`viewer/src/jobs.cpp`) still accumulates per zone
  through `zone_name_id` and a map keyed by text; the reader's `range_statistics` now keys by the
  raw name reference and resolves text once per key (full range 0.54x the time it took before,
  2026-11-24): port it.
* Statistics: persisting the shown percentile columns (and the panel's other options); clicking a
  bar of the distribution to list the zones of that duration in Find (needs a pinned view);
  percentiles in the `svkt` CLI (it uses `range_statistics` only in `info --bench`).
* Hand checks that tests cannot do (mouse): hovering tooltips (a resting mouse can be
  screenshotted: `--screenshot ... --mouse X,Y`), the name click in the related list, the zone
  links' double-click and right-click menu, how the highlight animation feels, drag /
  double-click / hover delay, a real application's trace.
