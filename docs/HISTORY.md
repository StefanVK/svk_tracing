# SVKT history

Material moved out of `docs/STATUS.md` on 2026-11-24 so that STATUS stays short: the change log,
the review rounds, the round-6 verification, the old baselines, the CI timing history and a snapshot
of the open items and decisions as they stood on 2026-11-23 (with all their evidence notes; the
item and decision numbers are the ones STATUS still uses). Current state, open items and decisions:
`docs/STATUS.md`. New change-log entries go into section 6 here, newest first.

Map: 1 review rounds (rounds 0-6 and the pre-release review) / 2 verification of the round-6 tree / 3 snapshot of the open items and
decisions (2026-11-23) / 4 baselines up to 2026-11-23 / 5 hosted CI timing history / 6 change log.

## 1. Review rounds

SVKT was written with heavy use of an AI coding assistant, under the maintainer's direction and
review. How it was checked (what is still open: [STATUS.md](STATUS.md), "State"; open item 1, the
verification leftovers, was closed on 2026-12-01):

* six review rounds (table below); in the last one (58 findings) the fixes were re-reviewed
  adversarially by separate reviewers and fixed again, followed by the pre-release review;
* ThreadSanitizer and AddressSanitizer + UndefinedBehaviorSanitizer runs of the client tests and
  the stress harness, stress runs that check the history for silent holes (`tests/stress`), and
  a 30-minute contention soak on Windows (`tests/soak`);
* C++ and Python clients tested against each other: independent test decoders in both languages,
  and integration tests that capture both kinds of producer together;
* CI on three Linux compilers and MSVC that fails on any compiler warning.

| round | commit | scope / notable criticals |
|---|---|---|
| 0 | bc3d674 | v1 implementation (client, reader + CLI, viewer, Python, integration tests) |
| 1 | 4ccd038 | 45 confirmed defects fixed. Criticals: unbounded per-connection output buffer; Python self-drain stalling app threads 10-110 ms |
| 2 | 9f0c00f | 32 findings: sanitizer, fuzzing, concurrency audit, new-user review |
| 3 | d33dd1b | 43 findings: latency, Windows-native, viewer robustness. Criticals: `PoolMutex::lock()` parking = ms stalls on app threads; FLS index never freed (crash on DLL unload) |
| 4 | eee03ce | lock policy (bulk users never park), DLL-teardown use-after-free, hot path, soak findings |
| 5 | 2b4a650 | lock-free chunk hand-off, bounded self-recycle, polled service, fiber-metadata retention (FiberEnd), consumer and Python hardening. Cut short by the maintainer: adversarial verification and the 20-minute re-soak were not done (open item 1) |
| 6 | 14de577..81a8665 | 58 findings in 7 areas (core switch 2, core lifecycle 6, reader / CLI 7, viewer 6, Python 5, API / examples 8, docs / CI / hygiene 24), a fix round, an adversarial re-review of the merged fixes (6 reviewers: 5 "ship after fixes", reader "ship") and a second fix round for every re-review finding |
| pre-release review, 2026-11-29 | 9848553 (fixes 95c6ba7..5c5e49c) | the whole tree before publication, 14 component reviewers (core recording; fibers, coroutines and public API; streamer, server and network; snapshot, save and encoder; portability and UB; protocol parity; reader decoding and files; reader model and queries; reader network and ssh; CLI; viewer app; viewer timeline; viewer drawing; Python client), each finding checked by an independent verifier: 58 findings, 52 confirmed (1 refuted, 5 duplicates of confirmed ones), 14 major after verification (17 as reported). All 52 fixed except the failed-save half of one (decision 25) |

Round 6, notable findings: CONC-1 (library bug: the snapshot never aged writing-chunk copies, the
root cause of most stress "silent holes"); CONC-2 (`reset_slow_path_stats()` underflow biased the
benchmarks); LC-1 (discovery ignored `bind_address`); LC-2 (save paths let exceptions escape
across the C boundary and left truncated files); LC-3 (a `FiberScope` outliving its Fiber popped
the enclosing fiber); LC-6 (a failed first `init()` leaked the pool); API-1 (`TracedPromise` is
not ODR-safe across TUs with different switches); API-2 (stripped dyn macros evaluated their
arguments); PY-1 (Windows + Python 3.8 / 3.9 reported a process-relative clock); PY-2 (a fiber
zone ended by another task was treated as owned); RD-1 (a loaded `.svkt` file stayed open, so
saving over it failed on Windows); VIEW-1 (Z / zoom to range was undone by auto-fit or follow
live). The re-review found that several first-round fixes introduced new problems: the
non-parking attach lost whole threads under load (CA-1) and the TSan "slow consumer" failure
traced back to it; the snapshot fix left two more over-claim paths (CIO-R1 and the aged-copy
path of item 10); a loopback bind announced on the network from Python (CIO-R2, PY-R1); the
macro rework broke chaining, `co_await` in disabled macros and braced names (API-R1 to R5). All
are addressed in the second fix round.

Pre-release review, notable findings (fixes: change log 2026-11-29, 95c6ba7..5c5e49c): an untracked Fiber (table
full) whose zone outlived it read and wrote freed memory; `TracedPromise` left the innermost fiber frame, not its
own, after a rethrown exception; an empty `bind_address` listened on every interface (C++ and Python); a 160 KB file
made the reader commit ~32 GiB of id tables, many zones at one timestamp, unbounded streams per source and the
catch-all overflow row made ingest quadratic, and a save during a history wrote none of that stream's zones;
`svkt capture` ignored Ctrl+C while a producer outran the disk; the viewer saved command-line budgets to its
settings file, truncated a file still loading when saving over it (POSIX), and its pinned band took the mouse from
rows under it; the Python client's per-consumer state and save replies grew without bound. A clang 18 failure of
the tier test during the round was a test accounting race (change log).

## 2. Verification of the round-6 tree (2026-11-20)

Final tree = the working tree after both fix rounds (79 files), committed unchanged as
14de577..81a8665 on 2026-11-20:

* Windows 11, MSVC 19.52 (VS 2026), Release, full tree in `build/vs2026`: 0 warnings outside
  `_deps`; ctest 26/26 (serial); Python 3.11: 117 tests OK (5 skipped). clang-format 22 reports
  nothing to change in the touched C/C++ files.
* Docker (Ubuntu 24.04, g++ 13.3, Python 3.12), `docker/ci.sh` on the working tree: build
  warning-clean, ctest 25/25, Python 117 tests OK (2 skipped), viewer selftest PASS, benchmark
  ran, `CI OK`.
* WSL Ubuntu 22.04, g++-11 Release, `taskset -c 0-3 svkt_stress --seconds=20 --hook`: 5 of 5 runs
  `fails=0` (1026-1619 holes per run before round 6; 57 / 0 / 0 after the first fix round).
* `svkt_bench --quick`, Windows, 3 runs on the idle machine, after the CONC-2 fix (item 15): static
  zone 22.5-22.8 ns, named zone + 2 args 37.8-39.7 ns, dyn-named zone + 2 args 46.3-47.9 ns;
  4 writers with background demotion p99.99 419 / 839 / 719 ns, 0 events > 1 ms; with a
  concurrent save p99.99 1.2 / 1.4 / 1.1 us, 0 events > 1 ms. The self-recycle column is no
  longer always 0 (0-636 per 3904 chunk switches in the latency runs, max switch 0.8-26 us;
  8-thread throughput: 0 / 0 / 739 dropped events, accounted): this is the adaptive headroom the
  benchmark could not show before the fix. One Docker run: self-recycled 311 / 854 / 0.
* Sanitizers: run on the tree after the FIRST fix round only (WSL, TSan g++-12 with
  `setarch x86_64 -R`, ASan + UBSan g++-11): client ctest and `svkt_stress --seconds=60`, 0
  reports with a frame in `src/` or `include/` (harness-only LSan report in `pure_writer`). The
  one TSan failure of that tree (`slow consumer: Dropped with exact accounting`, 4 of 4) was
  caused by the non-parking attach and passed 3 of 3 under TSan with the second-round core
  patch. **Not rerun on the final tree:** the full TSan / ASan suites.
* Hosted GitHub Actions on 81a8665 (2026-11-20): Windows (MSVC) and Linux (g++, Ninja) passed,
  no test annotated as needing a rerun.
* Not verified at all: the soak (`tests/soak` compile-checked only), VS 2022, the viewer changes by
  hand (headless tests and screenshots only), `svkt_stress` on Windows with the final merged
  tree (the snapshot fixer's own tree: 9 of 10 runs clean, 1 run with 4 holes, item 10).

## 3. Snapshot of the open items and decisions (2026-11-23)

Verbatim from STATUS.md before the rework, closed entries included. STATUS now holds a short form
of each item that is still open; the evidence and the history of each item are here.

### Open items

1. **Round-5 concurrency verification: partly done.** Done in round 6 (2026-11-19/20): an
   adversarial read of the chunk pool, the recording path and the attach / exit code, and a
   re-review of the fixes. No defect in the lock-free hand-off, memory orders, lock policy or
   writer-side accounting; the defects found were in the snapshot (item 10) and the attach path.
   Not done: an adversarial review of `streamer.cpp` and the fiber-metadata code, and the
   contention re-soak (`tests/soak`, 4 constrained CPUs + hogs, 20+ min) of the chunk switch
   and fiber-metadata code. Results of the two 16-minute `svkt_stress` runs of round 5 (TSan and
   ASan, 12 writers + 3 mixed + 4 fiber workers, 100-chunk pool; the logs were in
   `build/r5-verify-concurrency`, which may be deleted, see decision 22): 0 ThreadSanitizer
   warnings, 0 ASan/UBSan reports in the library, the only LSan report is the harness' own
   vector in `pure_writer` (`stress.cpp`); the silent-hole check of item 10 failed in both (TSan
   1 hole, ASan about 13.6k). 2026-11-23 on 5f9f44c (change log): TSan full ctest and 300 s stress 0
   warnings; the 30-minute Windows contention soak (4 CPUs + 4 hogs): drops 0, no stall attributed to
   svkt, handles / threads flat, zones / nesting / Dropped accounting clean; its flows were judged with a
   validator rule found too lax afterwards (change log). Still not done: the
   adversarial review of `streamer.cpp` and the fiber-metadata code, a soak on Linux.
2. closed 2026-11-20: the coroutines example fix (2026-11-17) is confirmed on the hosted Linux
   runner (7 consecutive green runs with `svkt_example_coroutines_flows` in the set), and the
   same post-inside-the-`FiberScope` pattern in `tests/soak/fm_soak.cpp` / `soak_app.cpp`
   (`LegacyConnection`) is fixed the same way. Compile-checked only: not soak-run.
3. **R5-HP-2 residual: burst-after-idle self-recycles.** Writers never wake the polled service,
   so the first poll can come up to 16 ms after a burst starts. The threshold is lower than the
   old "~11 chunks/ms": that figure assumes the headroom is at its cap (pool/16). The peak
   memory is 10 s, so after more than 10 s of low rate the headroom target is 0 and the free
   stack sits at the reserve (16 chunks): bursts above about 1 chunk/ms (~32 MB/s) self-recycle
   for their first 16 ms. Options: a longer peak memory (ten 60 s buckets), a larger default
   reserve, a shorter idle poll cap (16 -> 4 ms). The earlier measurements were biased by the
   CONC-2 bug (item 15). Needs decision 2 / 4.
4. R2 residual: single tries in the backoff window do not register as waiters, so a bulk user
   making a long run of short holds can win most of them. A time-bounded "app in backoff" hint
   for `lock_bulk` is proposed, unimplemented; it needs clear-on-success and measurement with
   `svkt_switch_latency --hold-ms 50 --hogs 4 --cpus 4` after item 15.
5. Thread attach / rename / exit under the pool lock (DESIGN 1.2, 1.3). **5a not closed in the
   default configuration:** the first event of a thread, Fiber create / enter and `new_flow_id`
   still wait with `PoolMutex::lock()` (the HEAD behaviour). A non-parking attach exists as an
   internal opt-in switch (`detail::g_attach_never_waits`); it was made non-default because
   under 16x parallel load whole short-lived threads were lost (test_api 'many short-lived
   threads': 40 of 192 runs) and because records were lost without a Dropped range under TSan
   (see decision 10). `register_thread` / `current_slot` always wait. closed 2026-11-20: **5b**
   (`set_thread_name` spins at most 50 us, then defers the rename to the next chunk switch or the
   thread's exit) and **5c** (thread exit spins at most 50 us, then hands the slot to the next
   pool-lock holder through a lock-free list; the 200000x yield loop and the give-up path that
   leaked the slot are gone). Remaining `lock()` users: thread attach (as above),
   `flush_current_thread` (tests), `atfork_prepare`. After a hand-off, lock-free readers
   (`stats().threads`, snapshot open zones) see the slot Active until the next pool-lock
   acquisition (the service takes one per pass, <= 16 ms).
6. closed 2026-11-20: `BlockSeries` (instants, messages, frame marks, counter samples) now carries
   the ingest epoch in former padding (sizes unchanged, `static_assert`s): tolerance dedupe only
   across epochs, exact copies dropped in any epoch (as for flows). Messages and frame marks keep
   16 bits of the epoch.
7. Producer may lose a FiberEnd (no slot / no chunk: `fiber_meta_lost`; under pool overload also
   mid-demotion or with a younger tier's dropped chunk, DESIGN 1.8 residual 5); cross-thread
   fiber destruction has a small skew residual (0% idle, ~1.3% under heavy WSL contention). The
   fibermeta CI flake (`same_thread_orphans` 1-2 per run on the hosted Windows runner) was
   fixed in c14bf58 by relaxing the test's accounting after overload losses: a test change, not
   a library change. closed 2026-11-20: a static `Fiber` destroyed at DLL detach no longer
   takes `PoolMutex::lock()` (`~Fiber` attaches without ever parking, counts `fiber_meta_lost`),
   covered by a `test_pool` test; a real DLL-detach scenario with a killed lock holder is still
   untested.
8. One tracer per DLL/process image (separate copies of the library in two DLLs are not
   supported); Windows concurrent-save tail latency (a save while the app runs shows in the
   p99.9 of the writer threads on the same cores). Unchanged.
9. macOS untested; no native-Linux hardware numbers (every Linux number so far is from the WSL2
   VM). GitHub Actions (ubuntu-24.04, Ninja, one job each with g++ 13, g++ 14 and clang 18) runs
   the non-integration tests on every push; the Docker image (Ubuntu 24.04, g++ 13.3, g++ 14.2,
   clang 18.1, CMake 3.28, Python 3.12) runs `docker/ci.sh` with any of the three.
10. **Stress harness "silent holes": root cause found and mostly fixed; a residual remains.**
    Not a harness problem: `take_snapshot` over-claimed `TierCoverage`. Fixed 2026-11-20 in three
    steps (DESIGN 1.5): (a) CONC-1: the copies of the threads' writing chunks (taken before tier 0
    is listed) are aged like tier-0 FIFO copies; (b) CIO-R1: those copies are placed by where
    their source chunk is at the listing (recycled, or moved whole into tier 1 with an unchanged
    generation), read under the pool lock; (c) a copy aged into tier k >= 1 is aged again when a
    tier-k copy fails (before, only the tier's own FIFO copies were); copies whose source moved
    whole past tier k are marked stale like recycled ones (reasoning only, no dedicated test).
    Regression tests in `test_tiers.cpp` (3 cases, each fails without its fix: 8, 25 and 39
    over-claims). Evidence: Windows `svkt_stress --seconds=10 --hook` holes=0 in 3 of 3 runs
    (about 500 before) after step (a); after (b) + (c) 9 of 10 runs clean and 1 run with 4 holes
    (level-1 records inside tier-1 coverage, both neighbours from the tier-2 demotion-chunk copy,
    `tier_order_inversions=3`), not root-caused. WSL, merged tree before (b) + (c):
    `--seconds=20 --hook` 57 / 0 / 0 holes in 3 runs (1026-1619 per run before step (a)); the
    pattern of the 57 is the one fixed in (c); WSL on the final tree: 5 of 5 runs `fails=0`. Also
    unexplained and only seen in old WSL logs without `--hook`: about 20% of the old FAIL lines
    had the unaccounted seq always one before the next chunk's first record (possibly the
    harness' drop log). `fiber_orphans` 4-5 per run in the cross-thread fiber test is the
    documented skew residual (item 7). Repro: `svkt_stress --seconds=10 --hook` (tests/stress);
    see decision 26. 2026-11-22, the ctest case "snapshots under concurrent demotion have no
    silent holes" (`test_tiers.cpp`) once in Docker g++ 13 with parallel ctest: 1 of 4806 checked
    snapshots with 64 consecutive Normal records missing (seq 2048899..2049025, `chunks_missed`
    0), not accounted by the loss hook; 0 of 20 reruns alone and 0 of 20 under parallel ctest
    load. Rare, not root-caused; probably the same residual. Again 2026-11-22 (multi-consumer
    branch, a change that cannot reach this test: it runs without the server): Docker g++ 14 under
    three concurrent CI runs, and g++ 13 alone with parallel ctest (7 of 3695 checked snapshots,
    Normal record 112257 missing, `chunks_missed` 0); then 8 of 8 passes alone on master and 8 of 8
    on the branch.
11. closed 2026-11-20: the Python client has no chunk pool and so no `events_dropped_no_chunk`
    counterpart: by design and documented in `python/README.md` ("Shared tiers"); its losses are
    `events_dropped_stream` / Dropped messages and tier discarded / aged_out / `TierCoverage`.
12. **g++ 13 latency observations (Docker, 2026-11-15), partly answered.** Answered 2026-11-20:
    g++ 13.3 does not need `-fno-tree-slp-vectorize` (5 interleaved runs, 'named zone + 2 args'
    min 47.5 ns without vs 47.2 ns with the flag; the line is simply about 47 ns at its best and
    noisy); the `VERSION_LESS 12` gate stays. Still unexplained, not reproduced reliably: (a) the
    R2 test "chunk switch never waits for a descheduled pool-lock holder" failed once in 3 full
    container runs (one emit of 8.76 ms against the 5 ms gate; 30 isolated reruns passed) and
    once in 2026-11-17's container run (10.7 ms), and in 2026-11-21's g++ container runs: 6.30 ms
    in one, and an `svkt_client_pool_tests` failure whose output was not kept in another, both
    while the host was compiling (2 of 3 g++ runs; the clang runs of the same trees passed); and
    7.97 ms in the g++ 13 run of the viewer-settings change (host not compiling; g++ 14 and
    clang 18 runs right after passed; 5 isolated reruns: max 55-154 us); it
    has not failed in the hosted-runner runs;
    (b) `svkt_switch_latency --seconds 20 --hold-ms 50 --hogs 4 --cpus 4 --oncpu`: in the
    container the worst > 1 ms event had 2.3-8.1 ms on-CPU in 4 of 5 runs, on WSL (g++-11, same
    VM, back to back) 28 us, 59 us and 1.35 ms in 3 runs; inside a Hyper-V VM on-CPU time can
    include host preemption (steal time reads 0), so native Linux or a profiler is needed;
    (c) both environments showed 54-99 events > 1 ms per 20 s run against <= 2 at the round-5
    baseline (a noisier host does not explain (b)).
13. **Client clock mapper precision.** `clk::Mapper::to_ns` (`src/client/clock.cpp`) computes
    `double(t) - double(a.ticks)` after an integer base, so raw TSC values above 2^53 (about 34
    days at 3 GHz) lose precision before the subtraction. The reader (`ClockMap`) was fixed to
    keep the base in integers (RD-3); Python is exact. Not fixed.
14. **Reader: live spans ignore the stream level (RD-4, deferred).** A live span counts as full
    detail even when the viewer set a stream level through `SetStreamLevel`, so a later
    connection's `TierCoverage` for that time is discarded. Plan (all in `src/reader`): the
    connection records the applied level (`ConnectionStatus::stream_level`), `Stream::live_spans_`
    carries a level, `on_tier_coverage` keeps pieces inside a filtered span with
    `min_level = min(piece.min_level, L)`; test with a manual source and a test-only level
    setter. See decision 20.
15. **Benchmark numbers need re-measuring.** `reset_slow_path_stats()` underflowed the service's
    switch-rate reading (CONC-2, fixed 2026-11-20), pinning the headroom at pool/16 and the poll
    at 1 ms for about 10 s after every reset. Every benchmark that calls the reset (`svkt_bench`,
    `svkt_switch_latency`, stress throughput and drain-cost harnesses, `test_pool`) ran that
    way, so the self-recycle figures (R5-HP-2 "1500-2650 -> 0", item 3's "0-620 per run") and
    the README / DESIGN numbers derived from them are biased. The README performance numbers are
    also from MSVC 19.38 / g++-11 and not re-measured since 2026-11-15 (the dev compiler is now
    MSVC 19.52); DESIGN 1.3 carries a caveat. Needs an idle machine.
16. closed 2026-11-22: `CounterSeries` `min_value()` / `max_value()` now include evicted samples
    on purpose (the viewer's fixed 0-based plot scale), no longer depending on dirty blocks.
17. **CI and test coverage gaps.** CI covers MSVC, g++ 13 and, since 2026-11-21, g++ 14 and
    clang 18 (clang with libstdc++: the newest one installed, which is libstdc++ 14 in the Docker
    image since g++ 14 is in it, so clang 18 with libstdc++ 13 is no longer run anywhere; the
    hosted g++ 14 job has not run yet, see the change log). Not in CI: clang with
    libc++, clang 14/15 and g++ 11/12 (the macro header was checked with clang 14/15/18 and g++
    11/12/13 by hand, WSL / Docker), and sanitizer builds with clang. CI does not run the
    minimum Python version (`requires-python >= 3.8`; Linux CI is 3.12; Python 3.8 was run only
    locally on Windows, 3.10 was not run in the second fix round). `viewer_selftest` is excluded
    on the hosted Windows runner (no OpenGL; whether Mesa llvmpipe would work there is
    untested). Hosted-run effects of the 2026-11-20 `ci.yml` edits (item 18) are unconfirmed.
18. **Small leftovers** (each a few minutes): the Dockerfile installs `python3-pip`,
    `mesa-utils` and three Wayland packages that nothing uses (GLFW is built X11-only; the
    hosted Linux jobs no longer install them since 2026-11-22); the README Linux apt list is
    shorter than the CI list and untested; the viewer help row 'F / L / G / Z / Esc' says "clear"
    where Esc clears both the range and the selection; README line 412 (roadmap) still says
    "more client languages on top of the C API" (see decision 16); the one library `fprintf` to
    stderr (`server.cpp`, "streaming server not started: ...") is undocumented; a fixture
    `.svkt` under `tests/` would be dropped by `.dockerignore` (add `!tests/**/fixtures/*.svkt`);
    `.vscode/` is not in `.gitignore` on purpose.
19. **Not verified on the final tree** (see "Verification of the final tree" for what ran):
    the full ASan suite after the second fix round (TSan: done 2026-11-23 on 5f9f44c, 0 warnings;
    the 30-minute Windows soak passed 2026-11-23), and by hand in the
    viewer:
    clicking a name in the related list, Z / toolbar / View menu with follow live in a live
    session, the ruler at the deepest zoom-out with a wall-clock axis, tooltips, a live session
    with a real application's trace. Unidentified wall-time or single-assertion failures seen once
    under parallel load, not repeated: test_unit 'ServiceTimer: sub-millisecond waits' (430
    ms against a 120 ms gate), one `svkt_client_pool_tests` run in 38, one `svkt_viewer_tests` run
    in 16.
20. **g++ 13.3 does not compile the `svkt_set_site()` pattern at `-O0`** (found 2026-11-21, not
    caused by a change of ours: the compiler rejects the pattern itself). A
    `get_return_object(std::source_location loc = std::source_location::current())` on a promise,
    as `coro.hpp` documents it, fails with `cc1plus: error: taking address of an immediate
    function 'static consteval std::source_location std::source_location::current(...)'` (no
    line given) for every coroutine of that promise type. Measured with a 15-line file including
    only `svkt/coro.hpp`: g++ 13.3.0 (Ubuntu 24.04) fails at `-O0` and compiles at `-Og`, `-O1`,
    `-O2`; g++ 11.4 and 12.3 (Ubuntu 22.04), g++ 14.2.0 (Ubuntu 24.04, measured 2026-11-21 with
    the same kind of file at `-O0`, `-Og`, `-O1`, `-O2`) and clang 18.1.3 compile at `-O0`. So
    of the versions measured only 13.3 is affected. Not measured: other 13.x releases, g++ 15
    and later, whether a GCC bug report exists, a workaround. CI did not see it because
    every Linux build is Release. Until solved: an application built with g++ 13 at `-O0` has to
    use `-Og` or leave `svkt_set_site()` out of that build.
21. closed 2026-11-23: the Python `test_robustness` lock flake under CPU load was a test race with
    the tracer's server thread (it drains under the tier lock every 0.25 s also with
    `enable_server=False`); `assert_lock_clean` now polls `locked()` for up to 5 s instead of reading
    it at an instant. Linux under load: old 7 of 30 failed, new 0 of 30. See the change log of 2026-11-23.

### Open decisions

Defaults were chosen during development and still awaited confirmation. Each line: what is done
now / the alternative.

1. **Overload behaviour: drop vs wait.** A producer that cannot get trace memory within ~50-100
   us drops the event (accounted: seq gap, `events_dropped_no_chunk`, `Dropped` ranges) and backs
   off 0.2-2 ms, instead of ever waiting for another thread; ~16% drops during a 200 ms
   lock-holder stall in the harness (0.0005-0.01% at saturation). "Never lose, sometimes
   stall": the spin budget and the backoff are the knobs. The thread-attach path is the one
   exception, see decision 10.
2. **Defaults for pool/tier sizes**: tiers 64/16/8 MiB, a reserve of 16 chunks plus a dynamic
   headroom capped at pool/16 taken from tier 0. Too small for a 4-camera high-rate system?
   The headroom cap and the 10 s peak memory drive open item 3.
3. **Fiber-metadata retention**: names / parents / ends are stored in trace memory as a
   FiberEnd record per fiber that recorded anything (64 B per fiber per tier with data;
   ~2-3% / 7% / 11-16% of tiers 0/1/2 at 3100 fibers/s, 5.5% / 20% of tiers 0/1 for tiny
   coroutines; +6 ns per fiber without records, +35-50 ns with); `max_fibers` (4096) bounds only
   alive fibers. Accept, or make FiberEnd optional / sampled?
4. **Service thread is polled, never woken** (1-16 ms adaptive, 62 idle passes/s): no syscall on
   the app path, ~0.6% of a core idle, and open item 3.
5. **API shape**: macros (`SVKT_ZONE...`), `svkt::Fiber` / `FiberScope` / `coro::TracedPromise`,
   levels, `Config` fields, C API. The macros were reworked on 2026-11-22 (decision 33); the rest
   is unchanged; decide after trying it in your application. Round 6 raised the macro-semantics
   questions of decisions 23 and 24.
6. **Coroutine-name retention**: fibers keep names only while a record (or the table) holds
   them; a fiber whose only data aged out of all tiers disappears (by design).
7. **Python parity**: the Python client is a reference / secondary implementation; do you
   need production-grade performance? Parity bugs found in round 6 are fixed (fiber zone
   ownership, Chrome export args, flows before `init`, fork). See also decision 18.
8. **GCC < 12 workaround**: `core.cpp` is compiled with `-fno-tree-slp-vectorize` only for GCC
   < 12 (a 10 ns regression there); measured 2026-11-20 on g++ 13.3 that the flag gives
   nothing. Confirm the gate.
9. **Network exposure**: decided by the maintainer 2026-11-22 (change log): `bind_address` defaults to
   `127.0.0.1`, multicast is opt-in (`discovery_multicast`), SSH tunnels for remote viewing.
10. **Non-parking thread attach as a public option (CA-1).** Default now: the first event waits
    for the pool lock (HEAD behaviour, nothing dropped). The opt-in internal switch
    `detail::g_attach_never_waits` (50 us spin, drop counted in `events_dropped_no_chunk` with no
    seq, backoff 0.2-2 ms, plus one `try_lock` per event inside the backoff window) is not
    exposed. Alternative: make it a `Config` field for applications that prefer a dropped event
    to a rare wait at a thread's first event; measured cost when on: whole short-lived threads
    lost under load and records lost without a Dropped range. With the switch on, the OS thread
    name is never read under the pool lock (two acquisitions: a free-lock probe, then the normal
    path); a cached name in TLS (64 more bytes per thread) is the alternative. Internal choices
    to confirm: `current_slot()` keeps the parking attach (tests rely on it); an exit hand-off
    spins 50 us (not 1 ms) before handing off; `ThreadSlot` grew about 80 bytes; a failed
    implicit attach consumes no seq; a Fiber created inside a backoff window gets parent 0.
11. **Exit / create time stamps.** `t_exit` and `t_create` are always sampled under the pool
    lock, so the streamer's comparison with `hist_start_ticks_` is exact. Consequence: the
    `t_exit` of a handed-off exit is the retire time, at most about one service pass after the
    real exit, shown as the track's end. Alternative: stamp at the real exit and compare close
    sequences instead of times (more code in the streamer).
12. **VIEW-5: Hide idle tracks keeps only the selected zone's row.** The selection's track used to
    keep every depth row it ever used; now it is compacted to the view and keeps the selected
    zone's row (and the rows above it, or its overflow rows), also in the arranged section.
    Alternative: revert (the pieces are listed in the 2026-11-20 change-log entry's viewer line).
13. **Discovery follows `bind_address` (LC-1, PY-R1).** A loopback bind announces on 127.0.0.1
    only, a specific address on that interface only (nothing is sent if it cannot be selected,
    never the default route), `0.0.0.0` on every up interface as before; the Python client does
    the same (a specific IPv6 bind gets only the registry file); an unparsable address means all
    interfaces. Decision: confirm. (The default address is decided: decision 9. Since then the
    rule only applies to producers that set `discovery_multicast`.)
14. **Handshake snapshot rate limit (LC-5, deferred).** Every handshake takes a full-pool
    snapshot synchronously on the server thread with no rate limit: a peer can keep it copying.
    Alternative: limit snapshots per peer / per second. Part of decision 9.
15. **TracedPromise layout padding (API-1).** All TUs sharing a `TracedPromise`-derived type must
    agree on `SVKT_ENABLED` and on the side of `SVKT_MIN_COMPILE_LEVEL` (documented; the application's
    `promise_type` changes base and layout, 192 bytes). Alternative: pad the compiled-out
    `TracedPromiseOff` to the size and alignment of `TracedPromiseBase` (+192 bytes per coroutine
    frame in compiled-out TUs, with a two-TU test).
16. **Shared C library target (API-5).** Only a static library exists; `svkt_c.h`, DESIGN 1.10
    and the README now say so and describe a self-built DLL (`.def`) / `.so`
    (`--whole-archive`, untested recipe). Alternative: an opt-in shared target with an export
    macro and a size-taking `svkt_config_init`.
17. **Install / export rules (API-6, not done).** No `install()` or `find_package(svkt)`;
    include directories are not install-ready. Needed for use as an SDK rather than as a
    subdirectory (`tests/integration/embed`).
18. **Python 3.8 support vs `requires-python >= 3.10` (PY-1, PY-R2, PY-R3).** Now: `>= 3.8` is
    kept and Windows 3.8 / 3.9 report the system-wide clock (a constant QPC offset measured at
    import, error at most about 200 ns, 0 or one QPC period in practice: not exact); the client
    sends `ClockSync` every 100 ms there, retention 600 samples; if the offset cannot be
    measured `clock_domain_id` is `''`. Alternative: raise to `>= 3.10` (3.8 / 3.9 are end of
    life; the offset code becomes dead weight) or add a Windows 3.8 job to CI. A reader-side
    shortcut treating a constant tick-to-monotonic offset as exact was not done. Also open:
    `flow_step(None)` / `flow_end(None)` silently record nothing (alternative: `TypeError`).
19. **`init()` after `shutdown()` (LC-4).** Only `min_level` of the new `Config` is applied;
    server, port, bind address, discovery and save settings keep the values of the first
    successful `init()` (documented in `svkt.hpp`). Alternative: apply the network and save
    fields (copy into a new `Server`) or warn on stderr.
20. **RD-4: stream level in live spans** (open item 14). Needs a choice when a level change takes
    effect on the stream-local timeline; the plan is in the item.
21. **Re-measure benchmarks** (open item 15) on an idle machine, and then update the README and
    DESIGN numbers and `tests/stress/README.md` / `tests/soak/README.md` baselines.
22. **Clean up old build directories and merged branches** (local housekeeping of the
    development machine, outside the repository). The round-5 sanitizer numbers are now in open
    item 1 and section 5.
23. **SVKT_ENABLED=0 macros name their arguments** (in a discarded `if constexpr (false)`
    statement, so nothing is evaluated and `co_await` / `co_yield` in arguments compile). Cost:
    a variable declared only under `#if SVKT_ENABLED` and used in a macro outside that block no
    longer compiles disabled (no such pattern in the repo; before round 6 this gave unused-
    variable warnings, C4189 at `/W4`). Alternative: an opt-out switch (for example
    `SVKT_DISABLED_DROP_ARGS=1`, "expand to nothing"). Also: a zone macro at namespace scope,
    unbraced `if (c) SVKT_ZONE(...);` and two zone macros on one line, which were never valid
    enabled, still do not compile. With the chainable macros (decision 33) the chained calls of a
    disabled zone sit in the never-evaluated operand of a conditional, those of the statement
    macros in a never-taken `else` branch: nothing is evaluated either. With `SVKT_ENABLED=0`, a
    function with internal linkage used only in macros needs `[[maybe_unused]]` on clang
    (documented).
24. **Runtime-filtered macros still evaluate their arguments** (instants, plots, messages,
    flows, and since decision 33 also the chained calls of a zone: when compiled in but filtered
    at run time or before `init()`). Skipping needs an inline runtime gate in the public header
    (exposing the internal `g_gate` atomic) or one more out-of-line call per event. Documented in
    the header and DESIGN 1.1 instead. A zone's chained items are encoded only for an active zone;
    an invocable `.name([&]{ ... })` is called only for an active zone (the replacement of the
    lazy names of the old `SVKT_ZONE_DYN` / `SVKT_ZONE_ARGS`).
25. **Save semantics (LC-2, CIO-R3).** `svkt::save` / `export_chrome_json` are now `noexcept`;
    an exception returns failure and removes only a file this save created (the writer tries
    exclusive creation first; a pre-existing file, a symlink or `/dev/null` is never removed).
    A public save that throws after overwriting an existing file leaves it truncated (as a write
    error always did). Alternative: write to a temp file and rename on success (changes
    behaviour for symlinks, devices, permissions). The registry-file rewrite retry interval is
    250 ms.
26. **Does the residual stress hole block the merge?** One Windows run in 10 still had 4 holes
    (open item 10), and WSL was not rerun. Also accepted by default: conservative ageing at tier
    k >= 1 (a copy aged into tier k whose source was recycled is aged again on any failed tier-k
    copy; under overload a few more records are dropped than strictly necessary, counted in
    `records_aged`, never claimed).
27. **Reader / CLI choices (RD-2, RD-3, CLI-1, CLI-2, OPEN-6).** Saved clock logs are thinned at
    100 us of realtime-offset change (the brief said about 1 ms); a stream with one clock sample
    shows "unsynchronised" after save and reload, as the original did; the reader floors the
    delta instead of truncating (negative extrapolated times may be 1 ns lower); `svkt capture`
    creates the file only when data arrives and leaves an existing file unchanged when nothing
    is received (exit 1; no `.part` and rename); `--help` / `-h` is recognised anywhere after the
    command (a file literally named `--help` cannot be passed; usage goes to stdout); messages
    and frame marks keep 16 epoch bits. Reader tests now use temp names with non-ASCII
    characters on every machine (so every machine covers a non-ASCII `%TEMP%`).
28. **Viewer choices (VIEW-3, VIEW-4, VIEW-6).** A name click in the related list reveals the
    zone without selecting it and does not re-centre a zone already fully in view; the wall-clock
    ruler's largest step is 10^5 days and it skips overlapping labels; "1 hidden" / "1 idle" in
    the fibers header are left as they are (adjectives); the flow panel's "go" buttons still only
    centre the time axis.
29. **CI choices.** Master pushes are no longer cancelled by later pushes (only pull requests
    supersede each other); a test that fails on any attempt gets a `::warning::` annotation,
    also when it fails its rerun (the job fails then anyway). `--repeat until-pass:2` remains.
    Confirm, or limit the retry to the wall-time-gate tests.
30. decided 2026-11-21 (maintainer: "on by default seems good for now"): the creation and await flows
    of `TracedPromise` stay on by default, suspension flows off. Cost for reference: two more
    Flow records per traced coroutine (+50-55 ns of about 295 ns, `fm_cost`) and three per
    `co_await` of a traced coroutine whose awaiter has `svkt_awaited()`; `svkt_flow_create` /
    `svkt_flow_await` switch them off per promise type.
31. **Names of the flow-label macros, and the flow interface as a whole, before publishing.**
    `SVKT_FLOW_BEGIN_N` / `SVKT_FLOW_STEP_N` / `SVKT_FLOW_END_N` and `SVKT_NOTE_WAKE` were added
    2026-11-21 under names nobody is happy with (maintainer: "I don't have a better idea about the
    names. Maybe we can discuss that again at a later time. Maybe we want to rework that
    interface once more before I publish this."). Since decision 33 the point name is an optional
    second argument of the plain macros (`SVKT_FLOW_STEP(id, "hop")`, a string literal); the `_N`
    macros are gone. Still to look at together: a named `note_wake` in the C API, and
    `svkt::coro::note_wake` (function) next to `SVKT_NOTE_WAKE` (macro).
32. decided 2026-11-21 (maintainer: "Default on. All the easily available metrics we get at virtually
    no additional cost should be included in the first step. The set of metrics does not need to
    be the same on windows and linux."): process metrics (DESIGN 1.11) are on by default.
    Chosen without a separate decision, open to change: 100 ms samples at Detail with one per second at
    Important; the `sys.` name prefix with the unit in the name (`sys.mem.rss MiB`, `sys.cpu %`);
    the viewer's "process metrics" header starts collapsed. Not done: the Python client (Linux
    via /proc and `resource.getrusage`, Windows needs ctypes), the library's own counters as
    plots (dropped events per second, pool size next to the resident set).
33. decided 2026-11-22 by the maintainer after the prototype (full migration requested): the SVKT_* macros are the chainable ones (change log 2026-11-22, "the
    chainable macros"). About 60 macros became 17: one zone / instant macro with optional constant
    options (`SVKT_ZONE("x", svkt::Level::Detail, svkt::Color{..})`) and chained `.args()` /
    `.name()` / `.flow_*()` / `.severity()` replace `_L`, `_C`, `_DYN`, `_NAMED_L/_DYN`, `_ARGS`;
    messages take one options argument (`SVKT_MESSAGE(svkt::Severity::Warning, text)`); plots a
    chained runtime name; flows an optional point name. Chosen without asking, open to change:
    `SVKT_ZONE_NAMED` stays the name of the zone variable for late args (256-byte buffer, as before);
    the string budget of 256 bytes per chained call; message severities are constants (run-time:
    C API); `SVKT_THREAD_NAME` removed (`svkt::set_thread_name`); the classes `svkt::Zone` /
    `svkt::ZoneEx` removed. Behaviour changes: a zone begins after its chained arguments are
    evaluated; a level-stripped zone still evaluates them (SVKT_ENABLED=0 does not; stripped
    instants / messages / plots / flows / async zones do not either). Not measured: Debug-build
    and compile-time cost.

## 4. Baselines up to 2026-11-23

Benchmark numbers below are from before the CONC-2 fix and before the dev compiler changed (open
item 15); read them as a baseline of order of magnitude, and re-measure on an idle machine.

`svkt_bench --quick`, 3 runs each, quiet machine, end of round 5 (2026-11-15; Windows MSVC 19.38,
WSL2 g++-11):

| | Windows (MSVC) | WSL2 (g++-11) |
|---|---|---|
| static zone | 22.2 / 23.7 / 23.8 ns | 20.9 / 20.9 / 21.2 ns |
| named zone + 2 args | 42.6 / 48.7 / 49.1 ns | 34.9 / 36.1 / 37.1 ns |
| 4 writers, background demotion: p99.99 | 389 / 699 / 589 ns | 540 / 630 / 680 ns |
| same, max | 259 / 131 / 128 us | 269 / 198 / 487 us |
| events > 1 ms | 0 / 0 / 0 | 0 / 0 / 0 |
| + concurrent save: p99.99 | 1.6 / 1.7 / 1.9 us | 2.4 / 1.9 / 2.6 us |
| 8-thread throughput: dropped events | 575 / 0 / 0 | 0 / 0 / 5218 (accounted) |

Docker g++ 13.3 (2026-11-15): static zone 20.7 ns, named zone + 2 args 47.7 ns, 4 writers with
demotion + concurrent save p99.99 2.3 us, 0 events > 1 ms. 2026-11-20 (g++ 13.3, Docker, noisy
host, 5 interleaved runs, minimum / median ns): static zone 21.9 / 22.3, named zone no args 23.1
/ 24.7, named zone + 2 args 47.5 / 50.2, dyn-named zone + 2 args 58.2 / 59.3, instant 12.2 /
12.6; the same with `-fno-tree-slp-vectorize` is within noise (open item 12). MSVC, 10 interleaved
runs against the pre-round-6 header (API-2 guard): all five single-thread lines within +-1.5 ns,
no consistent change (dyn-named zone + 2 args 52.0 -> 51.3 ns).

After the chainable macros (decision 33, 2026-11-22; one `svkt_bench --quick` run each, Windows MSVC
19.52 with a browser open (~25% load), Docker g++ 13.3 with PERF=1 on an otherwise idle machine):
static zone 24.3 / 22.2 ns, zone + 2 numeric args (chain) 27.9 / 27.2, zone + 1 std::string arg
30.8 / 35.9, `SVKT_ZONE_NAMED` no args 24.5 / 23.0, `SVKT_ZONE_NAMED` + 2 args (in place) 37.2 /
31.5, runtime-named zone + 2 args (chain) 37.1 / 36.2, instant 16.5 / 13.7, instant + 2 numeric
args 19.0 / 16.4, plot 18.5 / 12.9, filtered zone 2.3 / 2.9; 4 writers with background demotion
p99.99 0.89 us (Windows). The old-vs-new comparison with A/A controls is in the change log
(prototype entry).

Sanitizers:

* End of round 5 (2026-11-15, uncommitted tree on top of eee03ce): TSan (g++-12 + gcc-12, full
  ctest) 24/24, 0 reports; ASan + UBSan (full ctest, `LIBGL_ALWAYS_SOFTWARE=1`) 24/24, 0 reports.
  300 s TSan stress of the free stack and closed list (~1.03e9 pop/push operations): 0 warnings.
  The two 16-minute runs: open item 1.
* Round 6, merged tree after the first fix round (2026-11-20, WSL, client + stress only):
  TSan (g++-12, RelWithDebInfo, under `setarch x86_64 -R`): client ctest 8 of 9, 0 TSan
  warnings in `src/` or `include/`; `svkt_stress --seconds=60` (4 CPUs) fails=0, holes=0, 0 TSan
  reports. The failure was `svkt_client_server_tests` 'slow consumer: Dropped with exact
  accounting ...' (`test_server.cpp:827`, 492 records neither received nor dropped), 4 of 4 runs
  under TSan; the cause was the non-parking attach (open item 5): after restoring the waiting
  default it passed 3 of 3 under TSan with 0 warnings, and with the switch forced on it failed 2
  of 2. ASan + UBSan (g++-11): client ctest 9 of 9, 0 reports; `svkt_stress --seconds=60`
  fails=0, rc 1 only from one LeakSanitizer report in the harness (`pure_writer`,
  `stress.cpp:151`, 32.5 MB). Neither run was repeated on the tree after the second fix round
  apart from the 'slow consumer' case.

Stress harness `svkt_stress` (extreme overload by default: 100-chunk pool, all writers at full
speed, 5-10M lost demotions), "silent holes" (open item 10):

* End of round 5: Windows `--seconds=10 --hook` 104-515 holes per run; WSL `--seconds=20`
  1026-1619; round-5 verifier 40-s runs 71-551 holes at HEAD (eee03ce) vs 72-764 with the round-5
  tree (same failures, not a round-5 regression); with a realistic pool (772 chunks) one run was
  clean and one had 57 holes.
* Round 6: Windows `--seconds=10 --hook`, snapshot fix step (a): holes=0 in 3 of 3 runs; final
  snapshot code: 9 of 10 clean, 1 run 4 holes. WSL (merged tree after the first fix round,
  `--seconds=20 --hook`, g++-11 Release, 4 CPUs): 57 / 0 / 0 holes. WSL was not rerun on the
  final tree.

Soak (`tests/soak/README.md`): round-4 `soak_app` 30 min, saves every 180 s (Windows): RSS 102 ->
108 MB, 0 drops, fiber names 99.97-99.99% named, TrackEnd 99.67-100% (the rest alive); round-5
`fm_soak` 60 s, 3130 fibers/s, default tiers: named 99.97-99.99% (Windows), 99.9% (WSL), 0
misattributed, TrackEnd 100% of dead fibers; round-5 smoke `driver.py --minutes 1.5` on Windows:
0 problems. Not re-run since round 5 (the soak harness sources changed in round 6 and were
compile-checked only): the first thing to do after real-world use.

Test environments, end of round 5: Windows MSVC 2022 Release full tree 0 warnings, ctest 25/25;
WSL g++-11 Release ctest 24/24 and `docker/ci.sh` rc 0 (105 Python tests, viewer selftest PASS);
Python 105 tests OK on Windows 3.11 and WSL 3.10. Round 6, merged tree before the second fix round
(verified on Windows: ctest 26/26 and Python 112 tests; Python 112 OK also on 3.8.10 and 3.10.2
on Windows and 3.10.12 in WSL for the fork test; Docker CI: build warning-clean outside `_deps`
and 24 of 25 tests passed, the failure being `reader_cli_smoke`, since fixed, see the change
log).

## 5. Hosted CI timing history

Timing (private repo: 2-core runners): before 2026-11-22 a run took 12-13 min (Windows build
8.5-9 min with the VS generator, ctest ~3 min serial on every job); run 45025373129 (0301158,
faster stress tests, still serial, no cache) 9.3 min, Windows ctest 165 s of which 81 s
`svkt_client_fibermeta_tests`: its "concurrent SVKT_FIBER_ZONE" case spun three threads in
lockstep without yielding (175 s pinned to 2 cores locally, 0.3 s since it yields after 4096
spins). The client tests pinned to 2 cores locally: 59 s serial, 31 s `-j 2`, 37 s `-j 4`;
`svkt_client_server_tests` (~28 s, protocol deadlines) is the longest. With ccache, parallel
ctest and the yielding fibermeta case (branch `gh-ci-speed`, 2026-11-22): cold cache, run
45029239485, 11.4 min (Windows build 572 s with Ninja, no faster than the VS generator on 2
cores; Linux builds 209-319 s; ctest 54-64 s per job); warm cache, run 45030276323, **2.0 min**
(114 / 114 ccache hits in every job, builds 3-12 s, ctest 51-57 s, no test rerun).
History: run 44187652950 (2026-11-17) failed on Windows in the reader backpressure test
(`test_connection.cpp:309`, fixed in 13b3e14) and in `viewer_selftest` (excluded since);
fibermeta (`test_fibermeta.cpp:652`) failed its first attempt in runs 44254716270 and
44376723083 (green only through the rerun) and twice in 44384909165 (2026-11-18), fixed by
c14bf58; the test takes 82-124 s on the hosted Windows runner (the slowest); two master runs
were cancelled by quick follow-up pushes (fixed in the uncommitted `ci.yml`: cancel only on pull
requests); since c14bf58 every run is green (7 green Linux runs in a row at 26fdaca).

## 6. Change log, newest first

The entries from "ASan + UBSan run" up to "Python client: an empty `bind_address`" are the fixes of the
pre-release review (section 1). Each fix commit was built and tested on Windows (MSVC 19.52, Release) on its own
(some also had WSL compile checks, named in their entries), none in Docker and none with the perf gates: the three
Linux compilers, g++ 13 Debug, ASan + UBSan and the perf gates on the merged tree are the verification of the final
tree (STATUS "State").

### 2026-12-02: optional consumer authentication (PROTOCOL 3.3, minor revision 4, C API 5; STATUS item 34, decision 45)

- Why: loopback is not private (other users of the producer's machine, every local user of a consumer machine
  while a tunnel's local end is open), and any peer that sent 8 valid bytes got Hello, the whole history, a
  consumer slot and a pool snapshot. A producer can now require a password (fixed pair or callback), a token
  (fixed or callback) or an Ed25519 key (OpenSSH public keys; the consumer signs `"SVKT-AUTH-ED25519-1\0" ·
  producer nonce · consumer nonce`). Off by default: then every byte is as before except `Hello.minor_revision
  = 4`. Designed in one document (threat model, wire format, crypto, API, tests, work packages), revised after a
  security / protocol review and an integration / API review, then built in parallel packages (shared crypto and
  protocol; C++ producer; Python; reader and CLI; viewer; docs; integration).
- Protocol: `AuthRequest` (0x11: 32-byte nonce, offered method ids), `AuthResponse` (0x85: method, then user +
  password / token / public key + consumer nonce + signature), Error codes 4 `AuthRequired`, 5 `AuthFailed`, 6
  `AuthUnavailable`; consumer rule "nothing before the producer's first message" (old consumers ping at once,
  which is how a producer recognises them and answers `AuthRequired` "this consumer is too old ..."). PROTOCOL
  3, 3.1, new 3.3, 4, 6, 10; `protocol.hpp` / `_proto.py` also define `kAuthContext` (20 bytes with the 0x00),
  `kAuthContextSize` and `kAuthSignedMessageSize` = 84.
- Crypto: Monocypher 4.0.2 vendored unmodified in `third_party/monocypher`, compiled as C++ in namespace
  `svkt_mc` into both libraries; `src/common/svkt/auth.{hpp,cpp}` (CSPRNG, SHA-512 digests, constant-time
  compare, wipe, strict UTF-8, Ed25519 verify / sign / key check, OpenSSH key lines, `authorized_keys` grammar,
  non-blocking small-file reader, strict base64). The archive's SHA-512 and BLAKE2b equal the checksums published
  next to it, and the four sources equal GitHub's tag `4.0.2` except the version line the release script fills in;
  the facts the design relies on (cofactored verification, `S >= L` refused, non-canonical encodings accepted,
  `crypto_ed25519_key_pair` wipes its seed, the namespace macro) were checked in the vendored source
  (`third_party/monocypher/README.md`). Shared edge vectors `tests/common/ed25519_vectors.txt` (67 cases: 35
  verify, 25 key checks, 6 signatures, the golden 84-byte message; RFC 8032 7.1 vectors, bit flips, `S + L`, high bits, small-order `R`, identity `R` canonical and not, `R` and `A` with x = 0 and the sign bit set (PROTOCOL 3.3 decoding rule), undecodable
  points, the all-zero key, the 8 small-order points and their other encodings) from a stdlib-only generator
  written from RFC 8032 5.1 that reproduces the five RFC vectors; Monocypher gives every expected verdict, and the
  pure-Python verifier agrees on every line. New ctests `svkt_third_party_hashes`, `svkt_client_auth_crypto_tests`
  (19), `svkt_link_both_client_first` / `_reader_first`; `docker/ci.sh` checks that `libsvkt.a` and
  `libsvkt_reader.a` define no unmangled `crypto_` symbol (60 `svkt_mc` symbols each; on Windows `dumpbin` showed
  the same). Release: licence expression `MIT AND Zlib AND Apache-2.0 AND BSD-2-Clause`, README_binaries and
  THIRD_PARTY_NOTICES list Monocypher; the binaries workflow also runs for `third_party/**` and `src/common/**`.
- C++ producer (`server.cpp`): pending table (8; eviction by least progress, never a `Queued` entry), 2 per source
  on a non-loopback bind, 16 KiB input cap, 10 s deadline, per-method throttle buckets, the `svkt-auth` worker
  with a cancellable FIFO, admission through the slot / replace / Busy logic after the verdict, digests instead of
  fixed credentials, fail-closed configuration (`validate_auth`), lifecycle of the third thread, `ServerDetails`
  counters and test hooks (DESIGN 1.7 "Authentication"). Public: `svkt::AuthConfig` (`Config::auth`),
  `Stats::auth_failures`; C API 5 (`svkt_config.auth_*` after `reserved0` without tail padding, callback typedefs,
  `svkt_stats.auth_failures`). Examples: `--auth-token T`, `--auth-password USER:PASS`, `--auth-keys FILE` in
  `example_common.hpp`. New binaries `svkt_client_auth_tests` (21), `_callback_tests` (6), `_config_tests` (4);
  `test_dll_exit.cpp` gained the modes `exitjob` / `freejob` (a check running at process exit / at shutdown before
  `FreeLibrary`), because the DLL plugin now enables a token callback.
- Python (`_auth.py`, `_ed25519.py`, `_server.py`): the same state machine, worker and throttle; pure-Python
  verification; options `auth_*` of `init()`; `stats()["auth_failures"]`; test consumer `Consumer(auth=...)` and
  an OpenSSH key writer in `tests/helpers.py`; 53 new tests (`test_ed25519.py`, `test_auth.py`, decoder and
  protocol constants). Example flags in `asyncio_example.py` and `wsgi_server.py`.
- Reader and CLI: decoder messages and handlers, `AuthOptions` / `AuthStatus`, method order key > token > password
  with one reconnect per remaining method (also through an ssh tunnel), the cleartext rule, pings only after
  Hello, the OpenSSH private key loader (`keys.cpp`), `config_directory()`, `SVKT_AUTH_*`; `svkt capture`
  options `--auth-user`, `--auth-password-stdin`, `--auth-token-stdin`, `--auth-key`, `--auth-method`,
  `--auth-allow-cleartext`, batches dropped until Hello (a refused capture leaves an existing output file alone). The
  former `MockProducer` of `test_connection.cpp` moved to `tests/reader/mock_producer.hpp` with authentication
  modes (also used by the viewer tests); new `test_connection_auth.cpp` (12), `test_keys.cpp` (5, including keys
  written by the real `ssh-keygen`), key file writer `key_files.hpp`, decoder (3), hardening (1) and CLI (3) tests.
- Viewer: the credentials window (`auth_prompt.{hpp,cpp}`), credentials per endpoint in memory, the setting
  `auth_key_file`, `--auth-user`, `--auth-key`, `--auth-prompt`, the session row's *Credentials...* item and the
  "authenticated (<method>)" tooltip; the settings path through `reader::config_directory()` (unchanged path,
  test). 8 new or changed tests, run against the reader's `MockProducer` with real authentication.
- Decisions (design 10, taken as recommended; STATUS decision 45): D1 vendor Monocypher 4.0.2 in its own namespace
  (TweetNaCl: about ten times slower; libsodium / OpenSSL: a linked library, not allowed for the release binaries;
  an own implementation; or no key method); D2 checks on a thread of their own (inline: the application's
  callback on the streaming path; on the save worker: a login would wait behind a save); D3 no discovery mark; D4
  `~/.ssh/id_ed25519` only when named (a default would sign for any producer that asks, a fake one included); D5
  no ssh-agent, no passphrase-protected key files; D6 the viewer keeps passwords and tokens in memory only; D7 no
  exemption for loopback peers (tunnelled consumers and other local users are loopback peers too); D8 one bucket
  per method (5, then 1/s), no per-peer budget (behind a tunnel every peer is 127.0.0.1), keys that are not
  allowed cost nothing, 2 pending per source on a network bind; D9 a fixed `token` besides the callback; D10
  `RtlGenRandom` (advapi32, already linked) rather than `BCryptGenRandom` (`bcrypt.lib` on every link line); D11
  no `svkt keygen`; D12 the producer port is not in the signed message (it would break `ssh -L` with another local
  port, container mappings and NAT); D13 password / token not sent to a non-loopback peer without the user's
  consent.
- Deviations from the design, kept (the code is described in DESIGN): both producers read the keys file only for a
  key that is not among the configured ones (Python read it at every attempt until the review fixes); input
  above 16 KiB before the verdict closes silently, like a bad magic; a verdict that arrives after its deadline is
  counted in `auth_timeouts` and answered `AuthUnavailable`; `Stats::auth_failures` is process-global (keeps
  counting across server restarts); a C-only configuration error drops the auth settings and starts no server,
  with the same stderr line; the C API tests that need a process of their own re-run the test executable as a
  child (no CMake change); `svkt_test::Consumer` gained `ping_before_hello` (default true; the auth tests turn it
  off). Python: at most 16 refused connections flush their Error at once (`MAX_AUTH_CLOSING`, as the C++ linger
  cap); test settings `auth_pending_per_source` and `auth_check_delay_s`; a callback allows on a truthy result;
  the no-header phase keeps the 5 s handshake timeout (C++: the 10 s auth deadline); the test decoder is strict
  about `AuthRequest`. Reader: `parse_private_key` (the loader on text, for fuzzing) and `environment_utf8` are
  public; the extra loader message "does not exist"; `Busy` after an accepted response counts as `Accepted`,
  `AuthFailed` / `AuthUnavailable` after our response end in `Failed`, `AuthRequired` leaves the outcome as it
  was and ends `Closed`; a malformed `AuthRequest` fails the connection. Viewer: environment and command-line
  credentials go to `--connect` endpoints only and prefill the window elsewhere (design 5.6 and 7.6 read
  together); on `Unavailable` the window opens by itself only for a session started from the window; the
  secret fields have no undo (ImGui's undo buffer cannot be wiped); *Credentials...* only for a session that
  has ended; `--auth-prompt` for screenshot runs; a key-file field in *View > Settings*. `base64_decode` also
  refuses non-zero padding bits; `parse_public_key_line` ignores blanks and CR/LF around the line.
- Measurements (this PC, Ryzen 5 3600, Windows 11): one Ed25519 verification in C++ (Monocypher,
  `crypto_ed25519_check` over the 84-byte message, MSVC 19.52 Release, best of 3 x 200) 128-129 us in two runs
  (design estimate 0.1-0.3 ms; `AuthCrypto.VerifyCost` prints it); in Python (best of 3 x 20) 4.1 ms (3.11.5),
  4.2 ms (3.8.10), 4.1 ms (3.10, WSL). Compile time of a translation unit that includes only `svkt.hpp`, with and
  without `#include <functional>` (15 runs alternating, the machine not idle): MSVC 19.52 `/O2` min / median
  540 / 549 ms without, 603 / 625 ms with (+65-75 ms, 12-14 %; the real new header 614 / 635 ms); g++ 13.3 `-O2`
  373 / 386 ms without, 451 / 456 ms with (+70-78 ms, about 20 %); `<functional>` alone 424 ms (MSVC), 251 ms
  (g++). Binary size, MSVC 19.52 Release, the standing master build of 2026-12-01 against the component builds of
  this change (all authentication code, not Monocypher alone): `svkt.exe` 801 792 -> 873 472 bytes (+70.0 KiB),
  `svkt_example_cv_pipeline.exe` 539 648 -> 616 960 (+75.5 KiB), `svkt_viewer.exe` 2 485 760 -> 2 575 360
  (+87.5 KiB).
- Old consumer against a new producer, by hand: the 0.1.1 `svkt.exe capture` against a Python producer with a
  token exited 1 after 0.03 s with `no data (producer error: authentication required (token): this consumer is
  too old to authenticate ...)`; the C++ example `svkt_example_cv_pipeline --auth-token` answered a raw-socket
  client with the right token with `AuthRequest` (methods 2, 3) then Hello, a wrong one with Error 5. Viewer
  screenshots of the window against `svkt_example_commands` with all three methods (first prompt, refused token,
  accepted tooltip, key-file tooltip).
- Verified, per component build (Windows MSVC 19.52 Release, warning-clean outside `_deps`): shared crypto, full
  tree ctest 39/39; producer 29/29 (one load-sensitive metrics check failed once under `-j 8`, passed alone and in
  the next run, STATUS 19); reader 3/3 ctest entries, `svkt_reader_tests` 215 passed + 1 skipped (the
  non-loopback cleartext test, which raises a Windows Firewall prompt) with 6 shuffle seeds; viewer 4/4, 94 tests
  with 3 seeds; each new test alone. Docker g++ 13 and clang 18: the shared crypto tree in full (`docker/ci.sh`,
  cppcheck 0, clang-tidy 18 0 findings in 126 s, ctest 39/39, Python 166; the run first stopped on two
  `-Wswitch` warnings in the reader's decoder for the new message types, which the reader changes handle since;
  not yet compiled with g++ / clang) and the producer
  components with examples (ctest 28/28 each; g++ found one `-Wdangling-else` in a new test, fixed). Python 219
  tests: 3.11 and 3.8 (Windows, skipped 6 / 7), 3.10 (WSL, skipped 4). Mutation checks: removing the admission
  `last_rx` reset, the refund for a non-member key, the eviction order, the ImGui text wipe, or the "command-line
  endpoints only" rule each made a test fail. Not run: STATUS "State" (the integration pass).
- Review fixes (2026-12-02, per component; each new test failed against the code before its fix):
  - C++ producer: a job cancelled from the middle of the queue no longer leaves credentials in freed memory
    (`AuthJob` move assignment wipes its own strings before taking the other's, for `deque::erase`); an exception
    while a newcomer enters the pending table closes only the newcomer (`accept_all` catches around
    `accept_pending`, which allocates the 16 KiB input buffer before any eviction; test
    `AuthTest.AcceptExceptionClosesOnlyTheNewcomer`, hook `throw_in_auth_accept`; before, every consumer was
    dropped); the fixed credentials are wiped before `init()` returns, also when it fails (`server_prepare()` builds
    the setup right after the Global is published, `free_global()` calls `wipe_fixed_credentials`), and an
    allocation failure while the setup is built is kept as an error, so a retry cannot start a server without
    authentication (new binary `svkt_client_auth_setup_tests`, hook `throw_in_auth_setup`); `g_auth_error` is a
    `char[256]` (no static destructor). `AuthCallback.ErrorTextsWithTwoMethods` checks that the too-old text names
    only the offered methods. STATUS 34 (g) closed: `svkt_example_multi_process` passes `--auth-token`,
    `--auth-password` and `--auth-keys` on to its child processes (smoke run: `svkt capture` of a child without
    the token got "the producer requires authentication (token)"). `cv_pipeline` prints `auth_failures N` at exit,
    and the integration scenario `auth_cpp` checks the 6 refusals as `auth_python` does.
  - Shared code: `auth::file_has_key` (the C++ counterpart of Python's lookup: a string compare per line, one
    usability check on a match; equivalence with `parse_public_keys` on 2000 generated texts, and a cost test: one
    scan of an 800-key 64 KiB file 32-80 us against about 39 ms for the parse). STATUS 34 (i) closed: the C++
    producer's `check_job` looks a key up in the keys file with it instead of parsing every key at each attempt
    that is not a configured key (such attempts are refunded, so the parse was an unthrottled CPU sink); test
    `AuthTest.LargeKeysFileNonMemberIsRefundedAndRefused` (700 valid keys, 6 non-member attempts on a budget of 2:
    all `AuthFailed`, none throttled, the last key of the file still gets in), which passes with the full parse
    too, so the cost has a perf gate of its own: `AuthPerf.NonMemberKeyAttemptsAgainstALargeKeysFileAreCheap`
    (entry `svkt_client_auth_tests_perf`) compares the median time from the AuthResponse to the refusal against the
    usual and the 700-key file, alternately (the verdict is polled at the stream interval, which Windows rounds up
    to its 15.6 ms tick), and needs the difference under 5 ms: -0.4 to +0.1 ms on the Windows PC, 31-32 ms with
    the full parse put back for one scratch build. Seven new verify vectors pin that x = 0 with the sign bit set decodes as x = 0 (a mutated
    verifier that refuses them now fails 6 lines).
  - Python producer: membership in the keys file by `file_has_key` (698-line 64 KiB file: 212 ms per not-member
    attempt before, well under 5 ms after), and the file is not read for a configured key; a callback raising a
    `BaseException` (`SystemExit`, `KeyboardInterrupt`) no longer ends the worker; a verdict collected after the
    deadline is dropped (answered `AuthUnavailable` by the deadline check, as in C++); the tests compare with
    literal Error texts and check that each occurs in `server.cpp`.
  - Reader: a key file path that is not UTF-8 no longer throws on the network thread (Windows: "key file <path>
    cannot be read (...)"); any exception there fails the connection ("internal error: ..."); `AuthFailed` /
    `AuthUnavailable` count as a verdict only before Hello on a connection that sent a response, an `AuthRequest`
    that comes with an Error is not answered, queued requests go out only after Hello; the password, token and
    key seed are wiped when the session ends; `AuthStatus::credential_unusable`. Before a password or token goes
    through an `ssh://` tunnel, the process serving its local port must belong to this user
    (`net::local_peer_owner`: Linux /proc/net/tcp uid, Windows `GetExtendedTcpTable` pid and token SID): during
    the ssh login another local user could listen on that port. It is checked only right before a password or
    token would go through the tunnel, never for a connection that sends neither; on Linux only a row with a
    non-zero inode decides (a connection still in the listener's accept queue shows uid 0 and inode 0 before
    Linux 6.17: a non-root user got "another user" and root "own" for any listener). The key loader accepts
    padding of any length as OpenSSH does (a whole extra block was refused), its passphrase advice names the
    default key path instead of the user's file (which could be their ssh identity), also when that file is the
    default one (without `-f`, ssh-keygen would offer `~/.ssh/id_ed25519`), and it does not throw for a path that
    is not UTF-8. Tests play the tunnel's owner (another user's, unknown) through `net::peer_owner_hook`.
  - Viewer: a stored password or token goes by itself only to the producer instance it was entered for (the
    prompt's discovery row, bound when confirmed) or that accepted it, as far as the discovery and remote-listing
    rows show (else the prompt asks, prefilled, "Not the process these credentials were given to"); confirmed
    without a row, it goes to no further connection until a Hello accepted it (before, a session that ended
    `Unavailable`, timed out or `Busy` left the entry unbound, and the next process on that address got it
    without a prompt), and the prompt then says "Not accepted yet"; with rows of two instances on the endpoint (a
    restarted producer's stale row next to the new one) a confirm binds to neither, as without a row (bound to
    the prompt's row, the other row held the token back: the confirm sent nothing and the prompt came back); a
    row that appears after the Hello binds it too; the prompt shows in red why a credential that was set cannot be used; on
    `Refused` only the tried secret is dropped.
  - Checked: Windows MSVC 19.52 Release, warning-clean; producer ctest 30/30, reader and viewer ctest green (viewer
    96 tests), crypto 21, new tests shuffled (3 seeds) and alone; clang-tidy 22 on the producer files (one new
    finding, a `NOLINT` with its reason); Python 226 tests (6 skipped). The reader's Linux tunnel-owner code was
    syntax-checked with g++ 11 and probed in WSL (own listener: Own; root's: Other). Not run: cppcheck, clang-tidy
    18, the Docker compilers.
- Integration pass of the final tree (2026-12-02, STATUS 34 (e) closed):
  - Windows MSVC 19.52, full tree in one build: warning-clean, ctest 46/46 (with `integration_auth_cpp`,
    `integration_auth_python`, `integration_auth_cli_mixed`: the C++ reader against both producers per method, a
    refused key followed by the password, wrong credentials, and `svkt capture` with the `SVKT_AUTH_*` variables),
    new gtest binaries shuffled; perf ctest 6/6 (incl. the new `AuthPerf` gate: a non-member key against a
    700-key file costs < 5 ms more than against a 2-line one; the old full parse cost 31-32 ms) on an idle
    machine. Python 226 tests on 3.10 and 3.8.
  - Docker g++ 13 (cppcheck: one `uninitvar` on the `AuthRequest` methods array, a false positive, fixed by
    zero-initialising it; then 0), g++ 14, g++ 15, clang 18 (clang-tidy 18: 0): warning-clean, ctest 46/46,
    Python 226 (3.12), vendored-crypto symbol check; `PERF=1` g++ 13: perf entries 6/6. The reader tests had not
    been compiled with g++ before the second fix round: `MockProducer`'s `Auth auth = {}` default argument hits
    GCC bug 96645 (a delegating constructor instead).
  - ASan + UBSan: a signed overflow in the integration checker's summary of an empty model (a refused
    authentication; `print_summary`, now guarded) failed `integration_auth_cpp` / `_python`; the driver then
    killed the producer before the still-running captures, so one capture reported "closed by producer" with a
    short stream (the cleanup now ends the captures first). After the fix `-R integration_auth` 45/45 serial and
    the auth unit and integration tests 40/40 in parallel, repeated; Windows 20 rounds green.
  - `svkt-ssh-e2e` through a real sshd (WSL, Windows OpenSSH client): no authentication, a token through
    `ssh://` without `--auth-allow-cleartext`, a key, and a wrong token refused (`authentication failed (token)`,
    exit 1).
  - Not run: MSVC 19.38, the release build check, the non-loopback cleartext test on Windows (it runs on Linux).

### 2026-12-01: version 0.1.1 (first release with binaries; STATUS item 33)

- Version 0.1.1 in `CMakeLists.txt`, `include/svkt/version.h`, `python/pyproject.toml`, `python/svkt/_core.py` and
  STATUS. A first tag `v0.1.1` on the merge commit of the prebuilt-binaries pull request (c020b30), whose version
  numbers were still 0.1.0, failed the release workflow's first check ("tag v0.1.1, but python/pyproject.toml has
  version 0.1.0"); the binaries jobs passed, nothing was uploaded and no draft release was made. The tag was
  deleted and set again on this commit.
- CONTRIBUTING "Releasing": the version commit as its own step with the four files and a `git grep` that shows
  them before tagging, and what to do with a tag whose run failed before the upload (delete it, tag again with the
  same version) versus after (a new patch version).
- `CHANGELOG.md` (new, linked from the README): per release the version, the date and only the main changes, one
  line each; this file keeps the details. The version commit adds a section, the GitHub release notes start
  with it (CONTRIBUTING "Releasing").
- Before: PR #1's hosted runs were green, "Binaries" 4/4 (first run on hosted runners: static Windows build,
  manylinux_2_28, packages on Ubuntu 22.04 / 24.04) and CI 13/13; CI on master 0ca1f8f 13/13, the first hosted run of
  the jobs added on 2026-11-29 (clang-tidy 18, cppcheck, g++ 15, g++ Debug).

### 2026-12-01: g++ 13 run of the final tree; doc leftovers of the loopback announcement change

- The Docker g++ 13 run of the final tree (ba9f98d), which the memory reaper had stopped, ran alone: warning-clean,
  cppcheck 0 findings, ctest 34/34 with `bench_report_tests` (its first run on Linux), Python 166, `CI OK`. The
  clang 18 run listed for the final tree had 33 tests: it was a tree without the bench test. Also on that tree
  (Windows): Python 166 tests and the 5 `bench_report.py` tests.
- Doc leftovers of "no announcement for a producer on another loopback address": the comment of
  `registry_for_bind` (`src/client/discovery.hpp`) and DESIGN.md's server paragraph still said such a producer is
  found by multicast / announces on loopback. No code change.

### 2026-12-01: tests of `bench/bench_report.py` (STATUS 9 (e))

- `bench/test_bench_report.py` (stdlib `unittest`, Python >= 3.8; ctest entry `bench_report_tests` when the build
  has tests and finds Python 3.8+, so it runs in the Docker and hosted CI jobs): the tables of
  `docs/PERFORMANCE.md` are exactly what `report` renders from `bench/results` (a hand edit or a result file added
  without regenerating fails it); `--into` keeps the hand-written part and refuses a file without the marker line;
  `merge` of single `svkt_bench --json` documents (label, note, the cost row's median and range); a label that is
  not a plain file name and a result file of another schema are refused. `run` is not covered (it needs
  `svkt_bench` and an idle machine).
- Verified: Windows Python 3.11 and 3.8, the ctest entry (MSVC 19.52 build).

### 2026-12-01: reader files never inherited; C1 controls end one-line viewer text

- STATUS 32 (b): `open_file_utf8` (reader) opened files inheritable for every caller: the file reader and writer
  (also the viewer's saves), the Chrome export, the CLI's capture / convert files and the viewer's PNG writer. The
  viewer starts ssh and the CLI child programs while such files are open; an inherited Windows handle keeps a file
  locked after the reader closed it. The helper now adds 'N' (Windows) / 'e' (O_CLOEXEC) to every mode that lacks
  it. The client's `fopen_utf8` needed no change: its only caller, the save, passes those flags already. Test
  `Export.FilesTheReaderOpensAreNeverInheritedByAChildProcess` (the handle's / descriptor's flag for "wb", "rb",
  "ab" and a mode that has the flag already).
- STATUS 31 (c): the viewer's `one_line` (single-line timeline text) stopped at C0 controls and DEL; it now also
  stops at UTF-8 encoded C1 controls (U+0080..U+009F), which the CLI already prints as '?'. Cases added to the
  `one_line` test (NEL, CSI, U+00A0 kept, a lone lead byte at the end kept).
- Also run on that tree (Windows, quiet machine): `svkt_stress --seconds=10 --hook` 10 runs, 0 with holes (STATUS
  10); `fm_soak` 60 s on CPUs 0-3: 3146 fibers/s, named 99.991% (worst file 99.97%), mismatched 0, TrackEnd for
  100% of 540785 dead fibers, `fiber_meta_lost` 0, dropped 0.
- Verified: Windows (MSVC 19.52) build warning-clean, ctest 34/34.

### 2026-12-01: Linux contention soak; STATUS 1 (concurrency verification leftovers) closed

- The 30-minute soak (`driver.py`, CPUs 0-3 + 4 busy-loop hogs) on Linux for the first time (WSL2 Ubuntu 22.04,
  g++ 12, Release), judged by the FIFO validator: no `PROBLEM:`, 37 captures and saves valid, drops 0. Numbers in
  STATUS "State" and `tests/soak/README.md`. Compared with Windows the same day: more app calls > 1 ms (49 vs 1),
  all with an involuntary context switch and ~10 us on the CPU, 6 of them in the uninstrumented baseline calls,
  none with a chunk switch: the Linux scheduler under the hogs, not svkt; the longest chunk switch was 4.0 ms
  (Windows 945 us; the switch path's own wall time, preemption included).
- STATUS 1 closed: everything it listed has run on the 2026-12-01 tree (TSan with `svkt_stress`, the Windows soak
  judged by the FIFO validator, the Linux soak; the adversarial reads were done before, HISTORY 1).
- `soak_app.cpp`: the cycle calibration variable is Windows-only (g++ 12 warned `-Wunused-variable` on Linux; the
  soak is not in the Docker CI build).

### 2026-12-01: verification of the tree after the 2026-12-01 fixes

- Results in STATUS "State" ("Checks of the 2026-12-01 tree"): Windows MSVC 19.52 and 19.38, the perf gates on
  Windows and Linux (first runs with `SVKT_PERF_GATES=1` of the gates added 2026-11-29), four Linux compilers,
  ASan + UBSan, TSan with `svkt_stress`, the 30-minute Windows soak judged by the FIFO validator (STATUS 1).
- Hosted CI: all 13 jobs green on 86a50fe and e0b4d8d (STATUS 17: the jobs added 2026-11-29 ran there for the
  first time; cold 14 min, warm 5 min).
- Claude Code's memory reaper stopped three jobs running at once (the g++ 13 Debug rerun, a final clang 18 run, a
  Windows Debug build and its ctest) at ~4 GB free RAM; they were not restarted. Later a single g++ 13 run of the
  final tree was stopped too (Docker Desktop's image scanner took 4 GB after the image rebuild); the final tree ran
  on Windows (MSVC 19.52) and in a clang 18 run (STATUS "State").
- The sanitize skill's expected count of `-Wtsan` notes is 13 now (one more inlined call site of the seqlock
  helpers in `core.cpp`; the fences themselves are unchanged since 2026-11-15).

### 2026-12-01: MSVC 19.38 builds again; reader hang guards scaled for Debug builds

- The first VS 2022 (MSVC 19.38) build since 2026-11-24 failed: `range_statistics` names a `constexpr` local of
  the function in a local class's default member initializer (`kEmptyKey`), which 19.38 refuses (19.52 accepts
  it); it is `static constexpr` now. It also warned C4127 (constant condition) in the public header `svkt.hpp`
  (`lit_view` / `lit_size` with a literal of length 0), which an application building with `/W4` on VS 2022
  would see: `if constexpr` now. No change in behaviour or generated code.
- The Docker g++ 13 Debug run (next to an ASan run and the VS 2022 build) failed the hang guard of
  `Hardening.HellosOfEverNewInstancesCannotCreateUnboundedStreamsInOneSource` (5.5 s against 5 s; 0.67 s in
  Release on Windows; the quadratic code it guards against took ~20 s). The same guards missed under load in
  optimized builds before (2026-11-29). `test_hardening.cpp` now measures its guards scaled to an optimized build
  (wall time / 4 in unoptimized or sanitizer builds, `svkt_test::kUnoptimized` next to `kSanitized` in
  `tests/client/perf_gate.hpp`); the Release limits are unchanged.
- Verified: MSVC 19.38 (VS 2022) Release build warning-clean outside `_deps`, ctest 34/34; MSVC 19.52 rebuilt
  warning-clean; `Hardening.*` 23/23 with both.

### 2026-12-01: reader range queries at the timeline ends (`Stream::local_range`, STATUS 30 (d))

- The severity queries were fixed on 2026-11-29 for streams mapped beyond an end of the timeline (all their items
  at INT64_MIN or INT64_MAX there; `to_local(INT64_MAX)` lies before them). The other range queries still
  converted their range with `to_local` of both bounds: `flows_in_range` and `range_statistics` (also its
  `contained_only` and `clip`) missed such streams' items, so did the viewer's Statistics job (its scan for a
  partial range, and its clip gave those zones duration 0) and the CLI's `info --bench` window sweep (benchmark
  output only). The exact conversion is now a public `Stream::local_range` (was a file-local function of the
  severity code), used by all of them.
- Found by a read of every range query in `src/reader` (no other one converts timeline ranges; the series
  primitives take local times; `evict_horizon` needs only a lower bound, which `to_local` gives; the Chrome export
  saturates explicitly).
- Tests, each failing before the fix: reader `Model.RangeStatisticsAndFlowsInRangeIncludeStreamsSaturatedToTheEndsOfTheTimeline`
  (the three-stream file of the severity test, with zone names and flow points: full range, either end alone, the
  middle, `contained_only`, `clip`); viewer `Viewer.IncrementalStatisticsMatchRangeStatisticsForStreamsSaturatedToTheEndsOfTheTimeline`
  (the Statistics job against `range_statistics` on that file, with and without clip).
- Verified: Windows (MSVC 19.52) build warning-clean, ctest of the reader, viewer, CLI and integration tests; Docker
  g++ 13 warning-clean, ctest 33/33.

### 2026-12-01: Python server: the replace rule after the consumers' reads; a gap reported with its TrackEnd

- STATUS 32 (d), the C++ replace-rule defect of 2026-11-29, in the Python server: it applies the rule when a
  newcomer's stream header is read, and handled a pass's events in the selector's order. After a handshake
  snapshot longer than `consumer_stale_s`, the other consumers' Pings were still unread; a newcomer handled before
  them (epoll reports sockets in the order they became ready, so one whose header came early) replaced a consumer
  that had kept pinging. `_run` now handles the established consumers' events first, then the listener and the
  pending connections, the C++ order. Test `test_long_handshake_does_not_make_pinging_consumers_look_silent`
  (slow snapshot through the tracer, the selector's events reversed): the newcomer must get Busy; it replaced the
  pinging consumer before the fix.
- From the check of STATUS 26 (c) (does the Python streamer have the C++ seq-floor gap: no, see STATUS): an open
  live gap of a thread that ended was reported only two takes later, after the thread's TrackEnd, so the encoder
  re-sent a TrackDef for the ended track before the Dropped (harmless: a later TrackDef does not revive an ended track, PROTOCOL 4; but not what C++ sends).
  The drain now closes that consumer's gap at the TrackEnd (both the one-consumer and the several-consumer path):
  the Dropped goes out in the same take, before the TrackEnd. `test_gap_of_an_ended_thread_is_still_reported`
  checks the order; it failed before.
- Verified: Python 166 tests on Windows (3.11 and 3.8) and in the Docker runs (3.12).

### 2026-12-01: no announcement for a producer on another loopback address (STATUS 29 (a))

- A producer bound to a loopback address other than 127.0.0.1 (127.0.0.2; Python also `::1`) wrote no registry
  file since 2026-11-29, but with multicast on (the default) it announced itself on loopback; consumers connect to
  127.0.0.1 for a loopback source (PROTOCOL 7.1), so it was listed and every connection was refused. It now sends
  no announcement either: not discovered, as PROTOCOL 7.2 already said. C++: `multicast_for_bind()` next to
  `registry_for_bind()`, applied by the server; Python: `announce_interfaces_for_bind` gives `[]` (send nothing)
  for such an address. No wire change. PROTOCOL 7.1 and `python/README.md` say so.
- Tests: `svkt_client_bind_tests` checks the rule and now runs its 127.0.0.2 producer with multicast on (it opted
  out before); Python `test_discovery` checks the interface lists and that the 127.0.0.2 producer, multicast on,
  has none.
- Verified: Windows (MSVC 19.52) build warning-clean, ctest 34/34, Python 166 tests (3.11 and 3.8); Docker g++ 13,
  g++ 14, g++ 15 and clang 18 each warning-clean, ctest 33/33, Python 166.

### 2026-12-01: server test waits for the published consumer count; standalone soak / stress builds

- `Server.MaxConsumersStreamAtOnceOneMoreGetsBusyTheOneSilentTheLongestIsReplaced` read
  `server_details().consumers` once, right after the replaced consumer saw its connection close. The server
  counts a replacement at once but publishes the consumer count at the end of its pass (`Server::publish`), so
  under load the test could read 3 instead of 4 (three failures on 2026-11-29: clang 18 twice, g++ 13 once, all
  in parallel Docker runs; every solo run passed). The test now waits up to 2 s for both values. Test only; the
  library was correct.
- STATUS 28 closed: the standalone harness builds (`cmake -S tests/soak`, `cmake -S tests/stress`, which add the
  repo as a subproject) set the runtime / library / archive output directories before `add_subdirectory`, which
  the repo's build sets only as the top-level project since 2026-11-29: the `svkt` CLI is in `bin/<cfg>/` next to
  the soak harnesses again, as `tests/soak/README.md` says.
- Verified (Windows, MSVC 19.52, Release): both standalone builds warning-clean (their first build since the
  GoogleTest switch and the move of the perf gate macros); `svkt_client_server_tests` and `svkt_client_bind_tests`
  through ctest with `GTEST_SHUFFLE=1` and seeds 11, 222 and 3333.

### 2026-11-30: README viewer image, generated and reproducible

- Asked by the maintainer: a viewer image in the README, generated, without making clones much bigger. An earlier
  attempt (before the history rewrite, not merged) committed five images and GIFs (2.4 MiB, the same again for
  every regeneration). Now one image, `docs/images/viewer.png`, 71 KiB.
- Hosting: committed (maintainer's choice at this size). Considered: an asset of a GitHub pre-release, replaced in
  place so that the history does not grow (works: GitHub serves release assets as `application/octet-stream`
  without `nosniff` and does not proxy `github.com` image URLs, so browsers sniff and show the PNG; but an upload
  step outside git, and clicking the image downloads it); an orphan branch (cloned along with `master`); a separate
  media repository; an image attached in an issue comment (no API).
- `tools/readme_images.py`: renders it (1280x760, `--synth 200000 --focus --related all --tab selection`, the
  synthetic data's made-up host and process names; a recorded example trace would carry the machine's host name)
  with `TZ=UTC0` (the Selection panel's wall clock otherwise shows the machine's UTC offset), reduces it to 256
  colours (261 KiB as a full-colour optimized PNG, 2.9 MB as the viewer writes it), and rewrites the file only when
  the bytes change. CONTRIBUTING "README images". `docs/images/` is kept out of the Docker build context.
- Viewer: screenshot option `--settle`: highlight animation off, no frame rate in the status bar, 2 s of rendering
  before the capture; and every screenshot of files or `--synth` data re-takes the time origin after loading
  (`Timeline::reset_origin`). Before, five runs of the same shot differed in the reveal flash of `--focus` (caught
  at a random point of its fade), the highlight pulse (follows the wall clock), the overview strip (one run had
  more warning marks: rebuilt at most every 250 ms), the status bar's model memory (refreshed once a second) and
  frame rate, and in two runs the last digits of every time (the origin had stayed where the time-sliced load left
  it). Now: six sequential and six concurrent runs, identical bytes. The interactive viewer keeps the origin
  behaviour (STATUS 5, "Time origin").
- Verified: Windows (MSVC 19.52) viewer warning-clean, `svkt_viewer_tests` and ctest `-R viewer`.

### 2026-11-30: prebuilt viewer and CLI (release archives, PyPI `svkt-viewer`; STATUS item 33)

- **Packages** (`tools/release/package.py`, standard library only): per platform an archive for the GitHub release
  (`svkt-<version>-windows-x64.zip`, `svkt-<version>-linux-x86_64.tar.gz`: `svkt_viewer`, `svkt`, README, LICENSE,
  THIRD_PARTY_NOTICES) and a wheel of the new PyPI project `svkt-viewer` (`py3-none-win_amd64`,
  `py3-none-manylinux_2_28_x86_64`). The wheel carries the two executables in `.data/scripts`, so pip installs them
  as they are into the environment's `Scripts` / `bin` (as ruff and uv ship theirs), plus a small package
  `svkt_viewer`: `executable(name)` finds them through the installed files' record (also when that directory is
  not on `PATH`), `python -m svkt_viewer` runs the viewer. Written by the script rather than a build backend: no
  compiled Python code, and the executables are CMake's. Metadata 2.4, `MIT AND Zlib AND Apache-2.0` (SVKT,
  Dear ImGui, GLFW, Roboto). File times from `SOURCE_DATE_EPOCH`: the same binaries give byte-identical packages.
  The script refuses binaries whose `--version` differs from `project(VERSION)`.
- **Builds** (`.github/workflows/binaries.yml`, called by `pypi.yml`; also on master pushes, packaging pull requests
  and by hand): Windows with MSVC and the static runtime (`CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`; GLFW 3.4
  inherits it, its `USE_MSVC_RUNTIME_LIBRARY_DLL` only adds flags when OFF), imports checked with dumpbin; Linux in
  the `manylinux_2_28` container (AlmaLinux 8, glibc 2.28, gcc-toolset 14; `tools/release/linux_build.sh`): the
  NEEDED libraries checked against a list (glibc, libstdc++, libgcc_s) and `auditwheel show` (the Windows imports
  against a list of system DLLs likewise). GLFW 3.4 loads libX11,
  its extensions and libGL with dlopen (read in its sources), so nothing of X11 or GL is linked. Tests
  (`tools/release/smoke_test.py`): the archive unpacked and run, the wheel installed with pip into a new venv and
  run by name, through `python -m` and through `executable()` without `PATH`; on Linux on stock Ubuntu 22.04
  (Python 3.8) and 24.04 (3.12) runners with the viewer's self test under Xvfb.
- **`pypi.yml`:** the `pypi` job waits for the Python build and the binaries, so a broken binary build publishes
  nothing, and then uploads the two binary wheels (`svkt-viewer`, the newer and riskier upload) before `svkt`, both
  with `skip-existing` so that "Re-run failed jobs" after a failure half-way does not stop at the files already up;
  one job, one approval. The draft release gets the Python files, the archives, the binary wheels and
  `SHA256SUMS.txt`.
- **Viewer on Windows:** a manifest (`viewer/src/svkt_viewer.manifest`) sets the console allocation policy
  `detached` (Windows 11 24H2 / build 26100 and later): started from Explorer the viewer gets no console window,
  from a terminal it still uses that console and the shell waits for it. On older versions the interactive viewer
  frees a console it is alone on (`GetConsoleProcessList` = 1), after pointing stdin / stdout / stderr at `NUL`:
  `FreeConsole` closes their handles and Windows reuses the values for the next files and sockets, so a later
  GLFW error message would have landed in one of them (found by the review below with a probe). Automated runs
  (`--screenshot`, `--selftest`) keep the console. A start that fails before the window shows (no OpenGL 3)
  without a console says so in a message box. The reader already starts `ssh.exe` with `CREATE_NO_WINDOW`, so a viewer without console opens no windows
  for its tunnels. Kept a console program (not `/SUBSYSTEM:WINDOWS`): a shell would not wait for a GUI program,
  and its `--help` / self-test output would land after the next prompt.
- **`--version`** for `svkt_viewer` and `svkt` (also `svkt version`), checked against `project(VERSION)` by
  `reader_cli_smoke` and the new ctest entry `viewer_version` (no display needed: it also runs on the Windows
  runner).
- Docs: USER_GUIDE "Prebuilt viewer and CLI", README quick start, CONTRIBUTING "Releasing" (one-time setup: the
  pending publisher of `svkt-viewer`), THIRD_PARTY_NOTICES (the packages; the compiler runtime parts linked in),
  CLAUDE.md (no new runtime dependencies), STATUS item 33 and decision 44 (the CLI in the same PyPI project).
- Verification (2026-11-30, this machine): Windows MSVC 19.52 Release, static runtime: the two `.exe` import only
  Windows system DLLs, the manifest is merged into the viewer's, `--selftest` passes (563 fps); packaged, smoke test
  passed with Python 3.11 and 3.8; console checks with processes started like Explorer does (ShellExecute) and with
  `CREATE_NEW_CONSOLE`: no `conhost.exe` for the viewer (the CLI, without manifest, gets one), and on a copy with
  the policy removed (`mt.exe`) the interactive viewer's console closes within 3 s while a `--screenshot` run keeps
  it. Linux: `linux_build.sh` in the manylinux image `2026.11.27-1`: warning-free, NEEDED glibc / libstdc++ /
  libgcc_s only, auditwheel: consistent with `manylinux_2_27` (so the `2_28` tag holds); the archive and the wheel
  passed the smoke test with the viewer's self test under Xvfb in `ubuntu:22.04` and `ubuntu:24.04` containers.
  Both wheels pass `twine check --strict`; actionlint 1.7.7 and shellcheck report nothing. Normal build
  (`SVKT_ONLY` client, reader, reader tests, viewer, CLI): warning-free, ctest 5/5 (`viewer_version` and
  `reader_cli_smoke` with the version checks included). Docker g++ 13 (`docker/ci.sh`): warning-free, cppcheck 0
  findings, ctest 34/34, Python 165, `CI OK`. A separate review of the change found the `FreeConsole` handle
  reuse, a `git log` in the container job that git would refuse ("dubious ownership": the job now adds the
  workspace as `safe.directory`), the risk of `svkt` going out while the first `svkt-viewer` upload fails (hence
  one job, viewer first) and the deny-list of runtime DLLs (now an allow-list, checked against the static build
  and, failing on `msvcp140.dll`, the normal one). **Not run:** the workflows on hosted runners, an
  upload to PyPI, Windows 10, a real desktop double-click (the process checks above stand in for it), g++ 14 / 15
  and clang 18 in Docker (the C++ change is two `--version` branches and Windows-only console code; g++ 14.2 built
  it warning-free in the manylinux image).

### 2026-11-29: decisions 31 and 38 closed before publication

- **Decision 31 (flow interface), closed:** the maintainer keeps the names (`SVKT_FLOW_BEGIN` / `STEP` / `END`
  with an optional point name, `SVKT_NOTE_WAKE`, `svkt::coro::note_wake`; C `svkt_flow`, `svkt_zone_flow`,
  `svkt_args_flow`, `SVKT_FLOW_PHASE_*`, `svkt_fiber_note_wake`; Python `flow_begin` / `flow_step` / `flow_end`),
  no rework. The "provisional" notes are gone from `svkt.hpp`, `svkt_c.h`, `coro.hpp`, DESIGN, USER_GUIDE and
  `python/README.md`; the flow interface is now under the same 0.x rule as the rest of the API.
- **Decision 38 (contributor notes for coding assistants), closed:** `CLAUDE.md` and `.claude/skills/` stay in the
  published tree (project rules, nothing personal; `CLAUDE.local.md` and now `.claude/settings.local.json` are
  git-ignored). Because coding assistants follow them in every clone, `.github/CODEOWNERS` names the maintainer
  for `CLAUDE.md`, `.claude/` and `.github/` (CONTRIBUTING "AI-assisted contributions"); it takes effect as a
  required review once branch protection asks for code-owner reviews. `CLAUDE.md`: the build-dir rule
  reworded.
- STATUS decision 18 updated: the licence form is switched (`setuptools>=77`, entry "PyPI package and the release workflow").

### 2026-11-29: cppcheck in CI (`tools/cppcheck.py`)

- Checks: cppcheck's `error`, `warning` and `portability` classes with `--library=googletest`, over the 97 own
  translation units of a full configure (the headers they include). Every finding of cppcheck 2.22 on the tree was
  read before choosing. Suppressed ids (all findings intentional or false): `uninitMemberVar` (4) and
  `uninitMemberVarNoCtor` (72), trivially constructible state and buffers left uninitialized on purpose;
  `duplInheritedMember` (10), promise hooks and test option structs; `objectIndex` (5), vectors of pointers to
  container elements.
- Left out: `style` (~600 findings: taste such as `functionStatic` 220, `useStlAlgorithm` 166, `shadowFunction` 83;
  of ~35 defect-like ones nearly all false, e.g. `knownConditionTrueFalse` on a platform's `startup()` stub, an
  "unread" `std::string` that holds a `string_view`'s storage; the real ones harmless: an unused `std::set` in
  `test_fibermeta.cpp`, `automated ? 1600 : 1600` in `viewer/src/main.cpp`, fixed by the clang-tidy change),
  `performance` (8 by-value parameters on
  cold paths or by design; clang-tidy's `performance-*` covers it), `unusedFunction` (single-threaded, a library's
  API).
- Fixed: `FileOut` (`src/client/save.cpp`) owned a `FILE*` and was copyable (never copied; a copy would have closed
  it twice): copy deleted. `bench.cpp` passed `cond ? 0 : uint32` to `%u` (the type was unsigned all the same): `0u`.
  Five false positives are marked in the code (`// cppcheck-suppress <id> ; <reason>`).
- Version: 2.22.0, built from source (`docker/build_cppcheck.sh`, checksum-verified tag archive; 106 s on 12 cores)
  in the Docker image and in the GitHub job (cached, keyed on the script). Ubuntu 24.04's 2.13 reported 53 findings
  in the same classes, all false (`unique_ptr<uint8_t[]>::get()` taken as `void*`, out of bounds after an
  `ASSERT_*`, placement-new buffers); with the final settings 12 (5 sites: `void*` arithmetic, `legacyUninitvar`
  on placement new in `svkt.hpp`). Ubuntu 26.04 has 2.19, Debian testing 2.22.
- A probe file with five planted defects (array out of bounds, null dereference, `FILE*` leak, a reference
  invalidated by `push_back`, a returned reference to a local) gave five findings.
- Cost (idle machine, 12 cores): 26 s, 104 s with `-j 2` (a hosted runner's cores); without the googletest library
  27 s (a 153 s vs 30 s comparison under load had suggested a speed-up: it was the load). Enabling `style` and
  `performance` as well did not lengthen the run measurably: parsing and value flow dominate, so no check was
  left out for cost.
- Verification: Docker g++ 13 (with the cppcheck step: 0 findings), g++ 14, clang 18 run side by side, g++ 15 alone
  (side by side it failed two server tests once, under load); Windows MSVC 19.52 Release build warning-free. The
  GitHub job has not run on a hosted runner yet.

### 2026-11-29: PyPI package and the release workflow

- **PyPI:** the Python client is on PyPI as `svkt` 0.1.0, uploaded by hand with twine from 7cb4d5c (the files
  were checked against that commit byte for byte, the wheel installed in a fresh venv and its `.svkt` save read by
  `svkt info`), to hold the name before the repository is public.
- **Release workflow** (`.github/workflows/pypi.yml`, CONTRIBUTING "Releasing"): a tag `vX.Y.Z` on master checks
  the tag against `pyproject.toml` and `project(VERSION)`, builds the sdist and the wheel, runs `twine check
  --strict` and the Python tests against the installed wheel, publishes with PyPI trusted publishing (environment
  `pypi`, maintainer approval) and creates a draft GitHub release. Verified locally: the tag step with bash for a
  correct tag, a wrong version, three malformed tags and a commit off master; the CMake pattern on CRLF and LF
  copies; the 165 Python tests from the repository root against the installed 0.1.0 wheel (`import svkt` resolves
  to site-packages). The jobs themselves run for the first time with the next release.
- **`pyproject.toml`:** the licence as an SPDX expression (`license = "MIT"`, `license-files`) instead of the
  table form and the licence classifier, which setuptools stops accepting on 2027-02-18; this needs setuptools
  >= 77, which runs on Python >= 3.9, so building from source on Python 3.8 no longer works (the wheel still
  installs there).

### 2026-11-29: clang-tidy (`.clang-tidy`, `tools/clang_tidy.py`, CI)

- **Checks:** `bugprone-*`, `performance-*` and `misc-*` minus the left-out ones, plus about 25 named `modernize-`,
  `readability-` and `cppcoreguidelines-` checks that find defects or dead code; no style checks. `.clang-tidy`
  lists every left-out check with the reason. Chosen by measurement on the tree (97 translation units: library,
  reader, CLI, viewer, examples, bench, tests): a superset of all groups gave 14,434 findings, nearly all style
  (C arrays, varargs, const-correctness, implicit bool); every check whose findings were all intentional in this
  tree was left out (samples read for each: string literals joined on purpose, index arithmetic in range by
  construction, exception boundaries of noexcept code, CRTP promise hooks, `t1` / `tl` locals, ...).
- **Cost, measured on 12 cores (clang-tidy 22.1.8):** parsing alone 44 s wall / 507 CPU-s, the chosen checks 48 s /
  544 CPU-s (+7 %), the Clang Static Analyzer alone 463 s / 4,546 CPU-s (9x the parse) with **0** findings: left out,
  as are `misc-const-correctness` (63 CPU-s, 1,886 findings) and `bugprone-unchecked-optional-access` (dataflow).
  clang-tidy 18.1.3 needs about 3x the CPU of 22 for the same checks (132 s wall on 12 cores; one file: 5.6 s
  parse, 20.9 s with the checks, spread over all checks): it still runs the matchers over system headers (STL,
  GoogleTest), which clang-tidy 19 stopped doing.
- **Version:** CI uses Ubuntu 24.04's clang-tidy 18 (no pip package, maintainer's choice); the tree is also clean with 22
  (Visual Studio 2026 ships 22.1.3; measured with 22.1.8 from PyPI in a container). Findings of two versions only
  add up, unlike clang-format's output. They differed by 4: 22 alone flagged a `string_view::data()` use and two
  `system()` calls, 18 alone a `X == X` static_assert.
- **Findings: 41 with both versions after leaving out the checks above, 27 fixed:** a dead branch
  (`automated ? 1600 : 1600`, viewer `main.cpp`); `std::move` of a forwarding reference in the zone builder
  (`std::forward` now; every caller passes a prvalue, so the generated code is the same); `TracedPromiseBase`'s
  deleted copy operations moved to `public`; a redundant `register_loc_nolock` redeclaration in `core.cpp`; an
  `--x == 0` inside a long condition split out (`TraceModel::series_ref`, same behaviour); two unchecked `::bind`
  calls in `test_connection.cpp` now `ASSERT_EQ(..., 0)`; `.data()` for `&v[0]`, `nullptr` for `(locale_t)0`, unused
  namespace aliases, redundant `{}` member initializers, `const&` for copied `shared_ptr` / string parameters in
  examples and tests. The 14 intentional ones carry `// NOLINT(<check>): <reason>` (13 annotations): user-provided `Payload()` /
  `AsyncZone()` (with `= default`, `Payload{}` would zero the 256-byte buffer), the zone macros' declarator argument
  (cannot be parenthesized), the TLV `memcpy` (not a C string), `vfork`, `extern char** environ`, `StringTable`'s
  defaulted move (std::deque's move may allocate), joined string literals, `system()` in two test helpers, the
  version static_assert.
- **Left out after the first run:** `readability-inconsistent-declaration-parameter-name` (31 findings, all a header
  naming a parameter for its reader, `track` / `stream`, and the definition the short local name, `ti` / `si`),
  `modernize-deprecated-headers` (all POSIX headers), `performance-inefficient-string-concatenation`.
- **A Linux-only view misses Windows code:** clang-tidy called the `fs` alias of a viewer test unused; it was used
  only under `#ifdef _WIN32`, and the Windows build failed until it moved into that block. CI checks the Linux side.
- **CI:** a GitHub Actions job "clang-tidy 18" (configure only, no build; findings as annotations); `docker/ci.sh`
  runs it in the clang Release run (`TIDY=0` skips it); the image installs `clang-tidy-18` before the PPA layer;
  `.dockerignore` lets `.clang-tidy` in.
- Verified: clang-tidy 18.1.3 and 22.1.8 over all 97 files, 0 findings each; Windows MSVC 19.52 full build
  warning-clean, ctest 33/33; Docker g++ 13, g++ 14, g++ 15 and clang 18 (+ clang-tidy, 0 findings) side by side
  with the Windows ctest, each warning-clean; g++ 15 and clang 18 ctest 32/32, Python 165 OK, `CI OK`. Under that
  load g++ 13 failed `Server.MaxConsumersStreamAtOnce...` once (known, STATUS) and g++ 14 a 5 s guard of
  `Hardening.HellosOfEverNewInstances...` (6.05 s); solo the first passed 5/5 (one process each) and its binary
  2/2 under ctest, the second 5/5. Not run: the perf gates (no hot-path change: the `std::forward` compiles to the
  same code), Debug, ASan + UBSan, MSVC 19.38.

### 2026-11-29: multicast discovery on by default again (opt-out)

* Decided by the maintainer (revises decision 9 of 2026-11-22): `Config::discovery_multicast`, the C API
  field and Python `discovery_multicast` default to true; false keeps a producer to the registry file.
  Announcements still go out only where the server listens, so with the default loopback bind a producer
  is announced on loopback only and stays off the network; one told to listen on the network
  (`bind_address`) is now also listed there without a second setting.
* Examples: `--multicast` replaced by `--no-multicast`.
* Tests: the default tests (C++, C, Python) expect multicast on and the loopback-only interface for the
  default bind; the registry-only checks (C++ `Discovery` without multicast, Python
  `test_registry_file_without_multicast`, the 127.0.0.2 bind tests) opt out explicitly.
* Not changed: a producer bound to another loopback address (127.0.0.2, Python `::1`) announces on
  loopback, where consumers connect to 127.0.0.1 for it and are refused (STATUS 29 (a)).

### 2026-11-29: benchmark results that describe their machine; numbers from eight machines (`docs/PERFORMANCE.md`)

Until now every number was copied by hand from the text output of one PC into the README,
`tests/stress/README.md` and section 4 above (STATUS item 9).

- Result: `docs/PERFORMANCE.md` (tables generated from `bench/results/*.json`) replaces the cost and latency tables
  of the README, which keeps an eight-row summary. A static zone costs 14.3 ns on a Ryzen 9 9950X (Zen 5, Linux on
  the hardware, GCC 15.3; measured by the maintainer), 18.8 / 21.1 / 23.0 ns on AMD EPYC Zen 5 / 4 / 3, 21.3 / 23.3 ns on
  the development PC (Zen 2: Docker / Windows), and 29.1 / 32.3 / 43.1 ns on Intel Cascade Lake / Emerald Rapids /
  Sapphire Rapids; the timestamp read alone 7.0 to 16.1 ns. The README's "static zones meet <= 25 ns" was true of
  the one CPU it was measured on; it now says where the targets are missed. On the Intel Xeons a zone with a string
  argument or a runtime name costs 16 / 28 / 38 ns more than a plain zone (1-15 ns on AMD): open, STATUS 9 (a).
- Tails: of 468 K chunk switches one took over 100 us (102 us, Cascade Lake VM with the save loop), the others at
  most 74 us; on the quiet machines the slowest zone of a run usually is the slowest switch (40 us vs 40.1 us on
  the 9950X). Of 480 M zones one took over 1 ms (2.6 ms, Sapphire Rapids VM with the save loop; slowest switch
  there 11 us). Events above 100 us per 20 M: at most 2 on the 9950X and on most cloud nodes, 16-51 on the
  development PC. C2, C3 and C3D were measured on two nodes each, an hour apart (the second time with the final
  step estimate; both collections are in the result files, 10 runs): the first C2 and C3 nodes had no event above
  100 us, the second 24 and 92 with the save loop, and the 102 us switch and the 2.6 ms zone. A statement like "0
  of 20 M events above 1 ms" is a statement about one machine on one day.
- Throughput: 23-69 M zones/s per thread. The 9950X reaches 502 / 588 / 494 M/s with 8 / 16 / 32 threads and drops
  0.07 % of the events at 16 threads and 5 % at 32 (default 88 MiB pool, accounted): STATUS 9 (b).
- The cloud runs: GKE Autopilot pods (`ubuntu:24.04`, Performance class with a machine-family node selector, so each
  pod has its own 8-vCPU node; CPU request 6, no limit: `cgroup_cpu_max` reads `max`), the g++ 13 binary copied in
  with `kubectl cp`, five runs fetched as JSON and combined with `bench_report.py merge`. A pod was running 77 s
  after it was created; a batch of three machine series took about 5 minutes. The project's `CPUS_ALL_REGIONS`
  quota (32) allows three such nodes next to the general-purpose node Autopilot adds for its system pods. Pods
  created while the quota is used up fail their scale-up ("GCE quota exceeded") and are retried only 5-6 minutes
  later, also when the quota is free again at once: delete the finished pods, wait until their nodes are gone,
  then create the next ones.
- Two collections on the development PC were discarded: another session's four Docker CI containers ran at the same
  time (static zone 36.4-37.0 ns in five runs on Windows instead of 22-25; `run` does not warn about a steady load,
  only about runs that disagree). The stored ones ran with no other container and no build. The Windows file is
  from the build before the last change of the step estimate (same measurement code, same 10 ns): two later
  collections spread by 10 % and 19 % because the PC was in use.

- `svkt_bench --json FILE [--label NAME]` writes the run as one JSON document (`"schema": 1`): the cost per operation,
  throughput per thread count, the latency runs with their percentiles and slow-path counters, the final stats, and
  where it was measured: `os::system_info()` (OS, CPU name, logical CPUs, RAM), physical cores, the hypervisor's CPUID
  vendor (`none` on bare metal), a cgroup v2 CPU quota, the compiler, the clock source with `ns_per_tick`, and the
  size of the clock's steps. The text output is unchanged apart from one added line (`timestamp step`); an unknown
  option is now an error (it was ignored).
- `bench/bench_report.py` (standard library, Python >= 3.8): `run` runs the benchmark N times (default 5) into
  `<out>/<label>.json` and warns when the static zone differs by more than 10 % between the runs; `merge` does the
  same from single documents of a machine without Python; `report` renders any number of result files as Markdown,
  one row per machine: machines, cost per operation, throughput, and the latency of single events next to the noise
  floor of the same machine and to the slowest chunk switch; `report --into FILE` replaces the tables below a marker
  line. A column "zone - 2 timestamps" (the part that is not the clock) was dropped again: it came out as 0.4 ns on
  Zen 4 and 11-13 ns on the Intel CPUs, the read overlaps with the recording work on some CPUs.
- Clock steps: on the development PC (Ryzen 5 3600, Zen 2) the TSC advances by 36 ticks = 10 ns at a time, which is
  why every latency percentile published so far is a multiple of 10 ns (9 / 19 / 29 on Windows, where truncation
  falls just below). A probe of 1 M back-to-back `rdtsc` differences in the container: 36 ticks 79 %, 72 ticks 8 %,
  108 ticks 3.5 %, but also 1 tick 4.8 %, 107 ticks 4.2 %, 35 ticks 0.6 % (three residues modulo 36). A greatest
  common divisor therefore reported one tick. Three estimates failed before the current one: observed differences
  only as candidates (the clang build's slower loop saw 72 and 108 ticks, hardly ever 36); whole ticks searched
  downwards from the smallest frequent difference (Zen 5: 27 ticks, but the search began at the frequent off-by-one
  26 and answered 9 or 26; Zen 3 in a VM: 30, 31, 61, 91, 92 ticks, a step of 30.5). Now: steps in tenths of a
  tick from just above the smallest frequent difference downwards, the best fit of the first range in which 90 %
  of the differences are within one tick of a multiple. 36.0 / 27.0 / 30.5 ticks (each 10 ns) and one tick on
  Emerald Rapids in 24 of 24 probe runs; 10.0 ns in every `svkt_bench` run on the four AMD machines measured with
  it (Zen 2 to Zen 5), one tick on the three Intel ones. The 9950X file was written by the estimate before (9.786 ns = 42 ticks; 10 ns are 42.9 ticks there). Why the
  one-tick deviations occur was not looked into.
- The 10 ns step is a property of every AMD CPU measured (Zen 2 to Zen 5, desktop and server, with and without a
  hypervisor); the Intel CPUs step by one or two ticks (under 1 ns; Emerald Rapids shows even differences only).
- Verified: Windows MSVC 19.52 and, in the container, g++ 13, g++ 14, clang 18 and (after the merge with the
  g++ 15 change below) g++ 15.2 build `svkt_bench` warning-clean (the bench target and the client library only);
  the maintainer built it with GCC 15.3 on openSUSE.
  **Not run:** ctest (no library or test source changed), the Docker CI script, hosted CI. The script has no
  automated test.

### 2026-11-29: g++ 15 in the test environments

- **Docker:** the image installs `g++-15` (15.2.0) from the `ubuntu-toolchain-r/test` PPA (Ubuntu 24.04 has no
  g++ 15), in a layer after the stock toolchain; `docker run --rm -e CC=gcc-15 -e CXX=g++-15 svkt-linux` is the full
  Linux run with it. Only that one package is installed from the PPA: g++ 13.3, g++ 14.2 and clang 18.1.3 are the
  same builds as before (`dpkg -l` compared with the old image). The default run is still g++ 13.
- **Side effects on the other runs in the image, measured:** (1) `g++-15` depends on a newer shared libstdc++ than
  24.04 has, and apt takes the PPA's newest: `libstdc++6` and `libgcc-s1` go from 14.2.0 to 16-20260315 (a GCC 16
  snapshot), so the binaries of all four compilers run with that library. (2) clang selects the newest GCC
  installation, so clang 18 builds against libstdc++ 15 (before: 14); not pinned, as on 2026-11-21. The hosted
  jobs are separate machines: hosted g++ 13, g++ 14 and clang 18 (libstdc++ 14) keep the stock libraries. Rejected:
  a second image only for g++ 15 (a second `docker build` per round, and clang 18 with libstdc++ 15 works).
- **GitHub Actions:** a Linux matrix job "Linux (g++ 15, Ninja)" that adds the same PPA and installs `g++-15`.
- **The first g++ 15 build of the full tree had one warning** (reported 7 times) that the other compilers do not
  give: `-Wstringop-overflow` ("writing 1 byte into a region of size 0") inside `std::vector::insert`, for
  `tools/cli/gen.cpp`, where `init_stream` cleared its reused message buffer and wrote a fiber's TrackDef starting
  with `Writer::u64` (`-O3`; the code was correct: the flagged reallocation path copies the old elements, of which
  there are none after `clear()`). Changed: the thread and the fiber TrackDef, written out twice before, go through
  one `emit_track_def()` with a buffer of its own, like `emit_clock()`. Not changed: `proto::Writer::put`, which is
  also the streamer's per-event encoder (a change there would need a benchmark). No other file warned.
- Verified: the rebuilt image with g++ 15.2, g++ 14.2, g++ 13.3 and clang 18.1.3 (libstdc++ 15), one run each, the
  four side by side: warning-clean, ctest 32/32, Python 165 tests OK (3 skipped), viewer selftest, `CI OK`.
  `gen.cpp` alone at `-O3 -Wall -Wextra -Wpedantic` with the four compilers: 7 warnings with g++ 15 before, 0 with
  all after. Windows, MSVC 19.52: `svkt_cli` built without a warning; `svkt gen` writes byte-identical files before
  and after the change (two parameter sets, SHA-256).
- Not verified: the hosted g++ 15 job (runs with the push); g++ 15 in Debug or with ASan + UBSan; the perf gates
  (no library change); the full Windows ctest (only the CLI was rebuilt).

### 2026-11-29: tests independent of their order; plain GoogleTest where it is enough

A review of the GoogleTest migration (next entry) against "plain GoogleTest unless it falls short", and a search for
order dependencies.

- Order: every client binary was run with `--gtest_shuffle` (seeds 1-5, then 1-10 for the changed ones) and each of
  the 495 tests alone in its own process, on Windows and (g++ 13, the 8 Linux-only tests included) in the container.
  Before: 16 of 80 shuffled runs and 8 tests alone failed. 15 dependencies, all in the tests, none a library bug:
  - a test that needed the main thread already attached (5: `Coro.InlineResumption...`,
    `Coro.FramesDestroyedWhileSuspended...`, three in fibermeta): attaches it first;
  - tests that counted everything in the saved file, including what earlier tests wrote (`Api.CROSSCONTEXT...`,
    `Coro.TracedCoroutinesHopThreads...`, `RecordSize.PayloadsAbove...`, `MetricsPerf.ProcessMetrics...`): count only
    their own tracks, flows or time range;
  - `Api.Stats` needed an earlier test's events: records one zone;
  - `Tiers.SparseChunks...` and `FiberMeta.TiersFiberEndFollows...`: with the service paused, how many records the
    threads' own chunk switches kept (pool exhausted: an application thread may drop instead of demote) depended on
    what earlier tests left in the pool; a service pass after each thread does the demotion;
  - `Tiers.APinnedFIFOHead...` needed tier 0's head to be its own chunk: recycles older heads first;
  - `Pool.ResetSlowPathStats...CONC2` (the known "first in this file" case, which in 4 of 5 shuffles skipped
    silently): `shutdown()` + `init()` first, so a new service thread has seen no chunk rate;
  - `Server.ShutdownSendsGoodbye...` and `Server.InitAfterAShutdown...` left the library shut down (the tests after
    them failed or hung): `reinit_after_shutdown()`;
  - `Server.SaveRequest...` hit the 1 s save rate limit after `ASaveThatThrows...`: waits 1.1 s first.
  After: 0 failures in all of those runs. `Server.SaveRequest...` takes 1.1 s longer. The reader and viewer tests had
  no dependency. The test source lists no longer need an order (the viewer's is back to its old order).
- `svkt_gtest.hpp` keeps only `SVKT_THROW_ON_FAILURE` and `SVKT_NOTE` (GoogleTest has no way to end a test from a
  value-returning helper, and no console message); sources that use neither include `<gtest/gtest.h>` (12 of 35).
  `svkt_test::approx_eq` is gone: 37 sites are `EXPECT_NEAR` (pixel layouts 0.05 px, relative tolerances where the
  value is a ratio or a count) or `EXPECT_DOUBLE_EQ` (4 sites); not `EXPECT_FLOAT_EQ` throughout, whose 4 ulps are
  about 100 times tighter than doctest's default.
- The perf gate macros compare with the plain operator again; the 3 sites that compared an unsigned value with a
  signed literal write `15u` (no `std::cmp_less`). The `_perf` ctest entries add `--gtest_fail_if_no_test_selected`:
  a filter that matched nothing passed before.
- CMake: the copy of gtest's include directories into `INTERFACE_SYSTEM_INCLUDE_DIRECTORIES` is gone (gtest 1.18
  declares them `SYSTEM` itself), and so is `gtest_force_shared_crt` (embedded, gtest 1.18 keeps the DLL runtime
  anyway). The CMake minimum stays 3.21 (Ubuntu 22.04 ships 3.22).
- Fixes from the review: `open_count()` in test_api.cpp runs on a worker thread, so its check no longer throws (a
  failure there ended the binary in `std::terminate`); two loops `for (e : f.errors) SCOPED_TRACE(e);` in
  test_record_size.cpp printed nothing (each trace ended with its iteration): `ADD_FAILURE() << e`; four "skipped"
  notes before a `return` are `GTEST_SKIP()`.
- Not changed: a failed check in a few test_server.cpp scenario helpers unwinds past joinable `std::thread`s
  (`std::terminate` instead of a reported failure; as under doctest, failure path only); the 13 copies of one lookup
  lambda in test_ui.cpp; the long test names.
- Checks on the final tree: Windows MSVC 19.52 Release warning-clean, ctest `-LE perf` 33/33, every binary shuffled
  with seeds 1-3: 0 failures. Docker g++ 13, g++ 14, clang 18 (concurrently): warning-clean, Python 165 each, ctest
  32/32 for both g++; clang 18 failed `Server.MaxConsumersStreamAtOnce...` once (3 consumers counted right after a
  replacement, 4 expected; not a test the order fixes touched) and passed 5 of 5 solo runs of the server binary.
  Perf gates 5/5 (serial, idle machine). Not run: MSVC 19.38, Debug, ASan + UBSan.

### 2026-11-29: tests: GoogleTest instead of doctest

- GoogleTest 1.18.0 replaces doctest 2.5.3 in the client, reader and viewer tests (the maintainer's choice: the framework
  they use elsewhere, and the most used one). Release archive pinned by SHA-256; only gtest and gtest_main
  (`BUILD_GMOCK OFF`), `INSTALL_GTEST OFF`, `gtest_force_shared_crt ON`. Its include directories are system include
  directories for the tests (copied into `INTERFACE_SYSTEM_INCLUDE_DIRECTORIES`; FetchContent's `SYSTEM` needs CMake
  3.25), so a signed/unsigned comparison inside its templates (`EXPECT_EQ(v.size(), 1)`) is not a warning of ours.
- Converted by script, then by hand: `TEST_CASE("sentence")` -> `TEST(<suite named after the file>, <CamelCase
  name>)`, the sentence kept as a comment above where it says more than the name; `CHECK` / `REQUIRE` ->
  `EXPECT_*` / `ASSERT_*`, as `_EQ` / `_NE` / `_LT` / `_LE` / `_GT` / `_GE` where the expression is one comparison;
  `INFO` / `CAPTURE` -> `SCOPED_TRACE` (formatted at once where doctest's were lazy; none is in a timed loop);
  `MESSAGE` -> `SVKT_NOTE`; `doctest::Approx` -> `svkt_test::approx_eq` (doctest's formula and default epsilon); the
  31 `SUBCASE`s -> tests of their own (fixtures `RecordDecode`, `SshListing`); unbraced `if (c) EXPECT_...;` bodies
  got braces (g++ `-Wdangling-else` on GoogleTest's if/else expansion). `tests/common/svkt_gtest.hpp` holds the
  helpers.
- Fatal checks outside a test body (103: value-returning helpers such as `T(m, id)`, lambdas): `ASSERT_*` only
  returns from the helper, and does not compile in one that returns a value. They are
  `SVKT_THROW_ON_FAILURE(EXPECT_...)`, which throws when the check failed and so ends the test as doctest's `REQUIRE`
  did. A probe (MSVC 19.52): a failed check in a value-returning helper and in a lambda ended the test before the
  next line; a passing one after an earlier non-fatal failure did not.
- Perf gates: `* doctest::test_suite("perf")` -> suites named `*Perf`, run by the `_perf` ctest entries with
  `--gtest_filter=*Perf.*` (the same 10 tests). `SVKT_PERF_CHECK(a < b)` -> `SVKT_PERF_EXPECT_LT(a, b)` (and
  `_LE` / `_GT` / `_GE`): with the gates on it is `EXPECT_LT`; off, a miss is reported with both values (integers of
  different signedness compared with `std::cmp_less`).
- Order: GoogleTest runs a binary's tests in registration order, file by file in link order; doctest sorted by file
  name. The reader and viewer source lists were put in name order to keep doctest's order (`test_pool.cpp` relied on
  its first test running first). That was not enough: GoogleTest runs a file's tests suite by suite, so the `*Perf`
  and fixture suites moved behind the file's other tests (found in review; the next entry made the tests independent
  of order instead).
- `__FUNCTION__` in a test body names `TestBody` (test_chain.cpp checked for doctest's `DOCTEST_ANON_FUNC`).
- Counts: 495 tests on Windows (470 before; the split subcases add 25), plus 8 Linux-only ones. Every test in the
  sources that Windows compiles is registered (checked against `--gtest_list_tests`).
- Checks: Windows MSVC 19.52 Release build warning-clean (every test object recompiled), ctest `-LE perf` 33/33
  (twice, once next to the Docker runs), perf gates 5/5 (serial, idle machine). Docker g++ 13, g++ 14 and clang 18
  (concurrently): warning-clean, ctest 32/32, Python 165 tests each. Their first round failed the warning check on
  28 `-Wdangling-else` and 5 `-Wsign-compare` warnings (the perf gate macro), fixed before the second. Not run: MSVC
  19.38, Debug, ASan + UBSan, `svkt_stress` (includes `perf_gate.hpp` but none of its macros), hosted CI.

### 2026-11-29: Python client: an empty `bind_address` starts no streaming server

`bind_listener` passed `""` to `socket.bind`, which listens on every interface: the stream (no authentication, no
encryption) was reachable from the network although the default is loopback. The C++ client refuses an empty
address since the client I/O fixes below. Now `bind_listener` returns no listener and writes one stderr line
("empty bind_address (use 127.0.0.1, or 0.0.0.0 for every interface): streaming server not started"); recording
goes on without a server, as for any address that cannot be bound. Test: `test_discovery`
`test_empty_bind_address_does_not_listen_everywhere`. Not updated: the `bind_address` text of the `init()`
docstring (`python/svkt/__init__.py`); `python/README.md` states it.

### 2026-11-29: reader save keeps counter and flow levels; severity queries at the timeline ends; viewer file dialog, saving and find

- `save_svkt` wrote level 0 (Detail) for every Counter and standalone Flow record: the reader dropped the level on
  ingest. `CounterSample` keeps it in its spare byte (`reserved` is now `level`, still 24 bytes, not part of
  `operator==` or the series key) and `FlowPointData` in its padding byte (still 64 bytes); `save_svkt` writes them
  back. Test (`test_export.cpp`): Counter and Flow records at levels 0-3, saved and decoded raw with `FileReader` +
  `decode_message`, Message and Frame levels too; it fails on the old code.
- Severity queries (`severity_items`, the overview columns, E / Shift+E) missed items of streams mapped beyond an
  end of the timeline: their times saturate to INT64_MIN / INT64_MAX and `Stream::to_local` does not invert that
  (`to_local(INT64_MAX)` = -1 for a stream with alignment offset INT64_MIN). Found through `svkt info --severity
  warning` printing "2 (first 0 listed)" on the CLI's extreme-offset test file. New `local_range` / `search_from`
  in `model_query.cpp`: the fast path where `to_local` is exact, otherwise a 64-step binary search over the
  monotone `to_timeline`. Such an item's overview column had also landed mid-strip (a saturated difference); it is
  now computed in double. Test (`test_severity.cpp`): 4 warnings over 3 streams, two at INT64_MAX, listed, in the
  end columns and stepped through both ways; fails on the old code. The timing guard of "severity: overview columns
  and stepping stay fast" measured the same before and after (45-68 ms per 100 steps, hang guard 1 s).
- Connection: the text of each Response kept is cut to 4 KiB at a UTF-8 boundary; with the 1024 cap of the reader
  network fixes below, at most 4 MiB from a peer that floods them (was up to 64 KiB each). Test: the Response flood
  case sends a 6001-byte text and expects 4095 bytes.
- Viewer file dialog on Windows: MSVC's `path::u8string()` throws `std::system_error` on an unpaired surrogate (NTFS
  accepts such names), which ended the viewer as soon as such a directory was listed. `to_utf8` / `from_utf8` use
  `WideCharToMultiByte` / `MultiByteToWideChar` (bad units become U+FFFD); each entry keeps its own `fs::path` for
  entering and opening; names copied into the fixed fields are cut at a code point (`copy_utf8`). Test
  (`test_ui.cpp`): a CJK name cut at 510 bytes, half a character, and on Windows a file `x\uDC00.svkt` and a
  directory `d\uD800` listed, opened and submitted; it fails on the old conversion. Still open: such a file cannot
  be opened (STATUS 31).
- Viewer: a save while a file source was still loading wrote only the part read so far, with HistoryEnd, and the
  log said "saved". `do_pending_save` now reads every file source to its end first (`model_.ingest` with an
  unlimited budget, at most 64 calls; never `ingest_all`, which waits for live queues). Test: the extended "no
  save over a file that is still loading" saves to another path with ingest paused; source done, same zone count.
- Viewer: "Find all with this name" in the zone menu of an unnamed zone did nothing (an empty request was taken for
  none). `Timeline::take_find_request` returns `std::optional<std::string>`. Test: the zone menu opened on an
  unnamed zone, the item clicked, a by-name search with 2 matches; fails on the old code.
- Already fixed in the reader network fixes: the UI freeze on Disconnect / Close all / quit while a host name was
  being resolved.
- Checks (Windows, MSVC 19.52, Release): warning-clean; `reader_tests` (169 cases), `viewer_tests` and
  `viewer_selftest` pass; each fix reverted in turn made its new test fail. Not run: g++ / clang (the reader changes
  and the `#ifdef _WIN32` parts of `file_dialog.cpp`), the perf gates, the dialog and the zone menu by hand.

### 2026-11-29: tier test: a drop whose loss reports are in flight no longer shows as a hole

The clang 18 Docker run of 2026-11-29 failed "snapshots under concurrent demotion have no silent holes inside the
retained history" once. Root cause: an accounting race in the test, not a library defect and not the documented
residual of STATUS 10 (a). `reclaim_drop` takes the chunk out of the pool in one pool-lock hold (`lost_add`,
unlink, generation bump, `recycles_in_flight++`) and only after the release reports its records to the loss hook
(kind 2), counts `chunks_dropped` and calls `finish_recycle`. The test excluded a snapshot only when `chunks_dropped`
changed across `take_snapshot`, so a snapshot taken while the dropping writer was descheduled in its report loop
saw the unreported tail of a dropped tier-0 chunk as a hole.
- Evidence: the CI numbers fit a chunk boundary (first missing record 480181; 480181 + 23 x 128 = 483125, the start
  of the dropped chunk; a tier-0 chunk holds 128 records). An instrumented test in Docker clang 18 failed 1 of 96
  runs at 24 in parallel; with a 3 ms stall in every 64th kind-2 report 5 of 36 and 7 of 120. Every hole showed
  `recycles_in_flight` >= 1, and its records were reported as kind 2 later.
- Fix (`tests/client/test_tiers.cpp` only): after each snapshot the test waits (bounded at 1 s) until
  `recycles_in_flight` reads 0, then reads `chunks_dropped`; a snapshot that never settles is not checked. With the
  stall: 0 of 120 runs failed.
- New deterministic case "a snapshot taken while a dropped chunk's loss reports are in flight sees the drop in
  flight": tier 1's mutex is held so the writer must drop, the loss hook stalls in the kind-2 run; the snapshot then
  lacks 46 unreported Normal records with `chunks_dropped` unchanged and `recycles_in_flight` == 1, and after the
  stall the drop is counted and a second snapshot has no unreported missing record. It does not fail before the fix
  (the fix is in the test): it pins down the state the old rule missed.
- Rejected: a library `drops_in_flight` counter (library state for a test only); `chunks_dropped++` inside the take
  hold (the reports still lag); calling the hook under the pool lock (test code taking a mutex inside it).
- Checks (Windows, MSVC 19.52, Release): both cases 30 of 30 runs (2370-7394 checked snapshots per run, 0
  unaccounted holes), the full tier binary and `ctest -R tier -LE perf`. Not run: Docker g++ 13 / 14 and clang 18,
  where the failure was seen.

### 2026-11-29: client server, discovery, save and encoder: bind address, replace rule, inheritance, truncation, coverage

- An empty `Config::bind_address` made `listen_tcp` bind INADDR_ANY: the stream was on every interface, and the
  producer was announced on all of them. `listen_tcp` refuses it ("empty bind address (use 127.0.0.1, or 0.0.0.0
  for every interface)"), so `init()` runs without the server and prints the usual stderr line (C++, C API, the
  examples' `--bind ""`); `announce_interface_for_bind("")` is loopback.
- A producer bound to one interface's address (or to 127.0.0.2) wrote a registry file; local consumers listed it at
  127.0.0.1:port and were refused. `registry_for_bind` (C++) and `registry_for_address` (Python `Announcer`) write
  the file only for 0.0.0.0 and 127.0.0.1 (Python also a dual-stack `::`, not on Windows); such a producer is found
  by multicast only, one on another loopback address not at all (PROTOCOL 7.2, STATUS 29).
- `accept_all` ran before the pass read the connections: after a handshake snapshot longer than
  `replace_silence_ms`, a pending newcomer replaced a consumer that had kept pinging. Accept now runs after the
  reads, with the same `now`. Test hook `ServerTestHooks::handshake_delay_ms`.
- Save files and the registry file were inheritable: on Windows a child started during a save kept the handle, and
  a failed save could not remove its partial file. They are opened with `N` (Windows) / `e` (POSIX).
- `export_chrome_json` dropped the names of standalone flow points (a Flow record has no NAME item); it now writes
  the point's name or its loc name to `args.name`, as the wire does.
- The encoder cut names, arg strings and message text at 4096 bytes without setting TRUNCATED; it sets it now. The
  in-process Chrome export still writes such strings whole (decision 40).
- A torn read of a slot's `TierCov` (a discard in flight, or the reset in `attach_slow`) could send `TierCoverage`
  with t_last = 2^64-1; times still at their sentinel are skipped. Test hook `g_snapshot_coverage_test_hook`.
- Tests, each failing with the behavioural lines reverted: the new process `svkt_client_bind_tests` (empty address
  refused; bind 127.0.0.2: connectable, no registry file); `test_server` cases for the replace rule, inheritance
  (Windows: a child started from the save hook with inherited handles; Linux: `FD_CLOEXEC` on `/proc/self/fd`),
  truncation flags and flow names, the torn coverage read; Python registry tests (`test_discovery`).
- Checks (Windows, MSVC 19.52, Release): warning-clean; client ctest 15/15 (`svkt_client_server_tests` 56/56 cases);
  Python 164 tests OK (6 skipped). Not run: Linux (the POSIX file modes, the `FD_CLOEXEC` check, binding 127.0.0.2),
  the perf gates, a real `::` listener in Python. Not done: reloading the slot's track after the coverage loads (a
  small over-claim, STATUS 32); `fopen_utf8` and the reader's `open_file_utf8` stay inheritable for other callers.

### 2026-11-29: fibers, C config and client locks: no freed-memory access, leave by identity, fork-safe system info

- Untracked fibers (fiber table full) kept their context inside the Fiber object (`fallback_`). A zone begun on one
  and ended after `~Fiber` (supported: the Fiber destroyed inside its `FiberScope`; a fiber zone ended after
  `svkt_fiber_destroy`) read and wrote freed memory in `end_common`. They now take a context from a side pool
  allocated at `init()`: max(64, `max_fibers` / 4) contexts of 64 bytes, claimed next-fit like table entries, freed
  only with the global state; with the pool full a Fiber is inert (counted in `Global::fibers_inert`, decision 42).
  `Fiber` loses its 64-byte buffer (ABI change). This also removes the freed-memory write of STATUS 7. Test
  (`test_fibermeta`): an untracked Fiber placement-constructed in a buffer, the zone ended after `~Fiber`, the buffer
  unchanged (modes 0 and 1); nested depths 0, 1, 0; a stale zone on a reused context; pool full gives an inert
  Fiber. Not run against the old code (the test needs the new fields); that it fails there is read from the code.
- `TracedPromise::svkt_leave` popped the innermost context-stack frame whatever fiber it belonged to. After a nested
  coroutine's exception escaped through a rethrowing `unhandled_exception()` with its frame alive, an outer
  coroutine's `co_await` popped that frame instead of its own, and the outer fiber stayed entered on the thread for
  good; `FiberScope` had the same cause. `detail::fiber_leave_to(track)` leaves by identity (frames above its own
  first, at most 16, no lock or allocation); the C API's `svkt_fiber_leave` stays positional. Test (`test_coro`):
  11 of 23 assertions fail without the fix. Left: events between the catch and the enclosing coroutine's next
  suspension still record on the escaped fiber's track (DESIGN 1.8, STATUS 7).
- `svkt_config` ended in 4 bytes of implicit tail padding on 64-bit (and MSVC x86), so the next appended 32-bit field
  would have been read from an older caller's padding. New `reserved0`, a `static_assert` in `c_api.cpp` and a C99
  check in `test_c_api.c`; `svkt_init()` refuses a `struct_size` that does not reach `process_name` (0 included);
  `SVKT_C_API_VERSION` 4. Test: struct sizes 0 and 4 refused, an older layout with garbage after it takes the
  declared fields and defaults for the rest.
- README: the AsyncZone snippet ran the command only while tracing was active; it now uses
  `std::optional<svkt::FiberScope>` and runs `execute()` always (a `FiberScope(Fiber*)` overload: decision 41).
- `atfork_prepare` did not hold the application system-info mutex: a child's `set_system_info()` or a copy of the
  entries could block for good on a lock owned by a thread that does not exist there. It is held across `fork()`
  (POSIX test: a thread churning 4 KB values, 40 forks, each child sets and reads entries; compiled only, not run).
  Left: the handlers are registered at the first successful `init()` only (decision 43).
- A recording signal handler that interrupted a first-use location registration on its own thread and used a new
  site locked the non-recursive `locs.mu` again (hang; SIGABRT on MSVC). `tl_loc_reg` / `LocTableLock` mark the
  registration; such an event records under the reserved location "<svkt: site first used in a signal handler>".
  Test (`test_pool`, hook `g_loc_reg_test_hook`): SIGABRT without the fix.
- Checks (Windows, MSVC 19.52, Release): warning-clean; client and example ctest 22/22 twice; findings 2, 3 and 6
  fail with their fix reverted; WSL g++ 12 / clang 15 `-fsyntax-only -Wall -Wextra -Wpedantic` clean (also the C
  test as C99). Not run: the POSIX fork test, Docker, the heap variants under ASan, the perf gates (the side-pool
  claim adds work to Fiber creation on a full table: "fiber table claim ... full table is O(1)" and `fm_cost` to be
  re-measured), the cost of the identity check per suspension.

### 2026-11-29: reader discovery, connection and ssh listing: hostile or unusual setups no longer hang or mislead

- Discovery listed every local producer at 127.0.0.1, also one in a Linux bridge container (same boot_id) that
  listened only at its container address. A local producer is now listed at 127.0.0.1 only once it was seen on
  loopback (a 127.x source or its registry file), otherwise at its datagrams' source; a local entry moves only to
  loopback or another of this machine's addresses, never to an announcement from elsewhere (PROTOCOL 7.1).
- `Connection::responses_` had no bound (`svkt capture` never takes them): at most 1024 are kept, the oldest half
  dropped and logged once.
- The registry scan checked a file's size by name and then opened it with a blocking `fopen`: another user could
  swap in a FIFO and hang the discovery thread and `stop()`. POSIX opens with `O_NOFOLLOW | O_NONBLOCK |
  O_CLOEXEC`, `fstat` on the descriptor, regular files of 1-4096 bytes only. The ssh listing got a silence watchdog:
  a login that prints nothing for max(15 s, 3 list intervals) after its first header is ended, reported as failed
  and retried (the remote `od` may stay blocked there).
- Dead-pid pruning judged pids in the consumer's own PID namespace, so a root consumer in a container sharing the
  directory deleted every live host producer's file. A file of a pid not alive is hidden, and deleted only when it is
  the consumer's own user's (POSIX euid) and at least 60 s old. Left: a same-uid consumer in another namespace
  (STATUS 29).
- `Connection::stop()` waited for a blocking `getaddrinfo` (10-15 s with a name server that does not answer): a
  host name is resolved on a detached helper thread that shares only a result; the connection thread polls it and
  `stop_` every 5 ms. Test seam `net::resolve_hook`.
- Tests: a local non-loopback source keeps its address, a registry entry switches to loopback, the prune grace
  period, a FIFO and links in the registry (Linux), a silent listing (`fake_ssh` mode `stall`, about 15 s), a
  Response flood (10001 kept before), a stop during a slow lookup (2.99 s before). All but the registry-switch and
  FIFO cases fail on the old code.
- Checks (Windows, MSVC 19.52, Release): warning-clean, `reader_tests` 157 cases; WSL g++ 11 / 12 compile clean,
  and a g++ 12 binary ran the 9 discovery cases. Not run: Docker, the ssh stall and slow-lookup tests on Linux, a
  PID-namespace container, a real sshd (`svkt-ssh-e2e`), the perf gates.

### 2026-11-29: svkt CLI: bounded capture drain, orderly stop on more signals, safe convert output, saturated info times

- `capture` popped a connection until its queue was empty. With a producer at least as fast as the output (an
  NTFS-compressed folder, about 5 MiB/s after about 490 MiB) Ctrl+C, `--seconds` and the status lines stopped
  working (a 3 s capture ended after 8.2 s without a status line) and other producers starved; on a full disk it
  spun popping and discarding. Now bounded round-robin passes (`svkt::cli::drain_pass`, 8 MiB or 50 ms per
  connection, at least one batch; a refused write ends the pass); the final drain stays complete unless a second
  stop request comes; status lines are scheduled from now. With the same probe: status lines at 1.17 s and 2.27 s
  during the stall, the loop ended at about 3 s, then the 16 MiB queue was written.
- Only SIGINT was handled: SIGTERM, SIGHUP, Ctrl+Break and closing the console ended a capture without its queued
  tail and without StreamAlignment records. They take the orderly path now; a second request skips the queued rest,
  a third ends the process; a signal ignored at start (`nohup`) stays ignored; the console-close handler waits up to
  about 4.5 s. Test: the CLI as a child process against a stand-in producer (Windows: STATUS_CONTROL_C_EXIT and a
  file that did not load before the fix).
- `convert` opened its output with `wb`, so a failed write truncated an existing file, and with `convert x.svkt -o
  x.svkt` that file was the only copy. An existing regular file is now replaced through `<out>.<pid>-<n>.tmp` and a
  rename (POSIX mode bits copied); a new output is removed on failure; symlinks, devices, FIFOs and a directory that
  takes no new file are written in place (DESIGN 3, decision 25). `cli_smoke`: no temporary file left; on Linux a
  convert under `ulimit -f` must leave the input's SHA-256 unchanged.
- `info` negated INT64_MIN in `fmt_ns` and subtracted saturated timeline ends unsaturated (UB; printed "timeline
  span: -1 ns"). Unsigned magnitude and `sat_sub` / `sat_add`. Test: a file with INT64_MIN / INT64_MAX offsets.
- Checks (Windows, MSVC 19.52, Release): warning-clean; `reader_tests` and `reader_cli_smoke` 3 runs; the signal and
  offset tests fail on the old `main.cpp`; WSL g++ 11 / 12 and clang 15 syntax checks clean. Not run: the POSIX
  signal test and the `ulimit` block on Linux, console close / logoff / shutdown, throughput to a fast disk.
  Left: `convert x.svkt -o x.svkt` of a file with a corrupt frame still replaces it with the part before the
  corruption and exits 0 (STATUS 30).

### 2026-11-29: viewer timeline: band hit test, reused fiber slots, flow cache LRU, one-line names

- Pinned band: a band row cut off at the band's bottom (a deep pinned fiber or a counter) took hover, click,
  double-click and the menu from the visible zones of the rows scrolled under it. The band pass uses the mouse only
  above its bottom line.
- The arrangement kept bare track indices: a retired fiber slot reused for another fiber put that fiber into the
  arranged section (and the focus view) and left a gap in its group. Entries keep the `Track::id` and are dropped
  when it changes (checked when `track_reuse_generation` changes). STATUS 25 (d) for the rest.
- Back / Forward to a problem item on a retired or reused fiber slot un-hid, expanded and scrolled to an unrelated
  fiber: history entries keep the track id and such items are skipped.
- The `flows_of` cache was round-robin: hovering over 3 new zones evicted the selection's entry and re-ran the full
  `zone_flows` scan of a long zone every few frames. It is LRU.
- A reveal of a fiber that packing leaves out (only a message, retired, no lifetime) forced 2 full re-packs per frame
  of the zoom animation; `fiber_packable` is shared by packing and the reveal.
- A thread renamed after it was pinned could not be unpinned from its label menu: thread pins are found by track and
  follow its label.
- Producer names with `\n` or other C0 control bytes were drawn as several lines over other rows: single-line
  timeline text stops at the first C0 byte or DEL (`one_line`; also the Threads and fibers list). C1 is drawn.
- `std::clamp` with crossed bounds (UB, asserts in debug STLs) in the ruler readouts and the histogram labels of a
  narrow area.
- Checks (Windows, MSVC 19.52, Release): warning-clean; `svkt_viewer_tests` 78/78; a build with the first six fixes
  reverted failed all six regression tests. The clamp case only runs the path (Release cannot detect it; no Debug
  or `_GLIBCXX_ASSERTIONS` build). Not run: Linux, the band, names and pins by hand, a live session under a budget.

### 2026-11-29: viewer: safe saves, find by exact name, bounded save responses, settings file fixes

- `--memory-budget-mb` / `--ingest-budget-ms` were saved to `viewer.ini` with the first change of any setting (the
  App sets them before `PrefsFile::load` copied the caller's values into the saved ones), and later runs evicted
  under that budget. `load()` builds the saved values from the file and the defaults only.
- Save session / Export onto a `.svkt` still being loaded truncated it under the reader on POSIX (the unread rest
  lost). `App::request_save` refuses a target that `std::filesystem::equivalent` finds among the unfinished file
  sources, at the request and again when the save runs; the dialog reopens with the reason. The save dialog asks
  before it replaces an existing file. Not fixed: a failed save over an existing file still leaves it partial
  (`save_svkt` writes in place; decision 25).
- "Find all with this name" and Statistics row clicks searched a 255-byte-cut, case-insensitive substring that also
  matched arguments, and the "<unnamed>" row found nothing. `FindJob::start_name` matches the exact full name, the
  "<unnamed>" row lists the unnamed zones (`StatsRow::unnamed`), `FindJob::restart` keeps the mode.
- A connection's save responses were kept without limit and logged whole (up to 64 KiB each): 8 are kept per
  session, each cut to 512 bytes.
- An unreadable or over-64 KiB `viewer.ini` was replaced by defaults at the first change. One that cannot be read
  whole (over 1 MiB, unreadable, not a regular file) is no longer written in that run.
- Two viewers reverted each other's settings: each write re-reads the file and applies only this run's changed keys
  (last writer wins per key, no lock); the temporary file is `viewer.ini.<pid>.tmp`.
- Checks (Windows, MSVC 19.52, Release): warning-clean; `svkt_viewer_tests` 76/76, `viewer_selftest`; with each fix
  disabled the 5 new test cases fail. Not run: Linux (the POSIX truncation itself), the dialog text by hand, two
  viewer processes (two `PrefsFile` objects in one process only); the response cap has no test.

### 2026-11-29: reader ingest: bounded id tables, streams per source and duplicate scans; save during a history

- Per-session producer id tables grew to 2^20 entries for one high id: 8 MiB per session, 32 GiB from a file of
  ~200 KB with 4096 sessions. `IdMap`: the dense vector grows only with the entries stored (4 slots each plus 256),
  other ids go to the hash map, which `lookup()` consults for any id; the tables count in `memory_usage()` (32
  sessions: 268,561,025 bytes with the old growth rule, under 4 MiB now).
- `ZoneLane::merge` and the overflow rows scanned every zone at one timestamp per late or overflow zone. Now an early
  stop at the first old zone beginning at or after the new one's end, an index after 32 candidates (at most 256
  entries per key), the overflow duplicate scan capped at 256 per row, a binary-search insert position (equal zones
  go after the existing ones), overflow inserts time-sliced every 256. 80k + 80k late zones: 15.5 s and 52 s -> 0.39 s;
  40k overflow zones at one timestamp: 12.1 s -> 0.06 s.
- Hellos of ever new instances created unbounded streams, and the alignment pass is O(streams^2): 20000 Hellos took
  49 s. At most 4096 streams per source (next to 4096 sessions): a further new instance counts as malformed, is
  logged once, and its session's messages are dropped up to the next Hello; 0.53-0.58 s (PROTOCOL 8).
- `flush_pending()` skipped streams inside a history, so a save or export during a load or a live history held none
  of their zones, without an error. It merges them now; a save / reload / Chrome JSON test checks the counts.
- The overlapping catch-all overflow row: after one long zone every insert and lookup walked the zones within
  `max_duration`. Direct insert once it may overlap; lookups skip blocks and 64-zone groups that end before t0;
  `max_duration` shrinks on eviction. 100k inserts 7.5 s -> 0.01 s; 2000 lookups 1.16 s -> negligible.
- Checks (Windows, MSVC 19.52, Release, reader only): warning-clean; `reader_tests` 160 cases; with the old
  `src/reader` 7 new cases fail; the indexed merge matches a brute-force reference in 60 random rounds. Not run:
  g++ / clang, `reader_cli_smoke`, the viewer (which calls `first_visible` on the catch-all row), the perf gates.
  Left: STATUS 30 (a)-(c).

### 2026-11-29: Python client: live state, replies, locks and protocol parity

- Each live consumer's `last_end` gained one entry per source thread ever seen while it stayed connected (thread-
  per-request servers: ~100 B per request per consumer; 900 entries for 900 threads). An ended track's entry is
  dropped at its TrackEnd; an open gap is still reported.
- A peer that sent SaveRequests without reading grew the producer's outbound queue without bound (refusals were
  queued past `OUT_HIGH_WATER`, 4,068,932 B against a bound of 327,680): Responses are dropped like Pongs over the
  bound and counted in `Server.replies_dropped`.
- TrackEnd / TrackDef pseudo-records beyond `live_pseudo_max` were lost silently for a backpressured consumer, so
  ended tracks stayed alive at the viewer (a cause of STATUS 25 (c) for Python producers) and renames were lost.
  The loss sets `pseudo_lost`; the next `take_live` returns the alive tracks and `Encoder.reconcile_tracks` sends
  TrackEnd for defined tracks no longer alive and TrackDef again for the others.
- `zone(name > 4096 bytes, severity=...)` recorded Info: TRUNCATED replaced the severity bits (now `|=`).
- The clock log, the system-info entries and `init()` / `shutdown()` used plain locks: a signal handler re-entering
  `save()`, `set_system_info()` or `shutdown()` deadlocked (shutdown hung the process at exit), and on 3.8 / 3.9
  Ctrl+C could leave them held. They use `_TracerLock` (moved to `svkt/_lock.py`): re-entry raises `_Reentrant`
  (save, set_system_info) or returns (`init()` False, `shutdown()` at once). Left: a `shutdown()` re-entered while
  the outer call is `init()` returns without shutting down (docstring).
- Forced clock samples (handshakes, saves) restarted the periodic ClockSync interval, so frequent connects or saves
  suppressed ClockSync to the connected consumers; they no longer move the schedule.
- Parity with C++: SetStreamLevel above 3 silenced the stream instead of meaning Critical (clamped now); a too-short
  known consumer message closed the connection instead of being ignored; both normative in PROTOCOL 3.2 / 6. A
  failed registry-file write was never retried; it is repeated at the next announce until it succeeds.
- Checks: a test per fix, each failing on the previous `python/` (the signal-handler shutdown test hung until the
  60 s faulthandler guard); the suite 162 tests OK on Python 3.11 (6 skipped) and 3.8 (7 skipped), Windows. Not run:
  Linux (POSIX-only tests skipped), 3.9 / 3.10 / 3.12, an end-to-end test of the reconcile and of the ClockSync
  cadence. Not checked: whether `_server.py` admits newcomers before reading, as the C++ replace rule did (STATUS
  32).

### 2026-11-29: ASan + UBSan run (`docker/ci.sh SANITIZE=asan-ubsan`)

First full ASan + UBSan run since review round 6, on the tree before the pre-release review fixes (g++ 13,
RelWithDebInfo): no sanitizer report; 30 of 31 tests passed. The failure was a wall-time hang guard: the severity
overview's 100-step walk took 1.13 s under the sanitizers against ~12 ms in Release; its guards now allow 20x under
a sanitizer (`test_severity.cpp`). In this mode g++ 13 reports `-Warray-bounds` false positives inside
`stl_algobase.h` under the instrumentation: they are not fatal there, the plain builds stay the warning check
(9848553). Not run: clang 18 in this mode.

### 2026-11-29: licence and repository files for publishing

- Licence: MIT. `LICENSE` at the top level, a copy in `python/LICENSE` for the Python package, and
  `license = { text = "MIT" }` plus the classifier `License :: OSI Approved :: MIT License` in
  `python/pyproject.toml` (the table form, which `setuptools>=61` accepts; the PEP 639 form waits
  for a `setuptools>=77` floor, decision 18). The package-metadata entry below predates this
  choice.
- `SECURITY.md`: how to report a vulnerability, supported versions, and the security model (no
  authentication or encryption, what a local user or a connected peer can read and cause, the
  registry directory, SSH tunnels, untrusted input in the consumers).
- `CONTRIBUTING.md`: build, test and Docker CI commands, perf gates, the requirements for a change
  (warnings, clang-format 22, tests, docs in the same commit), the hot-path and protocol-change
  rules, commit messages. It keeps `CLAUDE.md` and `.claude/skills/` and points to them
  (decision 38: whether they stay in the published tree is still to confirm).
- `THIRD_PARTY_NOTICES.md`: what each binary contains (doctest, Dear ImGui and the parts it
  bundles, GLFW, the Roboto Medium font) with versions, origins and the licence texts.

### 2026-11-29: Python package metadata

`python/pyproject.toml`: authors (name only); classifiers Development Status 3 - Alpha, Intended Audience
Developers, Python 3 Only and 3.8-3.12; `[project.urls]` Homepage, Documentation (`python/README.md` on master),
Repository and Issues. The licence field and `requires-python` are unchanged (decision 18; no licence chosen yet).
Checks: the file parses with `tomllib` and setuptools 68.2.2 `read_configuration`; the suite ran 148 tests OK on
3.8.10 (7 skipped), 3.10.2 and 3.11.5 (6 skipped), about 40 s each (Windows). Not run locally: 3.9 and 3.12 (3.12
is the Docker CI interpreter).

### 2026-11-29: build: doctest pinned by hash; embedded, SVKT leaves the parent's settings alone

- doctest 2.5.3 as a release archive pinned by `URL_HASH` SHA256 (CMP0135 NEW, as in the viewer).
  2.4.12's forward declaration of `std::tuple` (doctest.h line 539) gave two MSVC 19.52 C5285 warnings in a fresh
  reader-test build; 2.5.3 suppresses 5285 itself: 0 warnings, no suppression of ours.
- `DOCTEST_NO_INSTALL ON`: `cmake --install` installed doctest, now it installs nothing (decision 17).
- `project()` has DESCRIPTION and HOMEPAGE_URL and `LANGUAGES CXX`; C is enabled only with the tests
  (`test_c_api.c` is the only C source). A C++-only consumer probe now has ENABLED_LANGUAGES `CXX;RC` (was
  `C;CXX;RC`).
- Only when SVKT is the top-level project: the default build type, the `bin/` and `lib/` output directories and
  `CMAKE_EXPORT_COMPILE_COMMANDS ON` (only if not set). Embedded, `svkt` and `svkt_cli` go where the parent's
  `CMAKE_*_OUTPUT_DIRECTORY` puts them. Side effect: a standalone soak or stress configure (which adds the repo as a
  subproject) no longer puts the `svkt` CLI into its own `bin/` (STATUS 28).
- `integration_embed_add_subdirectory` sets its own runtime output directory and fails if `svkt_cli` ignores it, if
  SVKT sets an archive output directory on `svkt` / `svkt_reader` or turns on compile commands. It now also builds
  and links a C program and a new C++ program (`tests/integration/embed/app.cpp`) against `svkt::svkt`, with the
  parent's compilers and launchers; "SVKT embedding check passed" is printed only after the build, so the test's
  pass expression no longer accepts a failed build. Time: about 40-45 s alone on Windows (was about 10 s
  configure-only), 48-79 s in a parallel ctest run, now the longest Windows ctest entry; with `svkt::reader` as well
  it took 66 s, so the reader is not linked. With the old output-directory lines put back the check failed as
  intended.
- Checks (Windows, MSVC 19.52, Release): ctest `-LE perf` 18/18 (client, viewer, reader, CLI smoke, embed); a
  fresh build with 2.5.3 has 0 warnings. Not run: Linux (g++ 13 / 14, clang 18 with doctest 2.5.3; the embed
  check's compiler and ccache forwarding with Ninja), MSVC 19.38.

### 2026-11-29: CLI prints producer-supplied text without control bytes

Text that comes from a producer (process and host names from multicast, the registry directory and ssh listings;
Hello and SystemInfo strings, clock domain, track, zone, counter and frame names, message text, producer and ssh
error text) went to the terminal unchanged, so a producer could send escape sequences. `tools/cli/main.cpp`
`tty()`: tab, CR and LF become a space (every field is printed on one line); other C0 bytes, DEL and UTF-8 encoded
C1 controls (C2 80..C2 9F) become `?`; everything else, including invalid UTF-8, passes unchanged. Applied in
`discover` (also `--ssh`), `capture`, `info` (`--tracks`) and the `--severity` listing; JSON and Chrome export
output are not touched (they escape on their own). DESIGN 3. New `tests/reader/test_cli_output.cpp`: `discover`
from a registry `.ann` file with OSC, BEL, DEL, `ESC[2J`, a C1 CSI and a tab in its names (a real UTF-8 `ä` is
kept), and `info --tracks --severity warning` on a file with ESC, BEL, CR and LF in the process name, clock
domain, SystemInfo, track, zone and message text; both fail with `tty()` turned into the identity. Not exercised:
real multicast and `discover --ssh` with control bytes (same print paths), Linux.

### 2026-11-29: load-sensitive tests made deterministic or moved behind the perf gate (STATUS 19, 24 b)

- Viewer headless tests: the `screen_pos_of` failures under load came from two wall-clock rate limits.
  `Timeline::build_layout` rebuilds a layout that cost more than 1 ms at most every 100 ms (a view change does not
  force it), and `pack_fibers` takes new data of already known fibers in at most twice per second, so a fiber
  still empty when it was packed (its zones in a later ingest slice; a slice is limited to 6 ms, which a loaded
  machine reaches) stays out of its group's rows. `invalidate_layout()` forced the layout but not the re-pack.
  This matches the failure of 2026-11-24 (the phase-2 REQUIRE of the concurrent-fibers test, the second group's
  fibers missing).
- Reproduced with the concurrent-fibers data in two slices: 150 of 300 fibers laid out at the viewer's rates and
  with the old `invalidate_layout()`, 300 of 300 with the new one. With every layout build counted as slow, a pack
  cost of at least 20 ms and 4 KiB ingest slices, "very long names render with bounded work" failed 20 of 20
  runs before, 0 of 10 after; with each rebuild or re-pack skipped at random (probability 1/2), 0 of 20 before and
  0 of 10 after.
- Fix: `Timeline::invalidate_layout()` (called only by tests) also forces a re-pack (`pack_sig`). The test helper
  `frame()` lays out anew before every frame, as on a fast machine; `frame_throttled()` keeps the viewer's rates
  for the frames after the zoom in "zoom to zone reveals a track that the layout did not show yet", since there the
  reveal must lay out by itself. The scattered `invalidate_layout()` calls are gone. The concurrent-fibers test
  now always feeds the second group's zones in a later slice, so it fails on any machine if `frame()` stops laying
  out anew (checked by mutation).
- Reader connection test: the clock offset is checked against its exact bound (|offset - expected| <= rtt/2 +
  1 us); `rtt < 20 ms` (seen at 20.04 ms) and "zones within 2 s of now" are perf gates with hang guards (rtt < 2 s,
  a deterministic lower bound on the zone times). `SVKT_PERF_CHECK` moved verbatim to
  `tests/client/perf_gate.hpp` (included by `test_common.hpp`) so the reader tests share it; new ctest entry
  `reader_tests_perf` (label perf, RUN_SERIAL, `SVKT_PERF_GATES=1`).
- Metrics test: `sys.cpu %` max >= 50 (seen at 47 %) is a perf gate with a plain `max > 0`. Its case joined the
  perf suite, so the sample-count gates are enforced by `svkt_client_metrics_tests_perf` for the first time.
- Unchanged: the ServiceTimer sub-millisecond bound (already a perf gate), the no-allocation count (already
  `written + dropped_no_chunk`), the tiers "no silent holes" test (item 10).
- Checks (Windows, MSVC 19.52, Release): ctest `-LE perf` 16/16; 20 consecutive runs each, on a machine busy with
  other builds: viewer, metrics, noalloc, unit and reader tests 20/20. Not run: the perf gates with
  `SVKT_PERF_GATES=1` (including the newly enforced ones), Linux, the stress harness build.
- Seen on the way, not changed: a fiber whose track record arrives before its zones stays out of its group's rows
  for up to 500 ms in a live session (STATUS 27).

### 2026-11-29: public headers before publication

- `include/svkt/version.h` (C and C++): `SVKT_VERSION_MAJOR` / `MINOR` / `PATCH`, `SVKT_VERSION_STRING`,
  `SVKT_VERSION_NUMBER(a, b, c)` = a*1000000 + b*1000 + c and `SVKT_VERSION`; included by `svkt.hpp` and
  `svkt_c.h`. The Hello library string, the Chrome export's `otherData.producer`, `svkt gen` and the viewer's
  synthetic source are built from it. `svkt_client_version_tests` checks it against the CMake `PROJECT_VERSION`
  and the saved and exported strings; `python/tests/test_version.py` checks `svkt.__version__` and
  `pyproject.toml` against it. A deliberate mismatch (0.1.7) fails both.
- C API version 3: `svkt_stats` starts with `struct_size`, set by the caller; `svkt_get_stats` writes at most that
  many bytes (nothing for NULL or a size below the field) and returns the count in `struct_size`, so a newer
  library with more counters no longer overruns an older caller. New `svkt_c_api_version()`. `test_c_api.c`
  covers the full, an older smaller, an unset and a newer larger size and a NULL pointer.
- Zone macros declare their location before the `static_assert`, so a zone as the body of an unbraced `if` /
  `else` / `for` does not compile (MSVC 19.52: C2065 undeclared `svkt_zone_<line>_loc`, also with
  `SVKT_MIN_COMPILE_LEVEL=2`; with `SVKT_ENABLED=0` it compiles and does nothing). Before, it compiled and the zone
  ran unconditionally (confirmed with the old header on MSVC). `macro_patterns.inc` gained a braced zone in an
  `if` and a named zone in a loop.
- `svkt.hpp`: `#error` below C++20 (`_MSVC_LANG` or `__cplusplus` <= 201703, so g++ 10's 201709 passes); the
  hot-path comment matches the code (bounded ~50 us pool-lock try, the drop counted in `events_dropped_no_chunk`;
  what may wait for the pool lock, STATUS 5); every `Stats` field documented; 0.x and the provisional flow
  interface marked (decision 31; nothing renamed).
- `svkt.hpp` and `svkt_c.h` are ASCII-only (no C4819 with `/source-charset:.932` / `.936`; the old header gave it).
- `svkt` links `svkt::protocol` PRIVATE (`svkt::internal` INTERFACE): `src/common/svkt/*.hpp` is no longer on the
  include path of `svkt::svkt` users; the embed check passes.
- Checks (Windows, MSVC 19.52, Release, full tree): 0 warnings outside `_deps`; ctest `-LE perf` 32/32; Python 151
  tests OK (6 skipped). Not run: g++ 13 / 14 and clang 18 (the C++20 `#error`, `test_c_api.c` under `-std=c99
  -Wpedantic`, the reordered macros under `-Wshadow`), MSVC 19.38, the perf gates, the soak and stress builds.

### 2026-11-29: CI: SHA-pinned actions, Linux Debug job, Python 3.8, ASCII header check; Debug and ASan in `docker/ci.sh`

- Every action is pinned to a full commit SHA with its tag in a comment: checkout v5.1.0 fbc6f39, setup-python
  v6.3.0 ece7cb0, ccache-action v1.2.26 e91f318, msvc-dev-cmd v1.13.0 0b201ec; each is the commit the previous
  floating tag pointed at, so nothing that runs changes. `permissions: contents: read` was already set.
- New Linux matrix entry "g++ Debug" (the runner's g++ 13, `BUILD_TYPE=Debug`, its own ccache key
  `linux-gcc-debug`, 1G). The Python jobs run 3.8 and 3.12 on ubuntu-24.04 and windows-latest (setup-python's
  manifest lists 3.8.18 for Ubuntu 24.04 x64 and 3.8.10 for win32 x64); job names are now "Python <ver> (<os>)".
  New job "Source checks": no non-ASCII bytes under `include/` and `src/common/` (C4819 on CJK code pages).
- `docker/ci.sh`: the same ASCII check before configure, in every mode; `BUILD_TYPE` (default Release, the default
  run unchanged; other types in `build/linux-ci-<type>`); `SANITIZE=asan-ubsan` (`-fsanitize=address,undefined
  -fno-sanitize-recover=undefined -fno-omit-frame-pointer`, RelWithDebInfo, serial ctest unless `CTEST_JOBS`,
  `detect_leaks=1`, `print_stacktrace=1`); outside the default mode the 2M-zone viewer selftest is skipped (ctest's
  `viewer_selftest` still runs); `PERF=1` only in the default mode. TSan is not offered (it needs g++-12 and the
  `setarch` workaround).
- Checks: the Python suite on Windows with 3.8 (148 tests OK, 7 skipped, 39.9 s) and 3.10 (148 OK, 6 skipped,
  40.8 s); `bash -n`; a dry run of every `ci.sh` mode with stub tools; the workflow parses (PyYAML) and every
  `uses:` is a 40-hex SHA. Not run: hosted CI, any Docker run in the Debug or ASan mode (the clang 18 image may
  lack the ASan runtime), actionlint, Linux Python 3.8.

### 2026-11-29: coroutine sites through `svkt::coro::Site` (item 20 closed)

g++ 13.3 rejected the documented pattern `get_return_object(std::source_location loc =
std::source_location::current())` at `-O0` ("taking address of an immediate function", GCC PR 110855), so a Debug
build on Ubuntu 24.04's default compiler failed in the repo's own example and tests. g++ 11.4, 12.3, 14.2 and clang
18.1 compiled it at `-O0`; g++ 13 at `-Og` and above. The bad expression sat in the application's own promise, so
the library could not hide it behind an `#if`.
- `svkt_set_site()` takes `const svkt::coro::Site&`. `Site` holds a source location's function name, file name and
  line; a `std::source_location` converts to it implicitly. The pattern is now `Task get_return_object(
  svkt::coro::Site site = {}) { svkt_set_site(site); ... }`. Its constructor's default argument is
  `std::source_location::current()`, on g++ >= 13 `__builtin_source_location()` (the builtin that `current()`
  wraps, not consteval; g++ 11 / 12 return `const void*` from it and keep `current()`). The g++ branch reads the
  `_M_function_name` / `_M_file_name` / `_M_line` fields the builtin requires (a compiler contract, documented).
  Existing `svkt_set_site(std::source_location::current())` calls still compile. Updated: `examples/
  coroutines.cpp`, `tests/client/test_coro.cpp`, `tests/stress/fm_cost.cpp`, the `coro.hpp` comments, DESIGN.
- Rejected, each with the same g++ 13 `-O0` error: a constexpr constructor with `current()` as default argument, an
  aggregate with a `current()` default member initializer, `current()` in a promise constructor's default
  argument, a template `get_return_object`; a consteval constructor taking the builtins fails at every level.
  `__builtin_FUNCTION()` gives only the bare name on g++; `std::bit_cast` of the builtin relies on libstdc++'s
  layout.
- New test case "svkt::coro::Site: the caller's location, like std::source_location::current()".
- Also: `detail::awaited_promise()` returns from every `if constexpr` branch (MSVC `/Od /W4` C4702 reproduced with
  the old header on 19.52, gone on 19.52 and 19.38); `TracedAwaiter::await_suspend` compiles its try / catch only
  under `__cpp_exceptions` or `_CPPUNWIND`, so `coro.hpp` builds without exceptions; `coro.hpp` is ASCII-only.
- Checks: g++ 13 at `-O0 -g` and `-O2`, g++ 14 and clang 18 at `-O0` compile `test_coro.cpp`, `coroutines.cpp`
  and `fm_cost.cpp` with 0 warnings (`-Wall -Wextra -Wpedantic`); a TracedPromise source builds with
  `-fno-exceptions` on g++ 13 / 14 and clang 18 and with MSVC 19.52 / 19.38 without `/EHsc` (no C4530). A runtime
  probe gives the same function, file and line as `current()` on g++ 13 / 14 and clang 18; MSVC 19.52 gives
  function, file and line in `get_return_object()`, 19.38 only the function (unchanged). Windows ctest `-LE perf`
  21/21, `svkt_client_coro_tests` 11/11 cases. Not run: the test binaries on Linux (one-file compiles and the probe
  only; the hosted Debug job will cover g++ 13 `-O0`), g++ 11 / 12 with the `current()` fallback, clang 15,
  `fm_cost` as a binary, the MSVC 19.38 test run.

### 2026-11-29: seq floor for threads attached before a consumer connects (decision 34 closed)

A thread attached before a consumer's history cut with no record in the history (registered pool workers; the
workflow "start the application, connect the viewer, then trigger processing"; a thread whose records had aged
out) had no seq cursor. Its records lost from tier 0 before the live walk reached them were neither streamed nor
reported as `Dropped`, which contradicts PROTOCOL 3 / 4. Probe (tiers 4 / 2 / 1 MiB; the thread writes 5000
Detail zones, a filler overruns tier 0, the thread writes 10 more): 914 received, 0 Dropped, 4096 unaccounted;
the same when the thread exits, when the loss falls while the history is sent, and for Important records still
in tier 1 (not recovered, since no gap existed).
- `ThreadSlot::seq_floor`, stored (release) by `close_writing()` right before the closed-list push; attach resets
  it to 0 under the pool lock. One store per chunk switch, nothing per record. `Streamer::start()` reads the floors
  of the slots that are Active with `t_create` before the history start, after the hold that reads `hist_ck_` /
  `hist_start_ticks_` and before the snapshot, in bulk-lock batches of 256 slots (16 B per slot per connection).
  The floor becomes the source's baseline when the source is created: in `source()`, `exit_source()` and
  `suspect()`. `history_step()` uses `seq >= cursor`, so a snapshot record exactly at the floor gives the cursor its
  real end time. `Dropped` is sent with `t_from = min(gap start, t_to)`. DESIGN 1.2, 1.3 "Seq floor", 1.7.
- Why before the push: storing after it breaks invariant (b): an owner descheduled between push and store leaves
  a stale floor while its chunk is already drained, which over-reports (with that variant a test that parks the
  owner there reports 5310 instead of 5010). Why after the counter hold: floors read before it leave the gap for
  a thread that attaches in between. Why before the snapshot: floors read after it skip records closed in between
  (0 of 100 streamed with that variant).
- Tests (`test_server.cpp`): attached with nothing recorded (alive, exits, Important records recovered, loss while
  the history is sent); exits before any of its chunks is walked (`exit_source`); listed chunk recycled while the
  thread stays idle (`suspect`); records closed right after the snapshot (a guard of the read order; passes on the
  old code); the owner parked between push and un-publish by a test hook (no over-report, no duplicates). Records
  are identified by an argument, not by (t0, t1), which is not unique with 100 ns QPC ticks. Mutation runs: each
  test that targets a part of the fix fails without it (exit test 0 received, 0 dropped, no TrackEnd; suspect test
  0 of 200; after-snapshot test 0 of 100; store after the push 5310 instead of 5010).
- After the fix (Windows, MSVC 19.52, Release): Detail received 914 + Dropped 4096 = 5010 (alive, exits, during the
  history); Important received 5010, 4096 of them recovered; owner parked at the cut with 300 pre-cut records lost:
  5010, no over-report; no overrun: 400 of 400, 0 Dropped. Client ctest 13/13; `svkt_client_server_tests` 5 x
  52/52; the 9 floor tests 30 more times without a failure.
- An independent review of the change found the mechanism sound and only test and documentation gaps (the
  `exit_source()` / `suspect()` application untested, a test that passed without the fix, the (t0, t1) identity,
  two DESIGN sentences stronger than the code); all addressed above.
- Behaviour change: records at or below a floor lost between the cut and the snapshot's copies are accounted only
  by `TierCoverage`, no longer also as `Dropped`. One contrived interleaving (pinned tier-0 head, discard behind it,
  the snapshot ageing the chunk out) skips records still in tier 0; they stay accounted as coverage (DESIGN 1.7,
  STATUS 26; from reading the code, not reproduced).
- Not run: the three Linux compilers, TSan, `ctest -L perf`. Not checked: the Python client's own streamer.

### 2026-11-28: records larger than the u16 record size (branch `record-size-cap`)

Found while reading the minimal model of the pool: `emit_w()` wrote `size` unmasked into the first header word
(`size | kind << 16 | ...`) and checked it only against the chunk (`emit_new_chunk`, `size > chunk_size`). With
`chunk_size` >= 64 KiB and a chained payload past ~65.5 KB (`.args<B>` / `.name<B>` with a large B, or a C
`svkt_args` used without `svkt_args_init`) the stored size wrapped and bits 16+ landed in `kind`: every scanner then
stopped in that chunk (records after it lost uncounted) or parsed payload bytes as records (forged kinds and locs).
A check only at the chunk switch would not have closed it: in a chunk over 64 KiB such a record fits the room
left. Demotion already checked `rec::kMaxRecordSize`. Also: TLV u16 lengths in `enc::name` / `arg_str` /
`arg_exact` wrapped for strings over 64 KiB, and `.args<B>` with B near 2^32 wrapped the uint32 `kEnd` sum (a
too-small stack buffer). Fix: `detail::kMaxPayloadBytes` = 32 KiB in `svkt.hpp`, static_asserts on `C::kEnd`,
on each call's B and on `Store`'s N; `emit_w()` sends `pl_len > kMaxPayloadBytes` to `emit_new_chunk()`, which drops
it (`events_dropped_no_chunk`) without switching chunks; static_asserts in `core.cpp` tie the cap to
`rec::kMaxRecordSize` (after demotion's +16) and to `proto::kMaxRecordBody` (+4 per arg x 255, +33). New
`svkt_client_record_size_tests` (1 MiB chunks): oversized instants / zones dropped and counted, the records around
them intact, a payload of exactly the cap survives demotion by copy and encoding; it fails without the fast-path
check (records after the big one lost, a forged Counter). Perf gates pass. Not done (separate items if wanted):
`WireEncoder::ensure_loc` resizes by an unvalidated loc id, the encoder cuts strings at 4096 bytes without
TRUNCATED, and records removed by `Writer::end_record` are not counted.

### 2026-11-26: problem counts walked every track on every live frame

Reported: the live viewer on a coroutine-heavy application at 100k-200k events/s was still choppy. `perf` on the main
thread of a second (headless) viewer on the same producer: 44% of the main thread in
`Timeline::update_problem_counts`. It summed `Track::warning_count` / `error_count` over all tracks and was throttled
only while the track count stayed the same; the application creates ~5,300 fiber tracks per second (474k after 88 s),
so it ran every frame and grew with the trace. Now `TraceModel::count_severity` keeps `Stream::warning_count` /
`error_count` next to the track counts (a track never changes its stream), `problem_counts` and
`total_warnings` / `total_errors` read those (O(streams)), and the throttle is gone. Live A/B with a 1 GiB budget
(`--frame-stats`, 90 s): p50 8.6 -> 4.0 ms, p95 15.3 -> 7.2 ms. `--frame-stats` lines now print the track count.

Second part, same day: under the budget the model grew to 3.8 then 7+ GiB and frames took > 2 s. Each dead fiber track
stayed at ~0.9 KB after eviction (~4.7 MB/s of memory no eviction could free: the budget was exceeded by empty
tracks alone after ~3.5 min), and every eviction slice walked all tracks several times (`memory_usage` x3+, the time
base, `evict_horizon`, `prune_slice_index`): 200-300 ms per budget call at ~400k tracks, so eviction fell behind for
good. The maintainer chose to remove dead tracks; implemented as retirement in place (no null slots, which ~85 viewer and
CLI sites would have dereferenced): per-stream held lists with eviction keys, a per-track memory cache, ended fibers
retired once a horizon passes their end and their slots reused by new fibers of the same kind (DESIGN: memory budget).
A first live run retired nothing: low steps keep fiber slices, and the slice rule ("retained for sure" after the
horizon of everything) plus a single key made every low step visit all fibers between the horizons; the horizon of
everything never moved. Fixed with a separate low-step key and a slice rule by the low horizon (with a lookup below
it). `svkt_example_load_gen --fiber-every N` (new) reproduces the load. Live, load_gen at 150k events/s and ~6k
fibers/s, 1 GiB, 120 s: master 1.4M tracks and 3.8 GiB after 227 s, budget calls up to 1.7 s; now flat at ~1035 MiB
and ~455k slots (295k fibers retired), budget calls 4-9 ms (max 180 ms). Frames stay draw-bound in that load (tens of
thousands of fiber rows in view, ~10 fps, as on master). Regression test: r4 "a steady stream of short-lived fibers"
(fails without retirement: over the budget in 27 of 28 rounds).

### 2026-11-26: viewer: go to a thread name or fiber group from the "Threads and fibers" list

Requested: with hundreds of tracks, a quick way to find one without hiding all the others.
- Double-click a name in the list, or right-click it, *Go to in timeline* (`Timeline::go_to_name`): the rows
  scroll (the time range stays) to the name's first laid-out place from the top and its label is marked for a
  moment; again for the same name goes to the next one below (a thread name in several processes or shared by
  several threads, a fiber group per process), then from the top. A pinned one scrolls the band; in a collapsed
  process or fibers section its header is the place. The name is shown again if hidden; when nothing of it is laid
  out the focus on an arrangement is left and a hidden process holding it is shown. Idle tracks (*Hide idle
  tracks*) have no row: nothing moves.
- A single click on a name now toggles it after the double-click time (shown at once in the list, the checkbox
  still toggles at once), so that a double-click leaves the filter unchanged. The row's context menu also has
  *Show* / *Hide*.
- Headless test "going to a thread name or fiber group ...". DESIGN 4 "Track filter", README.

### 2026-11-25: overview strip froze the live viewer for seconds (branch `overview-severity-sweep`)

Reported: the live viewer on a coroutine-heavy application (2.1M zones, ~83 threads and thousands of fiber tracks,
4.7k errors and 781 warnings, many in failed request fibers) was smooth but froze now and then. Measured
on the running viewer (3 min of `perf` on the main thread plus a 20 ms `/proc` poller): two freezes of 6.1 s and
7.9 s with the main thread on CPU throughout and no frame drawn, ~113 s apart; both entirely in
`Timeline::draw_overview` -> `severity_columns` -> `find_next_severity`. The rebuild throttle (max(250 ms, 20 x
cost)) made a 6 s rebuild recur every ~2 minutes. The samples classified by address: ~37% a linear walk of
`flow_index_` with a point lookup per entry (the index has no per-block severity, and with no hit yet in a call
nothing bounds the walk: long-lived threads counted only through an error message had their whole flow tail
walked every call), ~30% the per-track count check over every track per call, ~30% the per-problem-track lane
searches; about 1,600 calls per rebuild (a search per marked column, errors then warnings).
- `TraceModel::severity_columns(t0, t1, columns, track)`: per column the highest severity of the items
  `severity_items(t0, t1, Warning, track)` reports, in one pass; both run on one private visitor
  (`for_each_severity_item`), so the strip is the bucketed items by construction. The viewer's `severity_columns`
  forwards to it.
- `Track::flow_problem_count()` (32 bits in the padding after `dirty_`, so a track does not grow: the r4 memory
  floor test caught the 8-byte version): standalone flow points with a severity, kept at `add_flow_point` and
  `drop_flow_point`; `find_severity` and the visitor walk a flow index only when it is nonzero.
- The overview rebuild is throttled on width changes too (a window or splitter drag rebuilt it every frame); only
  the first build is immediate.
- Rejected: a per-track sweep with track-restricted `find_next_severity` (it still walks the flow tail and the
  stream's messages per track); severity bits in `FlowIndexEntry` (cleaner block skipping, but needs the epoch
  field narrowed, decision 27); per-track problem-time indexes (new invariants at ~20 count sites).
- Tests (`test_severity.cpp`): columns equal the bucketed items (every item kind, a second stream with a user
  offset, an overflow row, a zone-bound and a standalone error flow point, sub-ranges, one track, range ends on
  items, after eviction); the flow problem count through duplicates and eviction; the freeze's shape (a thread
  with one early error message and 300k plain flow points, 20k quiet fibers, 3000 failed fibers): 800 columns
  0.2 ms (was 0.54 s with the old code on the same model, measured on the base tree), 100 E-steps 12 ms (was
  70 ms).
- Live check on the same application (one run each, the old and the new viewer one after the other as a second
  consumer, `--screenshot --wait 90 --frame-stats --memory-budget-mb 1024`, ~11M events, 3.9-4.1M zones, software
  GL): seconds whose slowest frame was > 100 ms beyond ingest 26 (worst 1054 ms) before, 19 (worst 419 ms) after;
  a profile of the new viewer shows no severity search. Swap was nearly full during both runs (other viewers
  running on the machine); a rerun of the new viewer without that pressure (150 s, 5M events, 2M zones, under the budget): p95
  4.8 ms, worst 119 ms.
- Checks: Linux build (g++ 15, Release) ctest 16/16 non-perf; Docker g++ 13, g++ 14 and clang 18 (concurrent, 8
  CPUs each) warning-clean, ctest 29/29 each; one Python client test (`test_random_garbage_does_not_kill_server`,
  10 s wait) failed in the concurrent g++ 13 run only and passed 3 of 3 solo. Not run: the Windows MSVC build, the
  perf gates.
- Left: STATUS 24 (searches still O(tracks) per call; the live run over the budget not repeated without memory
  pressure; a flaky headless UI test seen on the way).

### 2026-11-25: memory budget of 10-20 GB without frame stalls (branch `evict-incremental`)

Requested: a 20+ GB retention on a big PC, 10 GB on the development PC, with the viewer still fluent. Measured first
(new `svkt_viewer --screenshot --wait S --frame-stats`, `svkt_example_load_gen --rate 1500000`, ~100 MB/s):
every eviction pass froze one frame for 170-240 ms at 1 GiB, 0.95-1.6 s at 4 GiB, 8.2-8.4 s at 10 GB; while the
model grew, ingest frames had 60-840 ms spikes. Phase timers at 4 GiB (13M flow points): `compact_flows`
0.9-1.2 s of a ~1.3 s pass, `evict_horizon` 20-350 ms (one 400 MB step), `compact_payloads` 115-140 ms when it
fired, and the first push into the exactly sized `flows_` after each pass reallocated it (120-300 ms); the
flow id table's doubling 120 ms. Design reviewed independently before implementation (relocation of points
and wrapping sequence numbers dropped in favour of a slab with slot reuse; a range-cursor rule that leaked
straddling zones' points replaced by the sweep below, re-checked by the same review).
- `FlowPointStore` (1 MiB blocks, stable handles, slot reuse, emptied blocks released), chains linked both ways,
  `FlowChainMap` in 1024 shards with backward-shift erase: a step unlinks only the points it drops;
  `compact_flows`, `evicted_flow_bytes` and the remap are gone. `flow_generation()` changes only on `clear()`.
  API: `flow_point(handle)`, `flow_point_count()`, `for_each_flow_point`, `flow_points_added()` and
  `for_each_flow_point_since` (a ring of the last 64K handles: the viewer's zone-flow cache stays incremental).
- `sweep_flows` per track after each step (cursor, earliest begin of the zones evicted, front sweep at the
  everything horizon); zone-bound points carry their zone's level and are decided without a lane lookup, also
  on tracks with unmerged data. `RelatedSearch` re-reads a zone's flow range when entries were removed.
- Zone blocks keep the lowest non-slice level (low steps skip survivor-only blocks); evicted zones are handled in
  place (copying ~1M zones per step out first was half its time); a trimmed block is reallocated only when under
  half full (halved the total eviction time with small steps).
- Payloads on two current pages per stream by whether low steps keep the item; a full arena is logged once and
  counted (`Stream::payloads_dropped()`).
- `ingest()` evicts in slices: band min(10 %, max(16 MiB, budget / 64)), steps sized to ~3 ms by the measured cost
  per byte (256 KiB - 16 MiB), ~4 ms per slice (12 ms while more than a band over the budget), one log line per
  pass. `ModelOptions::budget_without_live` (tests). `TraceModel::check_flows()` validates the flow tables.
- Tests: `test_flow_eviction.cpp` (id table against `std::unordered_map`, the point store, 24 eviction rounds
  with zone / standalone / instant / long-zone flows and a threshold change, the sliced live budget), the
  compaction test rewritten for handles plus `check_flows`.
- Independent adversarial review of the implementation (no use-after-free / lost-point path found). Fixed: a step of
  everything swept the reduced range again (every survivor between the horizons, every step); slices with large
  fixed costs shrank their steps to the floor (larger steps while over budget, and after an unfinished slice the
  next waits 20x the cost of `memory_usage()` if that is larger); id table shards never shrank (halve under 1/8);
  after a change of the level threshold, ranges with zones of either level are looked up; the viewer's flow cache
  rebuilt every frame after the recent-points ring overran; the per-pass log line flooded at small bands (now at
  most every 5 s) and the arena-full counter also counted compaction moves; `BlockSeries` trims shrink lazily too.
  Also found while checking a small trace: one 1 MiB point block that cannot be released until all its points are
  gone made a 1.5 MiB budget evict almost everything; the block being filled now grows from 64 points.
- Measured after (this PC, 1.5M events/s, one run each): worst frame 200 MiB 35 ms, 1 GiB 32 ms, 4 GiB 41 ms
  (eviction 12.3 s of 150 s, was 27 s), 4 GiB with Important trees 53 ms, 10 GB 61 ms (worst budget call 17 ms),
  10 GB with `--important-every 100` 66 ms; before: 259 ms, 1962 ms, 1746 ms, 8411 ms. Linux CI g++ 13 / 14 and
  clang 18 warning-clean; two failures only in the concurrent runs (client metrics `sys.cpu %`, a headless UI
  fiber test) passed solo. Not fixed here: STATUS item 23 (late-zone merge at 7-10 GB under that rate, the per-MB
  cost, O(tracks) per step, a test for a threshold raise with several streams).

### 2026-11-26: viewer: back / forward through the selections

Requested: the mouse's back / forward buttons go to the previous / next selection as in a browser, plus a
shortcut and buttons.
- `Timeline` selection history (`go_back` / `go_forward`, `can_go_back` / `can_go_forward`): zones from `select()`,
  problem items that are not zones from `goto_problem` (now through `show_problem_item`); clearing the selection is
  not a step (as requested). Going to an entry reveals it; the view is not stored per entry yet (to be tried
  first).
  200 entries, evicted zones skipped, cleared with the model (which now also clears the current problem item).
- Mouse buttons 4 / 5 (ImGui 3 / 4), Alt+Left / Alt+Right, two arrows at the left of the toolbar, View > Back /
  Forward, Help > Controls; each shows the Selection tab.
- Headless test "back / forward through the selection history"; the problem test steps back and forward over 8
  problems of mixed kinds. DESIGN 4 "Back / forward", README.

### 2026-11-26: viewer: memory budget applied when the field is left; budgets persisted

Reported: typing 2048 over 0 in View > Settings applied 2 MiB at the first keystroke and evicted almost
everything. The field is now committed only when it is not being edited (Enter, Tab, click elsewhere, a released
step button, the window closed); Escape keeps the old budget. The report suggested focus loss or a ~2 s idle timeout;
only focus loss was done, since a timeout applies a half-typed value whenever the user pauses. Asked next: persist
the settings; the ingest and memory budgets were the two View > Settings values not yet in `viewer.ini`.
- `TimelineSettings::ingest_budget_ms` / `memory_budget_mib` (keys `ingest_budget_ms` 0.5 .. 100,
  `memory_budget_mib` 0 .. SIZE_MAX >> 20); `--ingest-budget-ms` / `--memory-budget-mb` are per-run overrides
  like `--max-depth`. The App applies a budget that changes in the settings (the file is read after the App is
  made); a command-line budget keeps its exact byte count. The status bar shows the applied budget.
- Tests: `headless UI: a typed memory budget applies when the field is left, not per keystroke` (keystrokes,
  Enter, Escape, click elsewhere, window closed, a budget from the settings; fails on the old code); the settings
  file test covers the two keys and their clamping. Windows `svkt_viewer_tests` 67/67, warning-clean; Docker g++ 13
  `-R viewer` 4/4, warning-clean.

### 2026-11-26: viewer: thread groups (threads of one name under a collapsible header)

Requested: the 32 threads of a thread pool, all with the same name, should be grouped so that one click
collapses them all, each keeping its own track. DESIGN 4 "Thread groups".
- `build_layout`: thread tracks of one name (two or more in a process, outside the arranged section and the pinned
  band) sit under a `RowType::ThreadGroup` header at the place of the first of them; expanded, the threads follow
  it (labels indented, with the OS thread id); collapsed, only the header row, on which the threads' geometry sits
  (flows and marks end there, as for a collapsed process). Per process and name
  (`GroupState::thread_group_closed`); expanded at first. With "Hide idle tracks" idle threads are left out of the
  group and the header goes only with the last of them; hidden names hide the whole group; pinning the name takes
  them to the band (no group left).
- The header's strip: how many of the threads are busy (a zone, or a merged run, at depth 0, or an open zone at
  depth 0) per pixel column, scaled to the group's size, in the colour of a warning / error where one is at depth
  0; its tooltip "n of N busy". Label: name, `xN`, the threads' warning / error chips; click or a click on the strip
  toggles; menu: collapse / expand the group, all groups of the process (also in the process menu), each thread's
  own collapse, pin the name, hide the name. Revealing a zone of a collapsed group expands it.
- `SynthOptions::pool_names` (on for `--synth`): the worker threads share the name "worker"; screenshot option
  `--collapse-group NAME`. Test: "threads of one name are grouped under a header that collapses them all".

### 2026-11-24: end-of-day review of the day's commits (af3610c..6b7d910)

Requested: review the day's commits and rework what needs it. Read: the net source diff since f1e5a41
(client 1490, reader 1430, viewer 730 lines) and the surrounding code where a change depended on it; the test diff
only for timing-dependent checks. No correctness defect found and nothing to rework. Checked in particular: the
recovery walk's FIFO order (`close_seq` is assigned on every FIFO push, moved-whole chunks included), sources
created by `observe_exits` during the history (kept by `source()`), every holder of a payload reference against
`compact_payloads` (the viewer resolves zones and messages from the model before each use), `BlockSeries::
evict_before` on series without a severity (`block_sev_` has an entry per block for every type), linger expiry
with a standing view (the idle loop draws every 0.25 s).
- Corrections (diff reviewed): DESIGN 2 "Memory budget" named `evict_horizon_` /
  `evict_low_horizon_` (removed the same day; now "the horizon H" / "the low horizon L") and listed the flow map as
  not reclaimed (`compact_flows()` rebuilds it); the usage sketch in `reader.hpp` points at the stream's eviction
  horizons; the `load_gen` example's comment (11 zones per tree, the flow ends in the same tree) and its missing
  `<algorithm>`; `src/client/clock.cpp` formatted; the three seq masks written as a literal use `rec::kSeqMask`.
- Verification of 6b7d910, which STATUS listed as not run: Docker g++ 13, g++ 14 and clang 18, one at a time with
  `-e JOBS=4` (8.6 GB free), each warning-clean, ctest 29/29, Python 148 tests; Windows MSVC ctest 30/30
  (`-LE perf`), the 17 changed sources rebuilt without a warning. With the corrections: Docker g++ 13 the same,
  Windows client build and tests 20/20.
- Noted, not changed: the linger test waits 1.1 s of real time and its "still shown" checks need two frames within
  1 s (wide margin; a clock hook would make it exact); perf gates were not rerun on the final tree (the commits
  after the last run changed only the reader and the viewer).

### 2026-11-24: viewer: idle rows linger while panning ("Hide idle tracks")

Requested after the scroll-anchoring fix below: rows that go idle while the view moves stay laid out for
a moment, so that panning back and forth near a burst does not make threads, depth rows and fiber rows flicker in
and out.
- `TimelineSettings::idle_linger_s` (default 1 s; settings file `idle_tracks_linger_s`, 0 .. 10; View > Settings
  "keep idle tracks (s)", 0 = off). What comes into view is added at once.
- Per track the last laid-out use and a deadline (`linger_use`, applied before the selection's row so a deselected
  track does not linger); per packed fiber row a deadline (`active_fiber_rows`); also in the arranged section and
  the pinned band.
- Jumps lay out the new view at once: `zoom_to` (fit, zoom to range / zone, double-click) and `set_view` drop the
  state, and nothing lingers during a zoom_to animation. Wheel zoom, dragging, the keys and follow-live linger.
- Headless test: rows stay after a pan, also panning back and forth, and are gone after the linger time; a jump
  and 0 remove them at once. DESIGN 4 "Hide idle tracks", README.

### 2026-11-24: memory-budget eviction froze the viewer for over a second with many flow points

Reported: viewer frames over 2 s under more than 100k events/s. Reproduced with a paced producer (new
`svkt_example_load_gen`: 200k events/s, a flow per tree of 10 zones, 4 threads) and the viewer's `--screenshot
--wait` loop with per-phase frame timing (scratch). Without a budget frames stayed under 200 ms for 240 s (44M
zones); with `--memory-budget-mb 200` every eviction pass froze one frame for 0.9-1.4 s inside `ingest()`. Cause:
`compact_flows()` rebuilt the flow tables from scratch (with ~600K points: `std::unordered_map` 25 ms to free and
80-115 ms to fill; deciding what to drop took only ~3 ms), and `evict_to` called it after every step (up to 8 per
pass) while flow points held an eighth of the memory.
- `evict_to` compacts flow points once per pass; a step's re-measurement leaves out what that compaction will free
  (`evicted_flow_bytes()`), so the pacing still sees it (DESIGN 2, memory budget).
- `compact_flows()` finds the points to drop from each track's flow index up to its low eviction horizon (no
  point at or after it is dropped, and every point is in its track's index once), returns at once when there are
  none, renumbers through a remap array and rebuilds each track index from its sorted entries (the ingest epochs
  carried along: no separate pass).
- `flow_map_` is a `FlowChainMap` (open addressing, one array, filled with prefetch): 76-81 ms instead of
  117-135 ms for ~1.3M ids, nothing to free. From an independent adversarial review (no data-integrity findings): the
  rebuilt table is sized by the ids expected to remain, not by points (a flow with many points needs one entry;
  sized by points, a compaction could grow it and the budget then evicted data for empty slots), the pacing
  estimate uses the same size, and the slot hash mixes all 64 bits of the id (ids differing only in high bits
  shared a home slot).
- Measured (Windows MSVC, the harness above, one run each): 200 MiB budget, eviction frames 0.9-1.4 s -> 40-54 ms;
  1 GiB (~3M flow points), 175-210 ms per pass (open item 23). The old code was not run at 1 GiB (its per-point
  cost suggests seconds).
- Test "model: flow compaction keeps partly evicted chains and indices consistent" (chains losing their older
  points across two tracks, new points appended after the compaction, a second eviction); it catches both faults
  injected to check it (index entries keeping old point numbers; a chain tail not renumbered).

### 2026-11-24: viewer: scroll anchoring holds with "Hide idle tracks" (jumps while dragging and without a view change)

Requested: with Hide idle tracks on, the viewport sometimes jumped even when the time range did not
change, and threads popping in and out felt very jumpy. Three causes, each reproduced in a headless test first:
- The anchor was one item (the selection's track, else the first header at the top). When that track itself went
  idle in the rebuild, nothing was held and every row that appeared or vanished above moved the view (test: the
  rows on screen jumped 1320 px). This also happens without a view change: a rebuild throttled for an expensive
  layout landing after the pan stopped, live data, a selection change.
- A drag sets the scroll from where it started (`drag_start_scroll_ - dy`) after the anchoring, every frame: during
  a drag the anchoring was undone on every rebuild (test: the grabbed row moved 1232 px).
- Scrolled to the bottom, rows below the view going idle shortened the content and ImGui clamped the scroll: the
  rows on screen moved down (test: 441 px).
- Now: up to ten candidates, in order the item under the mouse (or being dragged), the selection's track, the
  other items on screen by distance from the mouse (else from the top), the item cut by the top edge and its process;
  the first one still laid out is held. Items include fiber groups (by key), counter, frame-set and header rows. The
  correction also shifts the drag's start, and covers a change of the pinned band's height. The scroll may stay past
  the end of the rows (empty space at the bottom until the user scrolls up). DESIGN 4 "Scroll anchoring".
- The next idea for the pop-in/out itself, rows that go idle lingering for a moment: done in the entry above.

### 2026-11-24: memory budget evicts by a common time horizon, and the viewer marks it

Seen in the viewer after the arena fix below: one thread still showed 350 s while a fiber lost data a few seconds
old, and nothing showed where data had gone. Causes: eviction removed the oldest block (16384 zones) of each lane
and kept the newest block of every live lane, whatever time it spanned (a slow thread's one block covered
hundreds of seconds, a busy fiber's a second or two); and every block below the level threshold went before any
block holding an Important zone, however recent. The only marking was a grey of alpha 40 on thread blocks, none on
packed fiber rows.
- `evict_to` advances two horizons over all tracks and streams: everything that ended before `evict_horizon_`, and
  the zones and messages below the threshold before `evict_low_horizon_` (at most half the held span ahead). Lane
  blocks are trimmed / filtered in place (`ZoneLane::evict_before`, `BlockSeries::evict_before`); no block is
  exempt. Steps are paced by the bytes the previous step of the same kind freed (see DESIGN 2, memory budget), and
  the live check keeps the last second (`evict_to(target, keep_recent_ns)`).
- Two pacing bugs found while testing and fixed before the commit: a step of everything over the sparse data
  between the horizons extrapolated its low rate through the dense data beyond (evicted everything); and flow
  points were freed only after the loop, so a flow-heavy trace (coroutines example) overshot from a 3.9 MiB target
  to 2.0 MiB. Now a step of everything stops at the low horizon, its rate counts the low step that follows, and
  flow points are compacted in the loop when they hold an eighth of the memory. `compact_flows` releases the
  capacity of the evicted points (it kept it).
- Fixes from an adversarial review of the first version (separate commit): the horizons were kept in timeline
  time, so a stream moved earlier by an offset or alignment change stalled eviction (horizon past the end) or, moved
  by about half the held span, lost the kept last second; and `Stream::first_` / `last_` (sticky, open zones'
  begins included) set the span, so a zone begun a month earlier made dozens of empty steps and then stripped half
  the low-level data for a 10 % deficit. Now H / L are derived from the data on every call, the end is clamped to
  now + 10 s while live, a call out of steps is retried on the next ingest, the `int64` cast of a step is bounded,
  sparse blocks release their group tables, and the shading tooltips stay on the header band (a click on empty
  row space clears the selection again). Tests: a stream moved by -150 / -60 / +80 ms between evictions (the
  -150 ms case failed before), and a zone spanning a month before the data (failed before).
- Track and Stream expose `evicted_before`, `evicted_low_before`, `evicted_low_level`; the viewer shades
  "evicted" (dark, hatched) and "Important+ only" (light) on thread blocks, fiber groups and rows, counters and
  frame sets, labelled in headers, with tooltips, and a bar along the ruler. `--screenshot` of a file / `--synth`
  applies `--memory-budget-mb` once after loading.
- Tests: the slow thread / busy fiber case (both start within 1 ms of each other after evicting half; before, 200
  vs 16 ms), the level rule (a Normal fiber keeps at least the newer half of the Important thread's span), the
  1 s keep, `evict_before` consistency (block summaries, groups, indices, severities); the eviction tests that
  encoded "the newest block stays" now check the horizons. Coroutines trace at a 4.3 MiB budget: 3 steps, 5.4 ->
  3.9 MiB, 12k of 17k zones kept.

### 2026-11-24: memory budget held by pinned payload pages (viewer showed 10.69 GiB / 1.00 GiB)

The payload arena (args, flows, message text) is per stream, in refcounted pages of up to 256 KiB, and a page is
freed only when nothing on it is referenced. Eviction keeps the newest block of every live lane / instant series
(up to 16384 zones / 4096 instants) and the last message block, so a slow track (or occasional log messages) left
one payload on nearly every page a fast track filled meanwhile: evicting the fast track's blocks freed almost
nothing (a stream can pin up to its 16383 pages, 4 GiB, after which new args are dropped). Also, the eviction loop's
estimate subtracted only the zone tables of a block, not its payload memory, so with arg-heavy data it evicted every
evictable block before re-measuring.
- Pages count their live bytes; `compact_payloads()` moves the payloads left on pages under half in use to fresh
  pages (rewriting the one holder of each reference) when that frees at least a quarter of the stream's arena and
  1 MiB. `evict_to` compacts before evicting and after each evicted block of the stream, and its estimate counts
  the arena bytes freed.
- `RelatedSearch` reads its zone's flows from the model, not from the zone copy (references can move on eviction).
- The "cannot be evicted" log line reports the payload arena and how much of it is in use.
- Test: a fast track with 1 KB args interleaved with a slow track. Before: `evict_to(0)` went from 65 to 63 MiB;
  after: under 1 MiB, and a partial target keeps the blocks it does not need to evict; all args read back intact.

### 2026-11-24: streamer accounting and output-bound fixes (adversarial review of `streamer.cpp`, item 1)

An independent adversarial review of the streaming path (item 1's missing review) found no crash,
use-after-free or app-thread stall, but silent losses and a broken bound; fixed test-first, then two
independent re-reviews of the fixes (the first
found three more defects, fixed; the second none in the fixes, one pre-existing race, fixed).
- `handle_save`: the job (tag copy) is built before `save_busy_` is set; a `bad_alloc` no longer blocks saves.
- TrackEnd ordering: `exit_pending` holds TrackEnd while the source has gaps; `finish_history` ends thread tracks
  only if they ended before the cut; a thread without a source (known only from an open zone, or never
  streamed) gets a Pending source so its TrackEnd waits for a complete tier-0 walk. The test decoder counts
  TrackEnds per track and data after a thread's TrackEnd (`check_clean`).
- Seq-0 baseline also for threads started after the connect that already ended when first seen (their head was
  lost silently).
- Exits: the graveyard keeps the final seq (`GraveEntry::final_seq`, `grave_total`); `observe_exits()` runs at
  1 Hz also during history and backlog; `scan_graveyard()` reports threads never streamed whose slot was reused.
- Recovery was unbounded (up to the size of tiers >= 1, ~24 MiB, in one pump, past the 8 MiB queue bound): now
  resumable rounds with a per-pass budget; each tier's scan is bounded by its `close_seq` at the round's start
  (a first version never finished while the tier kept filling), walks forward from a start found from the tail,
  and takes tier k's mutex politely first as a barrier against a demotion in flight (as the snapshot does); a
  gap open at the round's start and bounded during it is re-queued instead of reported as Dropped.
- 15 new or changed `test_server` cases, each failing before its fix where it could be made deterministic (the
  demotion barrier has no test: it would need a hook inside `reclaim_step`); `exited_thread_scenario` checks
  `dropped <= lost_demote` (its old exact count flaked 6 of 50 on unchanged code: records lost mid-demotion).
- Not done: finding 2b, a seq floor for threads attached before the connect (decision 34; done 2026-11-29).
- Windows: full client ctest, new tests 20x, `svkt_client_server_tests` 5x (43/43).

### 2026-11-24: snapshot over-claims at tier k >= 1 cuts (item 10 root-caused)

Leads from an adversarial review of the streamer (which also read the snapshot), analysed and fixed test-first;
the fix went through two independent re-reviews (the first found F1 / F2 below, the second nothing new in correctness).
- Test accounting gap: `reclaim_drop` (an app thread that cannot demote because a tier mutex is held drops the
  oldest chunk) never reported to the test loss hook; a dropped tier-0 head is exactly 64 Normal records with
  `chunks_missed` 0, the signature of the 2026-11-22 ctest failures. The library accounts it (`chunks_dropped`,
  `t_lost`); the hook now gets every record of such a chunk as kind 2 (production cost: one acquire load).
- Library over-claims (each with a `test_tiers` case that failed before: 25 / 46 / 5 / 102 / 102 over-claims):
  an F0 copy whose chunk later moved whole into tier 1 kept its tier-0 label; a copy aged into tier k was never
  re-checked at tier k+1 (the 4-hole stress signature: level-1 holes inside tier-1 coverage, tier-2 neighbours,
  order inversions); `age_out` dropped early pieces whose records D(k) had already skipped as duplicates; F1 (a
  first version of the fix re-homed a moved-whole chunk into tier 1 while an older copy stayed tier 0); F2
  (pre-existing: a chunk recycled out of order behind a pinned head).
- Fix (`take_snapshot`): inside tier k's mutex hold `src_where` reads where every copy's source is (pool lock via
  `lock_urgent`, batches of 256); a source "left tier k-1 by the cut" if recycled, listed in F(k) with the copied
  generation, or moved whole past k; a copy from tier k-1 is dropped for that only if tier k removed chunks since
  before the copy (chunks leave head first); an aged copy is dropped whenever its source left; kept copies older
  than a dropped one are aged into tier k (`Piece::order`). Hook `g_snapshot_cut_test_hook(k)`. DESIGN 1.5
  rewritten with the rules and the remaining risk (STATUS item 10).
- Stress harness: the hole dump no longer hides holes with aged records; its loss hook ignores kind 2 (coverage
  already excludes dropped chunks via `t_lost`; inserting them stalled the harness).
- Evidence (Windows, MSVC 19.52): `svkt_stress --seconds=10 --hook`, 10 runs pinned to CPUs 0-3: unchanged code
  holes in 3 runs (20 / 82 / 117), fixed 0 in 10 (inversions 0-9 as in clean runs); "snapshots under concurrent
  demotion have no silent holes" 20/20; new tests 20/20; perf gates 4/4. Not run: WSL / Linux stress, sanitizers.

### 2026-11-24: reader load and range statistics back to round-5 speed or better (item 22 closed)

Found by the benchmark re-measurement (entry below): on one 10 M-zone file from 2b4a650's `svkt gen`, HEAD loaded
21% slower and computed range statistics 24-32% slower than 2b4a650. Bisect (interleaved A/X pairs pinned to CPUs
8-11, X/A median ratios): load stepped at 2ac8924 (exact clock mapping; 1df1587 before it 1.02-1.03, 2ac8924 1.17),
range statistics at dee1408 (duration histograms; e3cc4fa before it 1.00 / 0.95, dee1408 1.26 / 1.39).
- Load: `ClockMap::to_ns` (2 calls per zone) paid `std::floor`, a base range check and `sat_add` per call in
  `base_plus` (a counting build: 20.25 M calls; `BlockSeries::equal_tol`, the other suspect, 0 calls). Now the
  cached segment precomputes its integer base and headroom and `to_ns` inlines the common case (delta >= 0 inside
  the segment: multiply, truncate, compare); the rest goes through `to_ns_slow` with bit-identical results;
  `base_plus` uses an exact inline floor; a single-sample map caches its segment too.
- Range statistics: per zone the histogram add came on top of `zone_name_id`, an `unordered_map` lookup by text
  and a `std::string` for fiber slices. `range_statistics` now keys accumulators by the raw name reference (an
  open-addressing table of indices), resolves the text once per key at the end and merges by text as before;
  `DurationHistogram::add` uses a branch-free `bucket_of` (`bit_width`) and one bounds compare.
- Result (5 interleaved pairs, two series, busy machine): load 1.001 / 1.013 of 2b4a650, range statistics 0.675 /
  0.678 (full) and 0.858 / 0.852 (1%); model +1% (unchanged by this). Tests: `test_model` "range statistics equal a
  per-zone computation by name text" (120+ keys, shared texts, fiber slices, clipped and contained-only),
  `test_clock_lod` "the cached segment's inline path at its limits"; reader tests and the CLI smoke test pass,
  warning-clean. The README viewer / reader table (round 5) holds again for load; not re-measured.

### 2026-11-24: small leftovers (item 18 closed)

- `docker/Dockerfile`: `python3-pip`, `mesa-utils`, `libxkbcommon-dev`, `libwayland-dev`, `wayland-protocols`
  removed (GLFW is built X11-only; the hosted jobs dropped them on 2026-11-22); the README Linux apt list is now
  the Dockerfile / CI list.
- README roadmap: "multiple simultaneous consumers" removed (done 2026-11-22); "more client languages on top of
  the C API" reworded to a shared C library as their base (decision 16).
- `svkt.hpp` (`Config::port`): documents that `init()` still returns true when the server cannot listen, and the
  library's only console output, "svkt: streaming server not started: <reason>" on stderr.
- Viewer help row 'F / L / G / Z / Esc': "clear range and selection".
- `.dockerignore`: `tests/**/fixtures/*.svkt` is kept in the build context.

### 2026-11-24: client clock mapper keeps the base in integers (item 13 closed)

`clk::Mapper::to_ns` (used by the Chrome JSON export) converted raw TSC values to double before subtracting the
sample's ticks, so ticks above 2^53 (about 34 days at 3 GHz) lost precision. It now works like the reader's
`ClockMap` (RD-3): the signed tick delta goes through double, the sample's monotonic ns stays an integer, the
result is floored (monotonic across a sample) and clamped; a non-positive or non-finite segment slope falls back
to `ns_per_tick`. Test: `test_unit` "clock mapper: raw TSC values beyond 2^53 keep 1 ns resolution" (9e15 ticks,
monotonic base 2^55 + 1 ns). Verified: Windows full client ctest (in the runs of the snapshot and streamer fixes).

### 2026-11-24: benchmarks re-measured after the CONC-2 fix (item 15 closed)

Idle machine (background 10-20% CPU: browser, editor), Windows MSVC 19.52, Docker Ubuntu 24.04 g++ 13.3, WSL2
g++ 11.4; 3+ runs each, min / median / max; raw logs were in the job's scratch directory (not kept).
- `svkt_bench --quick` single-thread, Windows / Docker medians: static zone 22.3 / 21.3 ns, zone + 2 numeric args
  27.1 / 25.5, zone + std::string 28.7 / 32.9, runtime-named + 2 args 35.0 / 34.0, `SVKT_ZONE_NAMED` + 2 args
  35.5 / 29.3, instant 13.1 / 11.6, plot 14.7 / 12.3, filtered 2.3 / 2.2; throughput 44 / 79 / 157 / 223 and
  47 / 87 / 159 / 240 M zones/s at 1 / 2 / 4 / 8 threads. WSL g++ 11.4 within ±2 ns of Docker. README updated.
- 4 writers with demotion (1 M events each): p99.99 379-789 ns (Windows), 470-740 ns (Docker), max 98-187 us, 0
  events > 1 ms; with a concurrent save p99.99 1.26-1.35 us (Windows), 2.0-2.3 us (Docker and WSL, about 4x the old
  README's 555 ns). Self-recycles per run 0-675 (Windows), 48-651 (Docker); 8 threads 158-428 (Windows).
- Stress harnesses (tests/stress/README.md "Baselines"): hp5 0 self-recycles over 880 M events with the writer
  pinned alone (pinning the whole process to one CPU gives ~935 K: the service then shares the writer's CPU);
  tp5 drop rate 0-0.00008% (was 0.009%), self-recycles bimodal over 6 runs (4 runs 0-99 per 24 reps, 2 runs
  23.6 K / 36.8 K, cause unknown; item 3); fm_cost TracedPromise 264-266 ns.
- `svkt_switch_latency --hold-ms 50 --hogs 4 --cpus 4` on Windows: max 37-59 ms, 317-351 events > 1 ms per 20 s,
  against the round-5 baseline of 0.7-5 ms / <= 2. An interleaved A/B with the round-5 commit 2b4a650 (4 runs
  each, `--oncpu` 3 each) showed the same in both builds, worst on-CPU 56-59 us: machine / OS state, not the
  library. Docker: max 8-19 ms.
- Same A/B, reader: `svkt info --bench` on one 10 M-zone file from 2b4a650's `svkt gen`: load 1.089 -> 1.320 s
  (+21%), range statistics 164 -> 204 ms (+24%) and 2.01 -> 2.66 ms over 1% (+32%), spread 1-2%: a regression
  (item 22). The README viewer / reader table is still the round-5 one.
- No harness measures a burst after a long idle period (item 3).

### 2026-11-24: STATUS.md split into STATUS (current) and HISTORY (this file)

STATUS.md had grown to 2006 lines, 1360 of them change log, and its open items carried closed entries
and long evidence trails. Moved here verbatim: the change log, the review rounds, the round-6
verification, the baselines, the CI timing history and a snapshot of the items and decisions.
STATUS keeps a short form of each open item (closed ones removed: 2, 6, 11, 16, 21) and of each
decision (decided ones: 9, 30 removed; 32, 33 keep their open sub-points). Corrections made while
condensing: the hosted g++ 14 job has run since 2026-11-22 (item 17 said it had not); the latest soak
and TSan numbers were added to `tests/soak/README.md` and `tests/stress/README.md`.

### 2026-11-23: soak validator judges in-flight frames by FIFO order (after an adversarial review)

A review of the two entries below found the validator change too lax: one file-wide allowance E (the longest
camera-to-end latency, 5-9 s) was applied to every incomplete flow, whatever phase it missed, at the head,
the tail and both sides of every level range, including `min_level -> 1` ranges that filter no flow point
(flow points are Normal). About a quarter of a 300 s level cycle and ~18 s of each capture were excused, so
a silent hole there would have been counted as explained. `soak_ctl validate` now (E removed, the latency is
only printed; a new count `in-flight-at-cut`):
- level ranges count for flows only at level >= 2;
- the reference frames are the published ones (camera begin, end not on a camera / decode / worker track):
  frames dropped at a full queue end at once on the dropping thread and overtake the queued ones (a first
  version that used them excused nothing at the tail and failed 5 of 9 files of a 6-minute run);
- a flow begun but not ended is in flight at a cut x (the tail, a raise to level >= 2) only if it began after
  the newest begin among published frames that ended by x, minus `--edge-ms` (the queues are FIFO, the
  workers reorder by milliseconds); also explained: it began before the first published frame (its end fell
  into an older, filtered tier);
- a flow ended but not begun had its begin cut at y (the head, a restore below level 2) only if it ended
  before the earliest end of a published frame begun at or after y, plus `--edge-ms`; in a file of the C++
  process only, a frame without begin whose last point is a publisher step (sent by HTTP) ended in the
  Python app (14 such flows in each of two saves, also seen as `ph2` in the 17-minute run);
- every frontier is clamped to the longest latency seen from its cut (without that, where older tiers hold no
  Normal records, a restore at 100 s took a frontier at 345 s and excused 245 s);
- the frontiers are printed (`in-flight frontiers: ...`); the 1 s rules of before are unchanged.
Checked on a new 6-minute run (Windows, CPUs 0-3 + 4 hogs, one level-2 cycle, 4 captures, 3 saves; app: drops
0, 2 outliers > 1 ms, both off-CPU): all 9 files OK (in-flight 0-2227 per file). Mutation test: publisher
Zone / Flow records cut from a save and a capture (a silent hole, no Dropped record): 4 of 4 holes inside the
judged range failed validation (down to 4 records cut); not flagged: one hole in the head region (the
unchanged 1 s head rule excuses partial data before every pipeline track has full detail), one within 1 s of
the tail frontier (the reorder slack), and two that cut no flow point. The 30-minute files below were deleted
before this change. Also from the review: `assert_lock_clean` polls `locked()` from the test thread instead of
acquiring from another thread (on Linux a new thread can reuse a dead holder's ident and the RLock counts
that as recursion: the probe passed although the lock stayed held, measured by the reviewer on WSL), and the
discovery busy case checks that `heartbeat_timeouts` / `connections_replaced` did not change.

### 2026-11-23: full 30-minute contention soak (judged with the validator rule replaced above)

Windows, `driver.py --minutes 30` on 4dfaeed + the then-validator change, CPUs 0-3 with 4 busy-loop hogs,
machine otherwise idle (no WSL / Docker work):

- Ran 1838 s, 11 captures (2 killed by the driver on purpose), save requests, misbehaving consumers, level
  changes. Drops 0 (`events_dropped_no_chunk`, `events_dropped_stream`), self-recycles 29, chunks dropped 0,
  max chunk switch 366 us. Outliers > 1 ms among the timed app calls: 11 (frame max 18.1 ms), all classified
  off-CPU preemption with no context switch counted and no chunk switch (none attributed to svkt). Handles
  113-114 and 26 threads throughout; RSS 102 MB at start, 196-220 MB once the chunk pool had filled
  (~10 minutes: free chunks 2831 -> 48-130), no trend after that, 112 MB at the end. App queue drops 46575
  (counted, flows ended), HTTP failures 0.
- 5 `PROBLEM:` lines (cap_1, 4, 5, 7, 11), all orphan flow ends (`ph3` / `ph2ph3`) 1-4 s after a
  `min_level -> 0`: frames whose begin fell into the level-2 range (filtered) and ended after it. With the
  level range extended by E on both sides all 5 validated OK (pipeline latency 5.3-9.1 s), but that rule was
  too lax (entry above): these files were not judged by the FIFO rule, so "no unexplained flows" holds only
  for the lax rule; drops 0, zones / nesting / Dropped accounting clean hold regardless.
  Note: a capture's timeline starts at the oldest data of any stream (here the Python stream's history), so
  its times are not the app's `since_start` times of `soak_app.log`.
- `fm_soak` 60 s, same setup, with the harness fix of the entry below: 2917 fibers/s, named 99.981% (worst
  file 99.95%), mismatched 0, TrackEnd for 100% of 555834 dead fibers, alive-but-ended 0, `fiber_meta_lost`
  0, dropped 0.

### 2026-11-23: soak and TSan runs on 5f9f44c; harness and test fixes from them

Runs on a `git archive` snapshot of 5f9f44c (the chainable macros merged with several consumers per
producer). No library change.

- TSan (WSL, g++-12, full tree, `setarch x86_64 -R`): ctest 31 of 32, 0 `WARNING: ThreadSanitizer`, 12
  `-Wtsan` notes (as expected); `svkt_stress --seconds=300` on 4 CPUs: `fails=0`, holes 0, 0 warnings. The one
  failure, `svkt_client_server_tests` "discovery: registry file announces ... busy state" (`got_busy` false,
  multicast busy 0), ran while the soak below loaded the host; alone 8 of 8 passes, and 6 of 6 on 2 CPUs with 4
  hogs. Cause by reading (the full binary rerun under load was stopped by the system for lack of memory, so
  not reproduced): the case connected the `max_consumers` consumers one by one with `connect_history`, which pumps
  only the new one, while the test heartbeat timeout is 1.5 s; a slow history transfer let the server close
  an earlier, unread consumer, so never every slot streamed. Test fix: the earlier consumers are pumped while
  the next one connects, and none may be closed before the busy check.
- `fm_soak` (Windows, 60 s, CPUs 0-3 with 4 hogs): 2879 fibers/s, named 99.974% (worst file 99.90%), TrackEnd
  for 100% of 578586 dead fibers, alive-but-ended 0, `fiber_meta_lost` 0, but 9 "mismatched" (3 fibers in
  `s1` / `h1` / `l1`): the ground truth's parent was 0 because `set_thread_name` does not attach a thread, so
  `current_track()` was 0 before the first `Fiber` of the churn threads; the trace's parent (the thread's own
  track) was right. Harness fix: the parent is read after the `Fiber` constructor when it was 0.
- `soak_app` soak (Windows, CPUs 0-3 with 4 hogs, TSan running in WSL meanwhile): stopped after 17 of 30
  minutes by the system for lack of memory (host RAM, captures of 150-700 MiB), not by a failure. 8 `PROBLEM:`
  lines, all "UNEXPLAINED pipeline" flows (13-845 per file), explained by the data, not by a loss: under
  this contention the pipeline latency (camera to publisher) was 3-8.5 s, longer than the fixed 1 s
  head / tail allowance, so frames in flight at a capture's or save's start / end (`ph1ph2` at the tail, `ph3`
  / `ph2ph3` at the head) were unexplained, and in cap_1 35 frames sent 1.6 s before `min_level -> 2` (their
  Normal `publish` zone filtered) too. The validator change made here (a file-wide allowance E) was replaced
  by the FIFO rule (entry above); with it all 8 files had validated OK. Zones, nesting, Dropped accounting and
  process zones were clean in every file before any validator change.
  RSS / handle flatness and `analyze.py` were not evaluated (the run did not finish).
- Python `test_robustness` (open item 21): closed. The tracer's server thread runs also with
  `enable_server=False` (no listener) and calls `tr.drain(maintain=True)` under the tier lock every 0.25 s;
  `assert_lock_clean` checked `lk.locked()` at an instant, which races with it (more often under CPU load,
  when that drain takes longer). Now: not held by the test thread, and `locked()` reads False within 5 s
  (polled from the test thread; see the review entry above for why not a probe thread). Measured on Linux
  (WSL, Python 3.10, the one test, 12 busy-loop hogs on 12 CPUs): old test 7 of 30 failed (line 189, the
  original failure), new 0 of 30. Python suite 148 OK (6 skipped), Windows.

### 2026-11-22: the chainable macros replace the SVKT_* macro variants (decision 33)

* `include/svkt/svkt.hpp`: the prototype below (`next.hpp`, `SVKTX_*`) became the API under the
  SVKT_* names; `next.hpp` and its comparison bench are gone. 17 macros: `SVKT_ZONE`,
  `SVKT_FUNCTION`, `SVKT_FIBER_ZONE`, `SVKT_ZONE_NAMED`, `SVKT_FIBER_ZONE_NAMED`, `SVKT_INSTANT`,
  `SVKT_WARN`, `SVKT_ERROR`, `SVKT_MESSAGE`, `SVKT_MESSAGEF`, `SVKT_PLOT`, `SVKT_FRAME`,
  `SVKT_FLOW_BEGIN/STEP/END`, `SVKT_ASYNC_BEGIN` (+ `SVKT_NOTE_WAKE` in coro.hpp). Options are
  constant `svkt::Level` / `svkt::Color` / `svkt::Severity` values, as extra macro arguments or
  combined with `|`. Not prototyped before, designed in the same style: messages (one options
  argument first, printf format checking kept), plots (`.name(runtime_name)`), flows (optional
  literal point name as second argument; the `_N` macros' argument order was name first),
  `SVKT_ASYNC_BEGIN(az, "group"[, options])` with chained calls on the `AsyncZone` (a fixed
  256-byte buffer as before). Instants, plots and async zones are single statements (see the
  range-for below).
* Removed: `svkt::Zone`, `svkt::ZoneEx`, the `_L` / `_C` / `_DYN` / `_ARGS` / `_SEV` /
  `WARN_MESSAGE` / `_N` variants, `SVKT_THREAD_NAME`. Kept internally for the C API and coro.hpp:
  `detail::Payload`, the `pl_*` encoders, `zone_end_payload`, `instant` / `instant_sev`.
* Found during the migration and fixed in the header: statement macros as the body of an unbraced
  `if` without `else` warned on g++ / clang (-Wdangling-else, `if constexpr ... else` form; a `switch
  (0) case 0: default:` wrapper silenced clang but not g++): instants, plots and async zones are now a
  range-for over `detail::Once<on>` (one element or none), with the location in its init-statement;
  braced runtime names (`.name({buf})`, API-R5) needed non-template `name(std::string_view)` overloads.
* Call sites: all tests (test_api, test_disabled, test_compile_levels, macro_patterns.inc rewritten
  for the new evaluation rules: chained calls of a stripped zone are evaluated, invocable names are
  lazy), examples (traces compared before / after: same names, arg keys and types), bench (new
  cases: chain with 2 numeric args, std::string arg, instant + 2 args), soak, stress. Tests that
  recorded at a run-time-chosen location use `svkt_test::instant_args` (test_common.hpp) /
  `emit_i` (stress.cpp) instead of the removed `detail::instant_args`.
* Checked: Windows MSVC 19.52, full tree with soak and stress: 0 warnings outside `_deps`, ctest
  29/29, perf gates 4/4; the header and chain tests with MSVC 19.38 (VS 2022); Docker CI g++ 13,
  g++ 14, clang 18: warning-free, ctest 28/28, Python 142 tests OK, viewer selftest, `CI OK`, and g++
  13 with PERF=1 (perf gates 4/4, Python perf gates, benchmark); ASan + UBSan (g++ 13) on the chain,
  api, unit, tier, coro and server tests: 0 reports. Benchmark numbers: section 5. Not run: the
  soak and stress harnesses (built only), TSan, Debug-build and compile-time cost.
* Merged with master after "several consumers per producer" (its new test_server cases migrated):
  Windows full tree 0 warnings, ctest 29/29; Docker g++ 13 / g++ 14 / clang 18 side by side:
  warning-free, ctest 28/28 each, `CI OK` for g++ 14 and clang 18; g++ 13's run failed item 21
  (Python `test_one_async_exception_at_any_bytecode_never_leaves_a_lock_held`) once under the
  three concurrent runs and passed 5 of 5 alone, `test_robustness` alone OK.

### 2026-11-22: prototype of a chainable zone / instant API (`include/svkt/next.hpp`, decision 33)

* `SVKTX_ZONE`, `SVKTX_FUNCTION`, `SVKTX_FIBER_ZONE`, `SVKTX_ZONE_VAR`, `SVKTX_INSTANT` next to the
  SVKT_* macros (nothing migrated). The chained calls only collect references; the macro ends in
  `head ->* Builder{}`, so `operator->*` receives the whole chain, constructs the zone once with
  exactly the room it needs (no args: 32 bytes, like `svkt::Zone`), begins it in place and encodes
  the items into it only if it is active. Instants are one statement (`if constexpr` with the
  source location in its init-statement: safe in an unbraced `if`, correct `__FUNCTION__`; checked
  with MSVC 19.52 / 19.38, g++ 13 / 14, clang 18).
* Library: `detail::zone_end_x` / `instant_x` (payloads of any size up to a record) in `core.cpp`.
* Tests: `svkt_client_next_tests` (sizes, args / names / flows / severity, truncation at the string
  budget, late args, instants and if / else, run-time filter, `SVKT_MIN_COMPILE_LEVEL=2` and
  `SVKT_ENABLED=0` TUs). Bench: `svkt_api_bench` (old and new alternating, median of 9, A/A
  controls; stack bytes per nesting level).
* Measured (idle machine, ns new - old; MSVC 19.52 / g++ 13 / clang 18): static zone +0.3 / +0.1 /
  +0.1 (within the A/A noise); zone + 2 numeric args -11.5 / -21.5 / -7.1; runtime name + 2 args
  -10.8 / -16.0 / -6.6; zone + 1 std::string arg -0.5 / -5.7 / -4.1; instant + 2 args -5.4 / -0.8 /
  -11.7; filtered zone + arg 0.0 / -2.0 / 0.0. Stack per nesting level, zone + 2 numeric args: 416 ->
  160 / 432 -> 128 / 336 -> 112 bytes; with one runtime string about the same as now (352-432).
* Found on the way (each cost 5-20 ns per zone with args until fixed): copying the zone state
  from one chain link to the next right after `zone_begin` (16-byte loads over 8-byte stores, and
  extra stack per link); clang 18 not inlining the link constructor nor `std::apply`'s
  `__invoke_impl` (now `always_inline` / `__forceinline` and an index-sequence expansion); g++
  falling back to `__memcpy_chk` with run-time offsets when the encoder's cursor started from the
  zone's own `len` field (it assumed `zone_begin(&state)` could change it) or a literal's length
  depended on its last byte.

### 2026-11-22: several consumers per producer (`max_consumers`, default 4)

* Requested: the one-consumer limit was never written down as a decision; it was a cost
  bound (each consumer = one history copy of the pool + its own streaming work on the server
  thread), and free slots cost nothing. Now up to `Config::max_consumers` (C API
  `svkt_config.max_consumers`, appended; Python `max_consumers`), default 4, clamped to 1..64. One
  more gets Busy unless a consumer has been silent > 5 s: the one silent the longest is replaced.
  Rationale and cost model: DESIGN 1.7; rule: PROTOCOL 3 (no wire change, no minor revision).
* C++: one slot per connection, each with its own `Streamer` (reused per slot; history snapshot at
  its handshake, cursors, gap recovery, stream level, output backlog), so a stalled consumer only
  loses its own records. A connection holds its slot from accept. `stats().events_streamed` /
  `events_dropped_stream` sum over the slots; `ServerDetails` gains `max_consumers` / `consumers`.
  `net::poll_items` takes up to 128 sockets (was 32).
* Python: one `LiveState` (queue, gaps, last end times) per consumer in the tracer, registered in
  the same lock hold as that consumer's history copy; the drain keeps its inlined path for 0 and 1
  consumers. Capacity counts handshaken consumers only (PROTOCOL allows either). `max_live_records`
  is per consumer; `events_dropped_stream` counts each (record, consumer) loss.
* Discovery `busy` now means "every slot is taken" (PROTOCOL 7.1); viewer tooltips say so.
* Tests: C++ `test_server.cpp`: four consumers at once (same live records, Busy for a fifth,
  replacement of the silent one), a consumer joining mid-stream (every record exactly once on
  both), a stalled consumer (exact Dropped accounting on it, nothing lost on the other one, whose
  writer is paced by its progress), discovery busy only when full. The SaveRequest case now pumps
  while it waits and parses the JSON export on a helper thread: with a pool filled by the earlier
  cases, its idle steps exceeded the 1.5 s test heartbeat. Python: 6 new cases in `test_stream.py`,
  updated Busy / discovery / robustness cases. Soak driver: the probe during a capture now expects
  Hello (a second consumer is served), not Busy.
* Verified: Windows MSVC 19.52 Release, 0 warnings outside `_deps`, ctest 28/28 (`-LE perf`,
  parallel) and the perf entries 4/4 on the idle machine; Python 3.11 148 tests OK with
  `SVKT_PERF_GATES=1` (zone 3.70 us). Docker, each alone: g++ 13 and clang 18 `CI OK`; g++ 14
  `CI OK` next to clang 18. Seen only under three concurrent runs: the known items 10 (g++ 14,
  also once alone with g++ 13, see there) and 21 (clang 18), and once `viewer_tests` "zoom to zone
  reveals a track that the layout did not show yet" (`test_ui.cpp:1946`, clang 18; 5 of 5 alone).
  Not run: soak (driver change untested), sanitizers, stress.

### 2026-11-22: producers on another machine through ssh (tunnels, remote listing, saved hosts)

* Requested after decision 9: make the ssh tunnel convenient. The reader runs the system's
  `ssh` client as a child process (design and why not a library: DESIGN section 2, "Producers on
  another machine"; use: README "Remote access").
* Endpoints `ssh://[user@]host[:port]` (`parse_endpoint`): `svkt_viewer --connect`, the viewer's
  address field, `svkt capture`. `port` is the producer's port there, as in `host:port`: the first
  version read the colon as the ssh port (`ssh://host:22/47474`), and the first attempt in a trial,
  `ssh://<host>:47474`, then ran `ssh -p 47474`. The ssh port is not part of the address any more
  (`~/.ssh/config`). A `Connection` with `via_ssh` starts `ssh -N -L` from a free local port on its
  own thread and ends it with the connection.
* Remote listing (`SshDiscovery`): the registry directory of the machine printed by a shell loop
  over one login (Linux: `sh` + `od`; Windows: PowerShell), parsed by `RegistryDumpParser`.
  `svkt discover --ssh [user@]host`; in the viewer one listing per remote host.
* Viewer: remote hosts (`ssh://user@host` in the address field, `--remote-host`) are listed in
  the Sources panel with their producers and kept in `viewer.ini` (`remote_hosts`); right-click
  forgets one; a failed login shows ssh's message under the host and is retried (5 s to 30 s).
* ssh runs without a terminal (`BatchMode`): no password, passphrase or host key question; such
  a login fails with ssh's message and a hint. `SVKT_SSH_COMMAND` names another client / arguments.
* `process.hpp` (internal): child processes without a shell, PATH-only lookup, no inherited
  handles, ended with the consumer (job object / `PR_SET_PDEATHSIG`), `vfork` on Linux.
* Tests: `test_ssh.cpp` (endpoint parsing incl. option injection, command lines, Windows argument
  quoting, error texts, the listing parser with malformed / split / oversized input) and, with a
  stand-in ssh (`svkt_fake_ssh`: relays the port, runs the "remote" command with the local
  shell): a connection through the tunnel (stream, save request, Bye before ssh ends, refused
  login, no listener, hanging login, stop during login, no ssh client), the real listing commands
  on the test machine's own shell (Linux: the `sh` command; Windows: PowerShell after the POSIX
  attempt), re-login after the rounds, CLI `capture ssh://` and `discover --ssh`; viewer: hosts
  in the settings and the panel.
* Reviewed independently (no way found to get an option or a command onto ssh's command
  line, into process creation or into the remote command). Its findings, fixed: a listing over
  64 KiB lost its beginning (stdout was read with a keep-latest cap; now nothing of stdout is
  dropped); the Linux command printed a registry file of any size (now `od -N 4097`); a listing
  never ended when ssh had exited but something still held its pipes; with `ControlMaster` the
  forwarding would have outlived our ssh (`ControlPath=none`); a server's banner or ssh's
  post-quantum warning was reported as the cause of an error; the Windows attempt's own error
  was hidden behind cmd.exe's reply to the POSIX command; a second login was started after
  `list_once`'s deadline; a tunnel whose ssh had ended kept being used; the `vfork` child
  unblocked signals with the parent's handlers still set; a failed `F_DUPFD_CLOEXEC` closed a
  descriptor twice; a dot in a directory name of the ssh client's path prevented the `.exe`
  lookup, and the environment variable was read in the ANSI code page; PowerShell's other quote
  characters in a test registry directory; back-to-back logins when the rounds end at once.
  Left as it is: the local port of a tunnel is free between choosing it and ssh's bind (DESIGN).
* Checked by hand against a real `sshd` (WSL2 Ubuntu 22.04, a throwaway server on port 2222;
  Python producer there with the default loopback bind), from Windows with both the Git for
  Windows client (OpenSSH 10.2) and the built-in one (9.5): `svkt discover --ssh` lists the
  producer, `svkt capture ssh://` records it (2071 / 5702 zones in 3 s, 0 dropped), a port
  without a listener and a refused key give ssh's message, the viewer (`--remote-host`,
  `--connect ssh://`, screenshot) lists the host's producers, shows a failed host in red and
  streams through the tunnel; no ssh process of ours was left afterwards. Repeated with the
  final address form and the built-in client after the review fixes (the ssh port then given
  through `SVKT_SSH_COMMAND`): the same results.
* Verified on the final code: Windows MSVC 19.52 Release, full tree, 0 warnings outside `_deps`
  (reader objects recompiled), ctest 28 of 28 (parallel), the ssh test cases 4 times in a row;
  Docker Ubuntu 24.04 with g++ 13, g++ 14 and clang 18 side by side: warning-clean, ctest 27 of
  27, Python 142 OK (3 skipped), `CI OK`, each. In the round before, under the same load, one
  `svkt_client_metrics_tests` failure (g++ 13, `sys.cpu %`) and the CLI test race named below;
  neither came back.
* Measured there, ping round trip of a tunnelled session: 0.3 ms without ssh, 3 ms with the Git
  client, 57 ms with the Windows client; the ping offsets agreed within 2 ms (bound: half the
  round trip). Not investigated why the Windows client is that slow.
* Not tested: a Windows machine as the ssh target through a real `sshd` (its PowerShell listing
  command ran only locally, through the stand-in); the viewer's remote-host rows by mouse
  (right-click menu, tooltips); a Linux viewer with a display; logins through a jump host; a
  host whose `~/.ssh/config` shares connections (`ControlMaster`); a producer in a container
  (not listed: its registry file is inside the container; reached by port if the port is
  published to the host's loopback and it binds `0.0.0.0` there).
* An existing reader test raced under load (`cli: svkt capture records a live producer`: the
  mock's Bye counter read right after the CLI exited): it now waits for it, as the other checks do.

### 2026-11-22: producers stay off the network by default (decision 9)

* Decided by the maintainer: there is no authentication or encryption, so a producer is local unless
  the application says otherwise, and remote viewing goes through an SSH tunnel.
* `Config::bind_address` defaults to `127.0.0.1` (was `0.0.0.0`); C API `bind_address = NULL` and
  Python `bind_address` likewise. Listening on the network: `"0.0.0.0"` or an interface address.
* New `Config::discovery_multicast` (default false; C API field appended at the end of
  `svkt_config`, so callers built against the older struct get the default; Python
  `discovery_multicast=False`). `enable_discovery` now means the registry file only, which stays
  on: viewers on the same machine list a producer as before. With multicast off no UDP socket is
  opened (Python: also no interface enumeration thread).
* Not a wire change (no minor revision): PROTOCOL 3 says the stream is unauthenticated and
  unencrypted and recommends loopback plus a tunnel; 7.1 says announcements are optional.
* Examples: `--bind` defaults to `127.0.0.1`, new `--multicast`.
* README "Remote access": the SSH tunnel recipe, what a tunnelled viewer is to the producer (a
  loopback peer: `allow_remote_save` applies), and the opt-in for a trusted network. Platform
  notes: containers need `bind_address = "0.0.0.0"` behind a published port; a Windows producer
  under another account is not in the user's registry directory.
* Behaviour change for existing applications: a viewer on another machine no longer finds or
  reaches a producer that relied on the defaults. Either tunnel, or set `bind_address` (and
  `discovery_multicast` to be listed).
* Tests: defaults (C++, C, Python); a `Discovery` started without multicast writes the registry
  file and sends nothing; Python: registry file written, no datagram within 1.5 s, no socket.
  The existing multicast tests now set `discovery_multicast`.
* Tunnel recipe checked end to end: Python producer in WSL2 with the defaults (port 47600), a
  throwaway `sshd` there on 127.0.0.1:2222 (own config and keys), Windows `ssh -N -L
  50001:127.0.0.1:47600`, `svkt capture 127.0.0.1:50001 --seconds 3`: 1757 zones, 0 dropped; the
  producer's port was refused on the WSL network address. Also: a service bound to `127.0.0.1`
  inside WSL2 answers on Windows `127.0.0.1` (localhost forwarding), so a Windows viewer reaches
  a WSL2 producer by address without a tunnel. Not tried: a Windows OpenSSH server, "save on
  producer" through a tunnel.
* Verified: Windows MSVC 19.52 Release (client, reader, client tests, examples; no viewer or CLI
  build, they are unchanged): 0 warnings outside `_deps`, ctest 17 of 18 in the parallel run
  while three Docker runs were going, `svkt_client_metrics_tests` (too few samples) passed when
  rerun alone; Python 3 on Windows 142 tests OK (6 skipped). Docker Ubuntu 24.04 with g++ 13,
  g++ 14 and clang 18, run side by side: warning-clean, ctest 27 of 27, Python 142 OK (3
  skipped), `CI OK`, each.
* Followed the same day by tunnels opened by the viewer and `svkt capture` themselves (the entry
  above).

### 2026-11-22: viewer: the warnings / errors behind a count chip in its tooltip

* Requested: hovering the orange "4" on a label should show the 4 warnings. Hovering a
  warning or error chip on a track label, on a process header, or a count in the toolbar lists the
  first eight items of that severity (time as the time axis shows it, thread, kind, one-line text:
  zone / instant name, message text, counter value, frame number, flow point), then "... and N
  more" (`Timeline::problem_list`, `problem_item_text`, `problem_list_tooltip_body`).
* Test: per track every warning / error listed (sorted, right severity and track), the first few
  match the whole list, texts present; process and whole-trace lists are the earliest items.

### 2026-11-22: viewer: message cluster tooltips, message times on the time axis, sticky process headers, message window

* Requested. Hovering a group of message markers on a process header lists its first
  six messages (time, level / severity, first line of the text) and "... and N more" instead of
  only "N messages".
* The Messages "Time" column (and message tooltips) follow View > Time axis: wall clock time of
  day (local or UTC) when the ruler shows the wall clock (`Timeline::time_label`); the tooltip
  gives the date and the seconds from the origin (`time_label_tip`). Find, Selection and the
  other panels still show seconds from the origin with the wall clock on hover.
* Sticky process headers (View menu, persisted as `sticky_process_headers`, on by default): the
  header bar of the process whose threads are in view stays at the top of the tracks.
* "Messages in view" window (toolbar checkbox, View menu, M): movable, lists the messages of the
  selected range or else of the visible time, with the Messages tab's filters (shared).
* `--message-window` and `--scroll PX` for screenshots. Tests: settings round trip with the new
  key; `time_label` / `time_label_tip` in all three axis modes; a headless test that the sticky
  header is hovered at the top of the tracks only with the setting on, that rows below it still
  hover, and that M toggles the window and indexes messages while the tab is hidden.

### 2026-11-22: application entries in SystemInfo (`set_system_info`)

* Requested: let applications add their own lines, e.g. their version name or
  configuration. `svkt::set_system_info(key, value)` (C `svkt_set_system_info`, Python
  `svkt.set_system_info`): before or after `init()`, any thread; a key set again keeps its place,
  an empty value (C: also NULL) removes it; refused (false): empty key, the six machine keys, a
  new key beyond 128. Entries follow the machine's in every SystemInfo, saves and Chrome JSON.
  While a consumer is connected, a change resends the complete SystemInfo (checked in the server
  thread's 100 ms open-zone step, Python every server pass; also before Goodbye at shutdown;
  setting the same value again sends nothing). Python extras: `None` also removes, non-`str`
  keys / values go through `str()` like `set_thread_name`. No protocol
  revision: PROTOCOL 4 already let consumers keep unknown keys and replace a SystemInfo by a
  later one; the text now names application keys and the resend.
* Viewer / reader / CLI unchanged apart from the Sources tooltip text: application keys were
  already shown as "key: value" lines after the machine.
* Tests: C++ API contract (refusals, the 128 limit, replace at the limit, C API NULLs, order in
  native saves and Chrome JSON); live resend over the wire (before-connect entry, change, no
  resend for the same value, position kept, removal); the C scenario (compiled as C). Python:
  API contract incl. 8 threads at once, live resend, saves, the entries surviving fork().
* Verified: Windows (MSVC 19.52) without warnings outside `_deps`, ctest 28/28, Python 140 OK
  (6 skipped; WSL Python 3.10: 140 OK incl. the fork test); Linux Docker g++ 13, g++ 14,
  clang 18 side by side (JOBS=4 each): `CI OK` all three.

### 2026-11-22: SystemInfo message (protocol minor revision 3)

* Requested: send static machine facts once, e.g. as the maximum of the machine plots.
  New message `0x10 SystemInfo` (`u16 count` × (`str key`, `str value`)), right after Hello on
  every connection and in files; older consumers skip it. Keys: `os`, `arch`, `cpu`,
  `logical_cpus`, `ram_bytes`, `page_size` (PROTOCOL 4); unknown keys are kept and shown.
  Chrome JSON: `process_labels` args `"system": {…}` (PROTOCOL 9).
* C++ client: `os::system_info()` at `init()`, `WireEncoder::hello()` writes it, Chrome JSON
  in `save.cpp`. Python client (`svkt/_sysinfo.py`, gathered at the first connect / save, about
  10 ms): same keys and formats (Windows `RtlGetVersion` / `GetNativeSystemInfo` via ctypes,
  as `sys.getwindowsversion()` and `platform.machine()` can be wrong or slow). Linux: os-release
  `PRETTY_NAME` (either quote style; `/usr/lib/os-release` fallback) + uname release.
* Reader: decoder, `StreamInfo::system` (+ `system_value` / `system_number`), session saves,
  Chrome export, `svkt info`. Viewer: machine summary in the process header tooltip and the
  Sources panel; `sys.machine.mem.used MiB` scales to the RAM, `sys.machine.cpu %` to cores ×
  100, label "min .. max of capacity".
* Tests: client server test (order Hello, SystemInfo, ClockSync…; keys present and plausible),
  native save and Chrome JSON in `test_api`; reader decoder round trip, truncation, model
  de-duplication, save / reload, Chrome export; viewer ceilings and summary; Python stream,
  save, decoder and protocol-constant tests (every `Msg` checked against `protocol.hpp`).
* Verified: Windows (MSVC 19.52) full tree without warnings outside `_deps`, ctest 28/28,
  Python 133 tests OK (6 skipped); C++ and Python report identical values on this machine;
  viewer screenshots of the tooltip and the pinned machine plots. Linux (Docker, three compilers
  side by side, JOBS=4 each): g++ 13 and clang 18 `CI OK` (ctest 27/27, Python 133 OK); g++ 14
  failed once in `reader_tests` on the connection test's wall-clock bound (`rtt_ns` 20.04 ms vs
  < 20 ms, under the load of the three runs), solo rerun `CI OK`. The machine-memory metric
  below is thereby verified on Linux too.

### 2026-11-22: machine-wide memory metric

* Requested: whole-machine memory next to the process's resident set. New
  `sys.machine.mem.used MiB` (gauge): physical RAM in use = total − available. Windows
  `GlobalMemoryStatusEx` (ullTotalPhys − ullAvailPhys; available = standby + free, so this is
  Task Manager's In use + Modified), Linux `/proc/meminfo` MemTotal − MemAvailable (the used
  column of `free`; kept open like the other /proc files; kernels before 3.14 lack MemAvailable
  and leave the metric out). Reclaimable file cache is not counted. Installed RAM not recorded.
* Viewer help text ("Whole machine"); the working set / rss texts point to it. DESIGN 1.11
  (table, cost, record rates: Windows 106 records/s, Linux 139), README.
* Tests: `svkt_client_metrics_tests` expects the metric on both OSes, at least the 64 MiB the
  test touches and a value in MiB; the viewer help-text test lists it.
* Verified: Windows (MSVC, Release) without warnings outside `_deps`; `svkt_client_metrics_tests`,
  `viewer_tests`, `viewer_selftest` pass; the metric read 29 192 MiB while WMI showed 29 129 MiB
  used of 32 694. Not verified: Linux (the Docker CI run was stopped for low host memory before
  its tests ran).

### 2026-11-22: machine-wide CPU metric; help texts say which metrics are this process only

* Requested: `sys.cpu %` is the traced process alone; add the load of the whole
  machine. New `sys.machine.cpu %` (rate, same scale as `sys.cpu %`: 100 = one core busy):
  Windows `GetSystemTimes` (kernel − idle + user), Linux the `cpu` line of `/proc/stat` (kept
  open like the other /proc files; user + nice + system + irq + softirq, not iowait or steal).
* Asked: whether all other metrics, page faults and context switches included, are
  this process only: yes (GetCurrentProcess, `getrusage(RUSAGE_SELF)`, `/proc/self`), summed
  over all its threads. Every help text now starts with "This process only" or "Whole machine".
  DESIGN 1.11 (table, cost, record rates), README.
* Tests: `svkt_client_metrics_tests` expects the new metric on both OSes and a busy core in
  it; the viewer help-text test lists it.

### 2026-11-22: record severity (Info / Warning / Error), protocol minor revision 2

Severity says what a record is (Info, Warning, Error), independently of the level, which says how
long it is kept. Flags bits 4-5 of every record kind with flags (PROTOCOL 5.1; 3 is reserved and
read as Error). Wire compatible: older consumers ignore the bits and show Info.

Protocol: `proto::Severity`, `flags::SeverityShift` / `SeverityMask`, `severity_to_flags` /
`severity_from_flags` (both clamp to Error), `kMinorRevision` 2; PROTOCOL 5.1, 9 (Chrome `cat`
suffix for zones, instants, messages and frames; counters and flows keep their `cat`, which
importers use as identity), 10.

Python client:

* `INFO` / `WARNING` / `ERROR`; `warn` / `error` / `warn_message` / `error_message` (level
  CRITICAL unless given); `severity=` on `instant`, `message` and `zone`; `zone.severity(s)`.
* `LoggingHandler`: WARNING to severity WARNING, ERROR / CRITICAL to ERROR, all at level CRITICAL
  (warnings and errors survive demotion; WARNING was IMPORTANT before).
* Chrome `cat` suffix; test decoder reports the reserved value 3. Tests in test_protocol,
  test_decoder, test_chrome, test_stream, test_tiers, test_wsgi.

Reader library and CLI:

* Decoder: `ZoneRec` / `InstantRec` / `CounterRec` / `MessageRec` / `FrameRec` / `FlowRec` get
  `severity` (`record_severity(flags)`; the reserved value 3 reads as Error).
* Model: every item keeps it in its flags byte (`zflags::SeverityMask` 0xC0) and reads it with
  `severity()`: `Zone`, `Instant`, `LogMessage`, `FrameMark`, `CounterSample`, `FlowPointData`
  (standalone Flow records only), and `ResolvedFlowPoint::severity`. Item sizes unchanged except
  FlowPointData (56 to 64 bytes); `CounterSample::epoch` is now its low 16 bits. Items that differ
  only in severity are never duplicates.
* Queries: `Track::warning_count()` / `error_count()` / `severity_count(min)`,
  `TraceModel::total_warnings()` / `total_errors()`, `find_next_severity` / `find_prev_severity`
  (by time, or stepping from a `SeverityItem` so items sharing a timestamp are all visited),
  `severity_items(t0, t1, min, track, max)` and `zone_of(item)`. Per-block maximum severities in
  every series (zone rows and groups, `BlockSeries::block_max_severity()`) let the searches skip
  blocks; `LodItem::max_severity` keeps a merged run's errors.
* `save_svkt` keeps severities; the Chrome export appends `,warning` / `,error` to `cat`.
* CLI: `svkt info` prints severity counts per stream (and per track with `--tracks`) where there are
  any; `info --severity warning|error [--limit N]` lists them. `svkt gen` marks some zones as errors
  and its cache-miss instants and every 1000th message as warnings.
* Tests: reader_tests "severity: ..." (test_severity.cpp: decoder incl. value 3 and a truncated
  record, model storage and counts, duplicates and re-sent history, next / previous search incl.
  ties, stepping through one timestamp and block skipping in zone rows and series incl. a late
  merge, `zone_of` with a zero-length twin, LOD runs, eviction, save / reload, Chrome cat),
  test_decoder expects minor revision 2; reader_cli_smoke checks the counts, the listing, bad
  `--severity` values, the re-saved file and the JSON cat.
* DESIGN 2 (severity bullet, compact zone), 3 (CLI); README CLI.

C++ client:

* `svkt::Severity`; `SVKT_WARN` / `SVKT_ERROR` (+ `_L`, `_ARGS`, `_ARGS_L`), `SVKT_MESSAGE_SEV` /
  `SVKT_MESSAGEF_SEV`, `SVKT_WARN_MESSAGE[F]` / `SVKT_ERROR_MESSAGE[F]`, `ZoneEx::severity()`,
  `AsyncZone::severity()`; C API `svkt_instant_sev`, `svkt_message_sev`, `svkt_zone_severity`
  (`SVKT_C_API_VERSION` 2). The warn / error macros default to Level::Critical; an explicit level
  wins and every level filter applies unchanged.
* Severity in the record's wire flags (bits 4-5, PROTOCOL 5.1): kept by demotion, snapshots, the
  encoder (stream and `.svkt`); Chrome JSON appends `,warning` / `,error` to `cat` (PROTOCOL 9; not for
  counters). Info
  records are unchanged on the hot path (separate entry points for severity instants / messages).
* Tests: test_api "severity: ..." (levels, filters, truncated messages, zones) and "severity in the
  Chrome JSON export ...", test_tiers "severity survives demotion ...", test_server "severity over
  the wire ..." (live stream at stream level Critical, history), the C API scenario, the macro
  patterns (enabled / stripped / disabled), test_compile_levels (Critical warn / error kept at
  `SVKT_MIN_COMPILE_LEVEL=2`). The test decoder decodes `severity` per record and reports the
  reserved value 3.
* DESIGN 1.1 (macro table, rationale), 1.3, 1.10; README.

Viewer:

* Timeline: a warning / error zone is tinted orange / red, outlined, and has a striped band
  ("caution tape", severity colour on black) along its bottom, which reads the same on zones of
  any colour (the synthetic data's red `frame` zones showed that a tint alone does not); one
  narrower than 5 px is a bar of the colour between dark edges. Merged runs of sub-pixel zones use
  `LodItem::max_severity` (so a zoomed-out run with an error still shows it), the collapsed track
  view too. Instants with a severity are triangles in its colour instead of diamonds, message
  markers are larger and outlined in it, a frame begun by a marked frame mark has its band in it;
  clusters show their worst item (`series_max_severity`: skips blocks without problems, budgeted
  per frame). The overview strip marks where the whole trace has errors (full height) and
  warnings (lower half) (`severity_columns`: about two searches per marked column, rebuilt on data
  changes at a bounded rate). Counter samples are not marked in the plot.
* Track and process labels: chips with the error / warning counts (`Track::error_count` /
  `warning_count`; per process cached, `Timeline::problem_counts`); tooltips say them too. Zone,
  instant, message, frame and merged-run tooltips name the severity; the Selection panel has a
  severity row.
* Navigation: E / Shift+E (View menu, toolbar arrows, Selection panel) go to the next / previous
  warning or error from the current problem item, else the selected zone, else the view's start /
  end (`step_severity`: the reader's cursor overloads, so items sharing a time are all visited). A
  zone is selected; another item (instant, message, counter sample, frame mark, flow point) becomes
  the current problem item, shown in the Selection panel, with a line at its time (and a ring for
  instants and flow points). The view is centred on it (zoomed out to a wider zone) and its row
  scrolled into view. *errors only* (toolbar, View menu) and *this track only* (View menu) are
  persisted settings; nothing found leaves a note in the toolbar.
* Toolbar: "N errors  M warnings" while there are any. Find: a severity filter (any / warnings +
  errors / errors only; alone it lists all such zones) and a Severity column, problem rows tinted.
  Messages: a severity filter, problem rows tinted and their level / text in the colour.
* `--synth` / `--demo`: deterministic warnings and errors without drawing random numbers (the rest
  of the data is unchanged): warning zones at depth 1 and on fibers, error zones at depth 2,
  warning instants, error frames, warning memory samples, warning and error messages. Screenshot
  options `--problem N` (E N times; negative: Shift+E), `--errors-only`, `--find-severity`.
* Tests: svkt_viewer_tests "severity: ..." (stepping over shared times, errors only, one track, from
  a zone that is no problem; `Timeline::goto_problem` selection and current item; Find and Messages
  filters; synthetic data; overview columns at timeline times near 1.7e18 and cluster scans),
  "headless UI: next / previous problem ..." (E / Shift+E through 40 problems, centred, errors
  only, Escape), the settings file test with the two new keys.
* DESIGN 4 (Warnings and errors), README viewer shortcuts.

### 2026-11-22: protocol minor revision 1: async track kind; async zones marked in the viewer

* Requested: an async zone (a command) is not a coroutine, and should not look like one.
  `TrackDef.track_kind` 3 = async (PROTOCOL 4: a fiber-like track per operation of a group,
  shown like fibers; unknown kinds stay custom), `minor_revision` 1 (PROTOCOL 10). Kind 2 is
  now documented as "custom" only (was "custom/async"; no client sends it deliberately).
* Client: `svkt::FiberKind { Fiber, Async }` and `Fiber(name, parent, kind)`; `AsyncZone`
  creates Async fibers. The kind lives in bit 61 of the fiber track id (fiber ids now wrap
  after 2^39 creations instead of 2^40), derived wherever the track id is known: no record,
  fiber-table or snapshot layout changed.
* Reader: `Track::is_fiber()` covers both kinds, `is_async()` tells them apart. Chrome JSON
  (C++ client, reader, Python mapping) and `svkt` CLI: `track_kind` "async", tids
  `async: <name>`.
* Viewer: A chip and amber names for async groups (label column, Threads and fibers list),
  slices on threads `async: <name>`, rows "N async", "async" in menus and tooltips.
* Tests: test_api "AsyncZone" expects kind Async and checks the client's Chrome JSON;
  reader test "async tracks (kind 3) ..." (kind 3 fiber-like, kind 9 custom, Chrome
  export); Python `test_track_kinds_and_minor_revision_match_cpp` compares `_proto.py` with
  `protocol.hpp`; the decoder test's Hello line expects revision 1.
* PROTOCOL 4 / 9 / 10, DESIGN 1.2, 1.8 "Async zones", 4 "Label column", README.

### 2026-11-22: viewer: threads and fiber groups pinned to the top; the band sorted by the user

* Requested: "pin to top for threads and fibers as well" and "user sortable pinned
  tracks". The band at the top that does not scroll (counter plots until now) takes thread
  tracks and fiber groups too, from the right-click menu of their labels: a thread on its own
  (until the viewer closes) or every thread of its name in all processes (kept); a fiber group
  in this process or in all processes (kept), as counters. One ordered pin list sets the band's
  order: drag a label in the band onto another, or Move up / down / to the top / to the bottom
  in its menu; the order of the pins in all processes is kept in the settings file (new key
  `pinned` with `counter:` / `thread:` / `fibers:` entries; the older `pinned_counters` key is
  read and taken over).
* Threads and fiber groups in the band show their rows as in the process (with *Hide idle
  tracks*, the depth rows / fiber rows in view), stay when idle, and keep everything rows do:
  zone hover and selection, flows (a link between the band and the scrolled rows crosses the
  band's edge; the overlays are clipped per item, so a row scrolled under the band stays
  hidden), related outlines, fiber slice marks, track shading. The item that crosses the
  band's bottom (at most ~45% of the height) is cut off there instead of being left out.
* Then requested (after trying it): a more noticeable line at the bottom of the band
  (now a 4 px accent line with a shadow on the rows below), and a way to reach items that do not
  fit (the band did not scroll, so they had no label to right-click; in use one reached for a
  splitter or a scrollbar): the band's edge is a splitter (drag to resize, double-click for
  the default; the share is kept, `pinned_band_share`), and the band scrolls on its own when
  its items need more (wheel over its labels, a scrollbar at its right, reveal). The
  "+N pinned" badge, and "All pinned items..." in a band label's menu, open a list of every
  pin (click to scroll the band to it, drag to move it, uncheck to unpin).
* Async groups (protocol minor revision 1, above) are pinned as fiber groups (`fibers:` entries).
* Screenshot options `--pin-thread NAME`, `--pin-fibers KEY`. DESIGN 4 "Pinned band".
* Tests: viewer `threads and fiber groups pinned to the band, in the order the user sorts them`
  (band vs scrolled rows by screen position, a flow from the band to the rows, hover in the
  band, `move_pin`, a drag of one band label onto another, thread vs name pins and their
  conversions, counters in the same order, hidden names, a low window: the band scrolls with
  the wheel over its labels, its edge dragged / double-clicked, the "+N pinned" badge opens the
  list; preferences changed from outside, unpin all); the settings file test covers `pinned`,
  `pinned_band_share`, the old key and pin texts. Not covered by a test: dragging the band's
  scrollbar.
* Verified on the tree merged with the async track kind: Windows MSVC 19.52 full build
  warning-clean, ctest 28/28; Docker clang 18 (`CTEST_ARGS="-R viewer"`, `SKIP_BENCH=1`):
  warning-clean, `CI OK` (g++ 13 likewise before the scrolling band and the merge); screenshots
  of pinned threads and fiber groups, a flow from the band into the rows, the scrolled band. Tried
  by hand (band edge, scrolling, list). Not run: g++ 14.

### 2026-11-22: async zones (`svkt::AsyncZone`, `SVKT_ASYNC_BEGIN`) for commands, requests, jobs

* Requested: commands from a client as overlapping bars named at run time in a row of
  their own. Instead of exposing the protocol's custom track kind (whose zones must nest: the
  reader moves overlapping ones to overflow rows), each async zone is a fiber named after its
  group with one zone on it, so the viewer's fiber groups pack them into rows; no protocol,
  reader or Python change. `SVKT_ASYNC_BEGIN(az, "group", name)` begins, `az.end()` or
  destruction ends, on any thread; `az.fiber()` for `FiberScope`. A running one shows the group
  name (the open-zone stack holds only a location id); the command name comes with the end.
* Viewer: a fiber name under 44 bytes is no longer taken as a cut-off prefix of its depth-0
  zone's name (a command "Commands reset" in the group "Commands" regrouped the fiber).
* New example `examples/commands.cpp` (smoke test `svkt_example_commands_smoke`), test
  "AsyncZone: ..." in `test_api.cpp`, the macro in `macro_patterns.inc` (enabled, stripped,
  disabled). Measured on Windows (MSVC 19.52, Release, not an idle-machine benchmark): ~113 ns
  per begin + end, ~35 ns for a runtime-named zone; `sizeof(AsyncZone)` 392.
* Not done: the C API and the Python client have no async-zone helper (Python has no public
  fiber API either; each asyncio task gets its own fiber); the custom track kind stays unused
  by the clients.
* README "Commands, requests, jobs: async zones", DESIGN 1.1 macro table, 1.8 "Async zones",
  4 "Timeline".

### 2026-11-22: viewer: thread / fiber icons are letter chips

* Requested: the wave (thread) and square pulse (fiber) icons had to be decoded each
  time. Now a small filled chip with a dark letter, T for a thread, F for a fiber or fiber group
  (in the fiber color); a custom track gets the chip's outline without a letter. Same places as
  before: the timeline's label column and the "Threads and fibers" list. Chosen from
  screenshots of four variants (the old icons, an outlined letter box, solid vs dashed line,
  the filled chip); the dashed line was dropped because it looks like the `..` of a shortened
  fiber group name. DESIGN 4 "Label column", README.

### 2026-11-22: viewer: counter plots pinned to the top or hidden

* Requested: counters and process metrics moved down and out of view as threads or
  fibers became visible (cause: the scroll anchor holds the first track header in view still,
  so rows growing below it push the counters down; with only counters in view nothing was
  anchored). Now a plot can be pinned to a band at the top of the tracks area that does not
  scroll (right-click its label: Pin to top / Unpin / Hide). Also requested: toggle
  the visibility of metrics and counters: the counters / process metrics header's right-click
  menu lists each plot with a shown and a pinned checkbox, show all / unpin all; the header
  says how many are pinned and hidden. Hiding goes by name, in every process; kept in the
  settings file. Then requested: a choice between pinning in one process and in all of
  them (with 4 processes on one machine, or past sessions still open, pinning by name fills
  the band with copies): the label's menu has Pin to top: this process / all processes, and
  for a plot pinned in all, unpin in all / in this process only / keep pinned here only; the
  header menu has a box for each. Pinned in all processes is by name and kept; in one process
  by stream, until the viewer closes. DESIGN 4.
* Screenshot options `--pin-counter NAME`, `--hide-counter NAME`.
* Menus and tooltips opened from timeline labels have the usual padding again (the tracks child's
  zero padding / spacing is now set only around BeginChild / EndChild).
* Tests: viewer `pinned counters sit in a band at the top, hidden ones are left out` (also: a
  right-click opens that plot's menu only; the first version gave all counter rows of a process
  one menu ID, so the user's right-click showed every row's items stacked in one popup, with
  ImGui's ID conflict warning: fixed, and the test fails on that version); `a counter pinned
  in one process or in all of them` (three processes: pin in one, in all, unpin in one, keep
  in one only, hide, unpin all); the settings file test covers both lists (escaping, empty
  names, duplicates, bad escapes).

### 2026-11-22: counter plots on a fixed 0-based scale; help texts for the process metrics

* Requested: counter plots run from 0 to the highest value of the series in the whole
  trace (from the lowest, if below 0) instead of rescaling to the values in view. Values in
  view that are not summarized yet are folded in; an all-zero series gets 0 .. 1.
* Reader: `CounterSeries::min_value()` / `max_value()` keep the samples ever ingested,
  evicted ones included: summaries fold new blocks in, eviction folds the dropped block's
  samples in first (also when its summary is stale inside a history). Closes item 16.
* Viewer: every `sys.*` metric has a help text (what it measures, Windows / Linux
  differences) in the tooltip of its label and of its plot.
* Tests: reader `hardening: counter min / max keep the values of evicted samples` (summarized
  and unsummarized evicted block); viewer: every metric name of both OS sets has a help text.
* Verification: Windows, MSVC 19.52, `build/vs2026`: warning-free, ctest 27/27. Docker
  (`docker/ci.sh`) with g++ 13, g++ 14 and clang 18: warning-free, ctest 26/26, Python 117 OK,
  `CI OK` each. Checked by screenshot on a recorded trace (one-off build with the metrics
  expanded): same scale zoomed out and in; label and plot tooltips.

### 2026-11-21: process metrics (`sys.*` counters), on by default

* Requested (decision 32): a library thread `svkt-metrics` records process memory, CPU
  time, page faults, I/O and, per OS, handles or threads and context switches as counters
  every `Config::metrics_interval_ms` (100 ms; 0 = off), one per `metrics_important_ms`
  (1 s) at Important for the long-term tier. Also in the C API (`svkt_config`). DESIGN 1.11.
* The service thread's start / stop / fork handling is now shared with the metrics thread
  (`LibThread`, `stop_lib_threads`). Both are told to stop before waiting for either:
  stopping them one after the other made `shutdown()` take two Windows timer ticks (32 ms
  instead of 16 ms in the shutdown / init cycle tests).
* Viewer: the `sys.*` counters get their own header "process metrics (n)" below the
  application's counters, collapsed at first. Checked by screenshot (collapsed, and expanded
  in a one-off build).
* Tests: `test_config()` turns metrics off; new `svkt_client_metrics_tests`
  (`test_metrics.cpp`): every metric of the platform present on the `svkt-metrics` track,
  Important samples, 64 MiB touched show in the resident set, a busy core shows in `sys.cpu %`;
  shutdown / init cycles stop the thread within one timer tick and release its slot. The DLL
  exit test runs with metrics on (default config).
* Verification: Windows, MSVC 19.52, `build/vs2026`: warning-free, ctest 27/27. Docker
  (`docker/ci.sh`) with g++ 13, g++ 14 and clang 18: warning-free, ctest 26/26, Python 117 OK,
  `CI OK` each. The first clang run failed the resident-set check: clang removed the test's
  64 MiB buffer whose stores were never read (now written through a `volatile` pointer).

### 2026-11-21: viewer, fiber row label marked; going between a slice and its fiber

* Requested (follow-ups of the slice ↔ fiber marks): the row label of the fiber of a
  hovered (else selected) slice is marked in the slice's colour: its packed row (then named
  after it), collapsed group, collapsed fibers section or arranged header. The zone menu has
  "Go to fiber" on slices and "Go to thread slice" on fiber zones; the Selection panel of a
  fiber zone has a "ran on" row linking to the slice it began in (the slice index finds it off
  screen). DESIGN 4 "Slice ↔ fiber marks". Checked by screenshot (hovered slice, "ran on" row);
  the menu entries are not checked visually (no screenshot route opens a menu): the actions
  they call are in the test `a fiber slice and its fiber's zones mark each other`.

### 2026-11-21: reader, fiber slice index; related zones cross between threads and fibers

* Requested (after the slice ↔ fiber marks): the related search links a thread and
  the fibers it ran. A zone on a fiber is preceded by the slice it began in, a slice is
  followed by the fiber zones beginning in it; Connected takes the thread zones above a
  slice it reached from the fiber without their other contents (the maintainer agreed to that
  restriction: otherwise a coroutine connects to the whole thread pool). DESIGN 4
  "Related zones".
* New per-fiber slice index in the model (`Track::fiber_slices`, `fiber_slice_at`,
  `fiber_slice_ref`): 24 B per slice, resolved lazily, pruned after eviction. Also the base
  for the "running share" and "show thread slice" follow-ups (section 7).
* Tests: `a fiber's slice index finds the slice running it at a time` (late data, eviction)
  and `fiber slices nest the fiber's zones across tracks` (all three directions, the
  Connected restriction, resumable in single steps) in `test_related.cpp`.

### 2026-11-21: viewer, fiber slices and their fiber's zones mark each other

* Requested: a `fiber: X` slice on a thread and the zones on fiber X's track belong
  together, but only the "Go to fiber" button led from one to the other. For the selected zone,
  the zone hovered in the timeline and the one hovered in a panel, a slice now marks its time
  span on the fiber's rows, and a fiber zone marks the slices of its fiber that overlap it;
  light dashed vertical connectors join both ends (no arrow head: arrows are flows). DESIGN 4
  "Slice ↔ fiber marks". Built from the slices drawn in the frame (no search). Checked by
  screenshots of `svkt_example_coroutines` (hover on slices, a fiber zone selected) and test
  `a fiber slice and its fiber's zones mark each other` (`test_ui.cpp`).
* `--screenshot`: `--view` with `--focus` now zooms there after selecting the focused zone
  (before, the focus zoom replaced it).

### 2026-11-21: viewer, percentile columns and duration distributions

* Requested: the Statistics table showed only mean / min / max, which hide whether a
  zone is slow sometimes or always, and whether its durations form two groups. `StatsJob` keeps
  a `DurationHistogram` per name (`StatsRow::hist`, as the reader's range statistics). Columns
  p50, p95, p99, p99.9 between Min and Max (p95 and p99.9 hidden by default: right-click a header
  to show or hide columns; not persisted). "—" when there are too few zones for the percentile
  to differ from the maximum. Sortable; "—" sorts lowest. DESIGN 4 "Details".
* Hovering a name shows the distribution (`histogram_plot.cpp`): log time axis, a pale
  log(1 + count) bar behind a solid linear-count bar per bin (the two scales in one plot, as
  suggested), a line per percentile in its own color and named above the plot (the first, dim
  p95 label could not be told from the background), the four values and a color key.
* Requested: few zones looked interpolated (4 zones, many bars): a bucket was spread over
  every bin it covers, and on a narrow axis that is many. Bins are now never narrower than a
  bucket, and below 100 zones a bucket goes wholly into one bin.
* Requested: the same whole-trace distribution in the tooltip of a zone name in Selection
  and in Find (name column), with the zone's own duration marked and its approximate rank. A second
  `StatsJob` computes whole-trace statistics while such tooltips ask (`App::whole_trace_stats`;
  again after data changes, at most every 2 s). The screenshot driver waits for it too.
* Tests: `incremental statistics match the model's range_statistics` compares the histograms
  bucket for bucket; `duration histogram on a log axis` (bins keep the counts, no sawtooth, a
  single value is one bar, few zones are whole bars, ticks); the headless UI test asks
  `whole_trace_stats` for a name until it is computed and compares it with `range_statistics`.
* Verified: Windows (MSVC 19.52) full tree without warnings outside `_deps`, ctest 26/26;
  screenshots of the columns and of the three tooltips (`--tab statistics`, `--find tile_17`,
  `--focus --tab selection`, each with `--mouse`). Linux (Docker): g++ 13, g++ 14 and clang 18
  `CI OK`, 25/25, no warnings, before the tooltip follow-ups; after them g++ 13 with
  `CTEST_ARGS="-R viewer"`, 4/4, viewer selftest passed. Not checked by hand: the right-click
  column menu (no screenshot option opens it).

### 2026-11-21: reader, duration histogram and percentiles in range statistics

* For percentiles and duration distributions in the viewer: `range_statistics` keeps a log-bucketed
  `DurationHistogram` per name (`NameStats::hist`, `src/reader/include/svkt/reader/histogram.hpp`:
  16 buckets per power of two, quantiles within about 3 %, clamped to the exact min / max).
  No protocol or file format change; the Python client is not affected. DESIGN 1.9.
* Tests: `test_histogram.cpp` (bucket layout over the whole int64 range, quantiles against exact
  nearest-rank percentiles of 200k log-uniform + bimodal values, small counts, merge order);
  the model's statistics test checks the histogram.
* Verified: Windows (MSVC 19.52) full tree without warnings outside `_deps`, ctest 26/26; Linux
  (Docker) g++ 13, g++ 14 and clang 18 `CI OK`, 25/25, no warnings. `range_statistics` over
  10 M zones (`svkt info --bench`, idle machine, 3 runs each): 216-245 ms with the histogram,
  218-241 ms without: no measurable cost.

### 2026-11-21: viewer, related directions are checkboxes

* Requested: the colored preceding / following / all connected buttons did not show
  clearly whether they were on, and sat next to the "only these" checkbox. They are now
  checkboxes (toggles are checkboxes, actions are buttons, as in the toolbar), with the
  highlight color as a bar between box and label like the process colors; "arrange tracks"
  and "clear" are normal-size buttons so the row lines up. DESIGN 4 "Related zones".
  Checked by screenshot (wide and wrapped) and `svkt_viewer_tests`.
* Requested: "all connected" had a count only once highlighted. All three directions
  are now counted for every selection, up to `Timeline::kRelatedCountLimit` (1000) zones
  while not highlighted (label ">1k" when more exist); highlighting restarts the search with
  the full limit (100000). `request_related` takes the limit and restarts a smaller one;
  `RelatedState::at_limit()`. Test: `related counts are capped until a direction is
  highlighted` (`test_ui.cpp`).

### 2026-11-21: viewer, Find searches the shown processes only

* Requested: Find listed zones of processes they had hidden. Now hidden processes are
  left out (`FindJob::start` takes `skip_streams`; `App::find_skip_streams`), the summary line
  says "N hidden processes not searched", and hiding or showing a process searches again with
  the same query and options (`App::update_jobs`). New option *hidden processes* (off by
  default, not persisted) searches them too. Names hidden by the track filter are still
  searched. DESIGN 4 "Details".
* Test: `find job skips the given processes` (`test_viewer.cpp`: per-process counts add up,
  no hit from a skipped process, all skipped finishes at once with no matches).
* Verified: Windows (MSVC 19.52) viewer and tests build without warnings outside `_deps`,
  ctest `-R viewer` 4/4; screenshot of the Find row with the new checkbox (`--find infer`).
  Not checked: the re-search on hiding a process in an interactive run (no screenshot option
  hides a process; reasoned only).

### 2026-11-21: viewer settings persist; flow point names over the selection and on a hovered flow

* Requested: the names next to flow points (suspend, resume, ...) were hidden under the
  pulsing selection outline; a hovered flow should always show its names; and the *Flow point
  names* setting (like every View setting) was lost at each start.
* **Drawing order:** `draw_flow_chain` queues the labels; `draw_flow_labels` draws them after
  `draw_selection` (over the selection outline, the panel-hover ring and the reveal ring).
* **Hovered flow:** the emphasized flow (hovered in a panel or at a point, or just shown by
  double-click) has its names with the setting off, in its steady colour (the low end of the
  pulse was too dark to read on the plate).
* **Settings file** (`viewer/src/prefs.cpp`, new): `TimelineSettings` (View toggles, time axis,
  View > Settings' display values) in `%APPDATA%\svkt\viewer.ini` / `~/.config/svkt/viewer.ini`,
  read at startup, rewritten at most once a second while settings change and at exit. Only
  fields changed in the UI are written back (a `--max-depth` / `--time-axis` value is for that
  run); unknown keys are kept. Screenshot and selftest runs do not use it; `--no-settings`.
  Not persisted: window size, panels, label column width, track filter, budgets.
* Tests: `settings file: format, parse, ...` and `settings file: saves what the user changes,
  ...` in `test_viewer.cpp`; the flow point names UI test checks a hovered flow's names with the
  setting off.
* Verified: Windows (MSVC 19.52) viewer warning-clean, `svkt_viewer_tests` 45/45; screenshots
  of an `svkt_example_coroutines` trace (names over the selection; a hovered flow's names with
  the setting off). Docker `docker/ci.sh`: g++ 14 and clang 18 `CI OK`; g++ 13 warning-clean,
  24/25 with the R2 pool timing test failing (7.97 ms, open item 12; 5 isolated reruns pass),
  its viewer tests passed. Not checked: an interactive run reading and writing the real file.

### 2026-11-21: flow point names of an application's own (`SVKT_FLOW_*_N`, `SVKT_NOTE_WAKE`)

* Requested: can an application label its own flow points, e.g. "post" where a task is
  handed to another scheduler? From C++ it could not: `SVKT_FLOW_*` record a location without a
  name and `note_wake()` is always `wake` (the C API and Python could: a location of its own,
  `name=`).
* **Client API (C++):** `SVKT_FLOW_BEGIN_N("post", id)`, `SVKT_FLOW_STEP_N`, `SVKT_FLOW_END_N`
  (the flow macros with a name for the point) and `SVKT_NOTE_WAKE(fiber_or_handle, "post")`
  (`note_wake()` with a name instead of `wake`; it calls the new overloads
  `note_wake(x, const SourceLoc&)`). Compiled out like the other macros. No cost per event: the
  name is in the static location. `examples/async_pipeline.cpp` uses
  `SVKT_NOTE_WAKE(h, "post")` in its pool. The macro names are provisional (open decision 31).
  Not done: a named `note_wake` in the C API.
* Tests: `TracedPromise flows: creation, await ...` (`SVKT_NOTE_WAKE` on a handle),
  `FiberScope ... note_wake` (on a `Fiber`), `test_api` (`SVKT_FLOW_*_N`: the names given), the
  compiled-out variants in `test_disabled`, `test_compile_levels` and the `TracedPromise
  compiled out` case.
* Verified on the final tree (this entry and the two below): Windows (MSVC 19.52) full build
  warning-clean, ctest 26/26 serial; Docker `docker/ci.sh` with g++ 13, g++ 14 and clang 18:
  each warning-clean, ctest 25/25, Python 117 OK (2 skipped), selftest PASS, `CI OK` (the image
  was built before a three-line comment was added to `coro.hpp`; Windows was rebuilt after it).
  Python 3.11 on Windows, 117 tests OK (5 skipped), ran before these macros were added (no
  Python file changed). A trace of `svkt_example_async_pipeline` has 77 `post` points. Not
  checked: by hand in the viewer.

### 2026-11-21: flow point names (create / await / suspend / wake / done / resume)

* Why: in the trace of the entry below, what the two points on `main` were (the creation of the
  coroutine; a `note_wake()` before its resumption) had to be worked out from timing. The
  coroutine support records each point with a source location named after what it is, but a
  Flow record has no location on the wire, only `name_id`, and the C++ encoder sent 0 there (the
  Python client has always sent its `name` argument).
* **Client (C++):** `WireEncoder::flow_name` sends the name of the point's source location as the
  Flow record's `name_id` (both encoder paths; one string id per location and connection).
  Nothing changes on the recording path or in the wire format; no `minor_revision` bump.
  `SVKT_FLOW_*` locations have no name and send none; a C location (`svkt_loc_register` +
  `svkt_flow`) sends its own. Traces recorded before this have no names.
* **Reader:** `ResolvedFlowPoint::name` and `::source` (standalone record / zone's flows block /
  instant's). The model, the session save and the Chrome export (`args.name`) already carried
  the name.
* **Viewer:** Selection > Flows has a column with the name (tooltip: what the coroutine names
  mean); *View > Flow point names* (N, `--flow-names` for screenshots) writes it next to every
  flow point drawn in the timeline (begin / step above the point, end below; no other placement,
  labels at the same place overlap). A point without a zone now reads "outside any zone",
  "zone not retained" or "instant" by how it was recorded, instead of "zone not retained" for
  all three.
* PROTOCOL 5.4 (the name is a label of the point, who sends what; "no zone open" and "zone not
  retained" cannot be told apart for a standalone point), DESIGN 1.8 "Point names" and 4 "Flow
  point names", README.
* Tests: `TracedPromise flows: creation, await ...` and `... suspension flows ...` (names of
  every point), `test_api` (`SVKT_FLOW_*`: none), reader `model: flows bind lazily` (name and
  source), `headless UI: flow point names next to the points (N) and in the Flows list`.
* Verified on Windows and with g++ 13, g++ 14 and clang 18 in Docker (all `CI OK`) as it stood
  before the change that followed on the same day, and again with it. Screenshots of a trace of
  `svkt_example_coroutines` recorded with the new client (list and timeline labels) and of the
  older trace (no names, "outside any zone"). Not checked: by hand with the mouse, the look of
  overlapping labels in a dense trace, a live session.

### 2026-11-21: viewer, arranging keeps the tracks a flow passes outside any zone

* Seen in a trace of a real application: a coroutine's lifetime zone had two flows with points on
  the main thread outside any zone (the creation flow began there, another flow passed it between
  two points of the coroutine). The arrows to `main` were drawn, but *arrange tracks* left `main`
  out and *only these* hid it with the arrows: the arrangement took only tracks holding a related
  zone, and `RelatedSearch` skips points without a zone.
* `reader::RelatedSearch::points()` reports the flow points without a zone that the search passes
  (recorded outside any zone, bound to an instant, zone not retained): those between a reached
  zone's point and the neighbouring zone's point or the chain's end, on the side searched; their
  flows count in `flows()`. At most `max_zones` of them (then `truncated()`). The zone counts and
  the related list are unchanged. `Timeline::apply_arrangement` adds their tracks, sorted at the
  point's time.
* Tests: `related: points without a zone are reported on the side searched` (directions, instant,
  limit, a zone with 200 points of one chain interleaved with 200 outside any zone),
  `headless UI: arranging keeps the tracks a flow passes outside any zone` (mutation-checked:
  fails without the change).
* Verified: Windows full build warning-clean, ctest 26/26; Docker `docker/ci.sh` with clang 18
  and g++ 13 `CI OK`, with g++ 14 build and ctest 25/25 OK and one Python test failed (open item
  21: under parallel load, no Python file changed); a screenshot of that trace with *only
  these* (`main` on top, both arrows drawn). Not checked: by hand with the mouse.

### 2026-11-21: g++ 14 in the test environments

* **Docker:** the image installs `g++-14` (14.2.0, with libstdc++ 14) next to the default g++
  13.3; `docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux` is the full Linux run with it.
  The default run is still g++ 13.
* **Side effect on the clang run, measured:** clang selects the newest GCC installation, so in
  the rebuilt image clang 18 builds against libstdc++ 14 (before: 13). `docker/ci.sh` and the
  hosted Configure step now print clang's "Selected GCC installation" line. clang 18 with
  libstdc++ 13 is no longer run anywhere (not pinned with `--gcc-install-dir`: the newest
  libstdc++ is what a user with both compilers installed gets).
* **GitHub Actions:** a third Linux matrix job, "Linux (g++ 14, Ninja)" (`gcc-14` / `g++-14`,
  installs the `g++-14` package); the Python tests still run only in the "g++" job.
* **The first g++ 14 build of the full tree had one warning** that g++ 13, clang 18 and MSVC do
  not give: `-Wfree-nonheap-object` inside `std::vector` for `viewer/src/png.cpp`, where
  `z.push_back(0x78)` directly followed `z.reserve(...)` (`-O3`; the code was correct, the
  warning is about a reallocation path that cannot be taken there). Changed: the two zlib
  header bytes are appended with one `insert`. No other file warned.
* **Open item 20 measured with g++ 14.2:** the `svkt_set_site()` pattern compiles at `-O0`,
  `-Og`, `-O1`, `-O2` (g++ 13.3 fails at `-O0` in the same image, as before). The `coro.hpp`
  comment lists g++ 14.
* Verified on the working tree: Docker image rebuilt, `docker/ci.sh` with g++ 14.2, clang 18.1.3
  (libstdc++ 14) and g++ 13.3, one run each, the three side by side: warning-clean, ctest
  25/25, Python 117 tests OK (2 skipped), viewer selftest PASS, `CI OK`. Windows, MSVC 19.52,
  `build/vs2026`, at the same time: `png.cpp` and the dependents of `coro.hpp` recompiled with 0
  warnings, ctest 26/26 (includes the PNG encoder test in `svkt_viewer_tests`). The benchmark
  lines of those runs are not recorded: the runs overlapped.
* Not verified: the hosted g++ 14 job (runs with the first push; the job installs `g++-14`),
  which libstdc++ the hosted clang job selects (its Configure step prints it from the next run
  on); the Python tests on Windows (no Python change).
### 2026-11-21: coroutine names, whole name on the lifetime zone, lambdas as `fn::<lambda:LINE>`

Found by the application that ported its generic task type to `TracedPromise` sites: about 45 of
114 coroutine names in one of its traces got worse than with its own naming. Two causes, both in
svkt.

* **Names longer than 47 bytes.** The fiber name and the lifetime zone's name were both the short
  function name cut to the 47 bytes of a fiber-table entry, so two functions of one class that
  share those bytes had the same name everywhere and formed one fiber group in the viewer. The
  lifetime zone's location is now registered under the whole name (up to 255 bytes, once per
  coroutine function); the fiber keeps the first 47 bytes. The viewer already took a fiber's name
  from its lifetime zone when the track name is the beginning of it (made for applications that
  name the zone themselves), so it needed no change for this. No protocol change, no larger
  fiber table, nothing added per coroutine. The `svkt` CLI and the Chrome JSON export still show
  the 47-byte track name.
* **Lambdas** (`svkt::coroutine_name` in `func_name.hpp`, DESIGN 1.8 "Coroutine sites"). With g++
  and clang a lambda coroutine is now named `fn::<lambda:LINE>` after the function around it.
  Before, the compiler's text was kept: it repeats that function's parameter list in front of
  the lambda's part (so the part that matters was cut off first, and the viewer then named the
  lambda like the function), clang prints the same text for every lambda of a function, and g++
  puts a mangled coroutine-frame name into a generic lambda's. The line is the lambda's first
  (clang) or last (g++) line. MSVC's text stays (`fn::<lambda_1>::operator ()`): it has no
  parameter list and numbers the lambdas, and its lines are not usable (none with 19.38; in a
  function template 19.52 reports the template's first line for the function and its lambdas).
  The viewer's fiber group key keeps the line (it replaces other standalone numbers with `#`),
  so each lambda is a group.
* What each compiler prints was measured with a probe (plain, member, call operator, template,
  unnamed namespace; lambdas in each, nested, generic, mutable, at namespace scope): the texts
  are the `static_assert`s in `func_name.hpp`. A function that takes a lambda or is instantiated
  with one is not taken for a lambda (marker only outside brackets).
* **This changes names in new traces** of g++ / clang producers that use `svkt_set_site()`:
  lambda coroutines, and the lifetime zone of any function with a short name over 47 bytes.
  Existing traces show as before.
* Limits: two lambdas on one line of one function share a name; nested lambdas are named after
  the outermost function (the line tells them apart); names an application sets itself from
  `__PRETTY_FUNCTION__` (no `svkt_set_site()`) keep the compiler's spelling, because the viewer
  has no line for them; a runtime rename (`co_await rename{...}`) is still cut to 47 bytes in
  the zone too.
* Tests: `test_coro.cpp` "coroutine sites" has two member coroutines sharing 52 bytes (zone names
  whole and different, track names the same 47 bytes) and two lambdas with the same parameters in
  one function (names by line with g++ / clang, MSVC's numbering otherwise);
  `test_viewer.cpp` the group key and that the viewer leaves such a name alone.
* Verified on the working tree (which also held the viewer change of the entry below, committed
  just before): Windows 11, MSVC 19.52, `build/vs2026`: the changed objects rebuilt with 0 warnings
  outside `_deps`, `svkt_client_coro_tests` 10/10, `svkt_viewer_tests` 41/41. Docker image
  rebuilt, `docker/ci.sh` with g++ 13.3 and with clang 18.1.3, one run each, machine otherwise
  idle: warning-clean, ctest 25/25, Python 117 tests OK (2 skipped), viewer selftest PASS, `CI
  OK`. VS 2022 (MSVC 19.38), `src/client` + `tests/client` only: no warning outside `_deps`,
  `svkt_client_coro_tests` 10/10 (no line there: MSVC's lambda names). The names of the probe's
  coroutines printed with g++ 13 and clang 18 through `svkt::coroutine_name`: as intended
  (`app::outer::<lambda:35>` / `<lambda:33>` for the same lambda). clang-format 22: nothing to
  change.
* Not verified: the full Windows ctest (only the two test executables that the change touches
  ran), sanitizers, a viewer screenshot of a trace with such names (the viewer side is the
  existing headless test of names from the lifetime zone plus the new group-key test), the
  application's own trace.
* Found on the way, open item 20: g++ 13.3 rejects the documented `svkt_set_site()` pattern at
  `-O0`.

### 2026-11-21: viewer, selection mark, zone links in panels, highlight animation

* **Selection mark** drawn in its own pass on top of everything (`Timeline::draw_selection`):
  a yellow outline between a dark halo and a dark inner line, at least 7 px wide, so it also
  shows on sub-pixel zones and on zones merged into a block (it was drawn inside the zone box
  before, and disappeared with it); faint guide lines at the zone's begin and end over the whole
  track area. DESIGN 4 "Selection mark".
* **Highlight animation** (*View > Animate highlights*, on by default): the selection, the
  hovered zone (timeline or panel) pulse on a 1 s wave from a dark colour through their own to
  near white, changing hue (selection amber -> yellow -> white, hovered zones steel blue -> grey
  -> white); the hovered (emphasized) flow on the same wave, its width swelling with it. All in
  step. The selection's other flows and related zones stay steady. An idle window redraws at ~30 Hz only
  while such a highlight was on screen in the last frame (`Timeline::highlight_animating`,
  `main.cpp`), else as before (input, new data, 0.25 s). Off: steady colours, and a new
  selection pulses fast for 1.6 s.
* **Zone links in panels** (`zone_link` in `app_panels.cpp`): flow point rows, related-zone
  names, Find rows and the selected zone's name mark the zone in the timeline while hovered,
  show it on double-click without selecting (`Timeline::reveal`, which now ends with a ring
  closing in on the zone) and open the timeline's zone menu on right-click, with "Show in
  timeline" on top (`Timeline::open_zone_menu`). Find keeps its single click (select + zoom).
* **Flows** (Selection panel): hovering a flow or a point emphasizes that flow in the timeline
  (others of the selection drawn normally) and marks the point's zone, or its time when it has
  none; double-click on a flow's header shows the whole flow (`Timeline::reveal_flow`: the time
  range of all points, and the rows of its first and last zone when both fit on screen). A
  double-click on a point leans towards its neighbour in the flow's direction
  (`Timeline::reveal(ref, toward)`): both rows when they fit, else the zone's row near the edge
  away from the other (15 %), so the view shows more of where the flow goes. The
  node opens on its arrow only. The "go" / "(this zone)" buttons are gone (the selected zone's
  row says "(this zone)" in plain text). In the timeline, the mouse over a flow's dot or arrow
  head emphasizes that flow too.
* Test: `headless UI: showing a flow brings both its ends into view without selecting`
  (`test_ui.cpp`; picks a flow whose ends are 0.85 view heights apart, which fails when only the
  first row is taken into account: checked by disabling the second row; then, for ends too far
  apart, that the revealed row sits in the third of the view away from the other end, both
  ways), and that the 30 Hz animation redraw stops when the animation is off.
* Verified on the working tree, one background job run after the last edit (only its summary
  lines were kept): Docker, `docker/ci.sh` with g++ 13 and with clang 18, one run each: ctest
  25/25, `CI OK` (the script fails on a warning outside `_deps`); Windows 11, MSVC 19.52, full
  build in `build/vs2026`, ctest 26/26. The warnings of that Windows build were not read;
  `timeline.cpp` recompiled later the same day without one.
* Not verified: by hand (double-click, right-click menu, how the pulse and the 30 Hz idle redraw
  look and cost on a real machine, the timeline's flow-point hover). Screenshots could not
  show the emphasized flow: in the synthetic data the selected zones' flows lead to tracks that
  are not laid out in the focused view.

### 2026-11-21: viewer, Find in arguments, label column splitter, thread / fiber icons

* **Find searches arguments too** (option *args* in the Find tab, on by default): a zone is also
  found by an argument's key, its value as shown, or `key=value` (`camera=left`); *exact* then
  means the whole key, value or `key=value`. The summary line counts the matches found by an
  argument, and the table has an *Arguments* column (the matching ones first). Zones found by
  name are found as before. `TraceModel::for_each_arg` (reader) walks a payload's arguments
  without allocating; `TraceModel::payload` uses it. DESIGN 4 "Details".
* **Label column splitter:** the divider between the track names and the timeline area can be
  dragged (8 font sizes to half of the timeline; double-click: the default 230 px), over the
  ruler corner and over the tracks. Not persisted.
* **Icons:** a wave in front of a thread name, a square pulse in front of a fiber, a fiber group
  and the "fibers" header, an outlined square for a custom track; in the timeline's label column
  and in the "Threads and fibers" list of the Sources panel. Drawn with lines (the font has no
  icons). Names have about one font size less room; the splitter makes up for it.
* **Bottom panel splitter:** a thin line marks the divider above the Selection / Statistics / ...
  tabs (as the Selection panel's own divider already had), with a tooltip.
* `--screenshot` got `--find TEXT` (runs a search and shows the Find tab) and `--label-width W`,
  so the Find table can be checked without a display (it could not before).
* Tests: `find job matches zone arguments: key, value and key=value` (`test_viewer.cpp`; also
  `for_each_arg`) and `headless UI: the label column's splitter resizes the track names`
  (`test_ui.cpp`: drag in the tracks and over the corner, both limits, no drift, double-click,
  and that nothing else reacts).
* Verified on the working tree: Windows 11, MSVC 19.52, Release, full tree in `build/vs2026`: 0
  warnings outside `_deps`, ctest 26/26 (serial). Docker image rebuilt, `docker/ci.sh` with
  g++ 13 and with clang 18, one run each: warning-clean, ctest 25/25, Python 117 tests OK
  (2 skipped), viewer selftest PASS, `CI OK`. clang-format 22: nothing to change in the touched
  C/C++ files. Screenshots of synthetic data (`--synth 200000`): the Find table for
  `--find camera=cam` and `--find resnet` (a string-id value), the icons in the label column
  (threads, an arranged section, fiber groups) and in the Sources list, the label divider
  hovered (`--mouse`) and at `--label-width 300 / 420`, the line above the bottom tabs.
* Not verified: by hand (how the drag and the double-click feel, the icons at other UI scales
  than 1.0 and on a real trace), a custom track's icon (the synthetic data has none), the cost
  of an argument search on a large real trace (zones with arguments are decoded one by one,
  inside the 3 ms per frame budget).

### 2026-11-21: clang 18 in the test environments

* **Docker:** the image installs `clang-18` (before: `clang`, unused); `docker/ci.sh` passes
  `CC` / `CXX` on to CMake and prints the compiler version, so
  `docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux` is the full Linux run with
  clang 18.1.3 (libstdc++ 13). The default run is still g++ 13.
* **GitHub Actions:** the Linux job is a matrix: "Linux (g++, Ninja)" (name unchanged) and
  "Linux (clang 18, Ninja)", `fail-fast` off; the Python tests run only in the g++ job.
* **The first clang 18 build of the full tree was not warning-clean** (3 warnings that g++ 13
  and MSVC do not give), fixed: `messagef` passed `fmt ? fmt : ""` to `vsnprintf`
  (`-Wformat-zero-length`; a null format still records an empty message), an unused private
  field in `examples/coroutines.cpp`, an unused global in `test_coro.cpp`. No test failed.
* `test_coro.cpp` "coroutine sites" now also requires the function name, file and line with
  clang >= 18 (before: asserted for MSVC and g++ only, so clang would have fallen back
  silently); clang 18 reports all three, as the probe had measured.
* Verified on the working tree: Docker image rebuilt, `docker/ci.sh` with g++ 13.3 and with
  clang 18.1.3, one run each: warning-clean, ctest 25/25, Python 117 tests OK (2 skipped),
  viewer selftest PASS, `CI OK`. Windows, MSVC 19.52, `build/vs2026`: the three changed files
  recompiled with 0 warnings, ctest 26/26.
* `svkt_bench --quick` from those two runs (one run each, same container image, back to back,
  informational): static zone 21.7 ns (g++) / 21.2 ns (clang), named zone + 2 args 45.8 / 31.0
  ns, dyn-named zone + 2 args 51.9 / 36.7 ns. Not followed up: whether g++ 13's 15 ns on the
  zones with args is the payload encoding (compare open item 12).
* Not verified: the hosted clang 18 job (runs with the first push; the runner image is expected
  to have clang 18, and the job also installs the `clang-18` package); clang with libc++;
  sanitizers with clang.

### 2026-11-21: coroutines, per-function names and creation / await flows for `TracedPromise`

Asked for by an application whose generic task type (one promise type for every coroutine
function) traces coroutines by hand because `TracedPromise` named them all alike and drew only
waker arrows.

* **Sites.** `svkt_set_site(std::source_location)`, called from `get_return_object()` with a
  defaulted argument, names the fiber and the lifetime zone after the coroutine function and
  gives the lifetime zone the function's signature, file and line (`coro.hpp`, DESIGN 1.8
  "Coroutine sites"; fixed lock-free site table in `coro.cpp`). What the compilers report was
  measured with a probe, not assumed: g++ 11 and clang 18 function + file + line, MSVC 19.52 the
  same in `get_return_object()` but only the function in a constructor default argument, MSVC
  19.38 only the function, clang 15 nothing (the call then changes nothing).
* **Flows.** Creation (creator's zone → first slice, default on) and await (`co_await` → the
  awaited coroutine's completion → resumption, default on, needs `svkt_awaited()` on the
  awaiter); suspension flows at every other suspension point are opt-in. Switches:
  `svkt_flow_create` / `svkt_flow_await` / `svkt_flow_suspend` (decision 30).
* **`note_wake()` changed:** with a flow already pending in the fiber it records a step of that
  flow instead of beginning a new one (before: it replaced the pending id, and the earlier arrow
  never ended), and the pending slot is claimed with a compare-exchange, so two concurrent first
  notes make one flow. It records nothing, and takes no flow id, while the runtime level is above
  Normal. This also applies to plain `Fiber` / `FiberScope` users and the C API.
* One independent adversarial read of the change (a separate reviewer, reading only): no memory
  safety or data race finding. Fixed from it: an await id left in the awaited coroutine after the
  waiter continued (a later completion added a step to an ended flow), a flow begin overwriting a
  wake-up noted while the coroutine was still running, a lambda name cut at 47 bytes losing its
  marker in the viewer, the full site table taking the mutex on every further creation, flow ids
  taken while the level filters flows. Left as documented limits (DESIGN 1.8): a waiter destroyed
  while waiting leaves begin + step without an end; two waiters of one coroutine share one step;
  `short_function_name` misnames conversion operators and `decltype(auto)` return types (as the
  viewer did before).
* `fiber_short_name` moved from the viewer to `src/common/svkt/func_name.hpp`
  (`svkt::short_function_name`, shared with the client). New in it: leading unnamed-namespace
  qualifiers are dropped (all three compilers' spellings), and a g++ / clang lambda keeps its
  marker instead of being named like the function around it. This changes viewer labels and
  fiber groups of existing traces with such names.
* `TracedPromiseBase` grew from 176 to 192 bytes (site pointer, flow id of a waiting coroutine).
* Example and tests: `examples/coroutines.cpp` uses both (fibers are now `db_lookup` instead of
  `task`), `check_coroutines_flows.py` requires creation and await flows; `test_coro.cpp` has three
  new cases (sites; creation / await / creator → waker → first slice; suspension flows and the
  switches) and the first case now counts every flow kind exactly.
* Verified on the working tree: Windows 11, MSVC 19.52, Release, full tree in `build/vs2026`: 0
  warnings outside `_deps`, ctest 26/26 (serial). Docker (Ubuntu 24.04, g++ 13), `docker/ci.sh`:
  warning-clean, ctest 25/25, Python 117 tests OK (2 skipped), viewer selftest PASS, `CI OK`
  (the first Docker run failed one new assertion that expected the return type's template name
  in the signature; g++ prints the alias; the test was wrong, not the library). VS 2022 (MSVC
  19.38), `src/client` + `tests/client` only: warning-clean, `svkt_client_coro_tests` 10/10 (no
  file and line there, as measured). clang-format 22: nothing to change in the touched
  C/C++ files. One viewer screenshot of the example's trace (`--focus query --related all`): the
  creation and await arrows and the per-function fiber names show as intended. `fm_cost` numbers:
  `tests/stress/README.md`.
* Not verified: sanitizers (TSan / ASan) and the soak with the new flows; clang (the site test
  falls back when the compiler reports no location, but no clang build ran); the viewer by hand.
* Not done: nothing for the Python client (asyncio tasks get no creation or await flows); the
  soak apps still use `svkt_name` only.

### 2026-11-20: viewer, whole text of anything cut off in a tooltip

* Text that its panel or table column cuts off shows whole when the mouse rests on it, above
  the item's own explanation if it has one: Selection (title, values such as function and
  location, arguments, flow points), the cells and summary lines of Statistics, Messages and
  Find, and the Sources panel (process names, addresses, errors, counts). Text that fits gets
  no extra tooltip. Column headers, the bottom tabs and process nodes too narrow for their
  name put the name first in their tooltip; the timeline's arranged-section header and fiber
  rows name what they shorten (`item_cut_off`, `full_text_tooltip`, `text_tip` in
  `timeline_util.hpp`; DESIGN 4 "Tooltips").
* Verified: warning-clean Windows build, viewer tests 4/4, Docker Linux CI OK (g++ 13 checks
  the formats of the `text_tip` wrappers), and `--mouse` screenshots in narrow windows: a cut-off Selection value and argument, an uncut value (no tooltip), a Messages
  level and message, a Statistics number, header and summary line, a squeezed tab, a process
  node and a file line in Sources. Not checked: the Find table (no screenshot option runs a
  search; same helpers as Statistics), live sessions and discovered producers in Sources (need
  a producer), the timeline label rows, by hand.

### 2026-11-20: viewer, wall clock in the tooltip of every time shown in seconds

* Resting the mouse on a time in the bottom panels shows its wall clock (local time and UTC, and
  whose clock): Selection "begin" / "end", the points of a flow, the related zones list, the
  Time column of Messages and the Begin column of Find (`Timeline::wall_clock_tip`, DESIGN 4
  "Wall clock"). The clock is the one of the stream the time belongs to; a stream without clock
  samples falls back to the ruler's clock and says so.
* `--screenshot` got `--mouse X,Y`: the mouse rests at that pixel long enough for the tooltip
  there, so tooltips can be checked without a display.
* Verified: warning-clean Windows build, `svkt_viewer_tests` 38/38 (new: the tooltip text), and
  `--mouse` screenshots of the Selection rows, a flow point, the related list and Messages. Not
  checked: the Find table (no screenshot option runs a search; same mechanism as Messages), by
  hand, on Linux.

### 2026-11-20: viewer, "Threads and fibers" list fills the Sources panel

* The names list shows all names when they fit, else extends to the bottom of the Sources panel
  and scrolls inside (filter and bulk buttons stay visible); at least 6 rows, below that the
  panel scrolls. The drag handle is gone (its height saved in `imgui.ini` overrode the default).
  Verified with screenshots at window heights 500, 700 and 1000; not checked by hand or on Linux.

### 2026-11-20: viewer, names that matter first in "Threads and fibers"

* The names list puts the names whose toggle changes the timeline first (tinted), then a
  "not in the timeline now" divider and the others, dimmed: names all of whose tracks are idle in
  the view (*Hide idle tracks*), outside the arranged tracks (*only these*) or in hidden
  processes. Hidden names count by what showing them would add. `Timeline::filter_relevance()`,
  from the per-track result of the last layout (fiber groups by their idle flag). Test:
  `headless UI: the names that change the timeline when toggled`. Verified on Windows (viewer
  tests, screenshots); not checked by hand with mouse interaction or on Linux.

### 2026-11-20: review round 6, fix rounds 1 and 2 (committed as 14de577..81a8665)

First fix round (merged, verified on Windows and partly on Linux, see section 5):

* **Client core.** CONC-2: the service treats a switch count below its last reading (after
  `reset_slow_path_stats()`) as counting from 0 (open item 15). LC-6: a failed first `init()`
  frees the pool and tables (`free_global`, also used on DLL unload; with `lock_memory` on
  Windows the raised working-set minimum is not lowered again). LC-4: documented that
  `init()` after `shutdown()` applies only `min_level` (decision 19). Items 5b, 5c and 7: see
  open items 5 and 7 and DESIGN 1.2 "Thread exit hand-off".
* **Client IO.** CONC-1 and follow-ups: open item 10. LC-2 / CIO-R3: saves never throw and remove
  only a file they created. LC-3: `detail::fiber_leave_scope`; `FiberScope` grew 8 bytes and
  leaves only if its own fiber is the innermost frame. LC-1: discovery follows `bind_address`
  (decision 13); also, a failed registry-file rewrite (Windows: the rename fails while a
  consumer reads the `.ann` file) was never retried, so the file could show `busy=1` forever;
  it is retried at most every 250 ms. API-7: `cv_pipeline` begins its flow only after a
  successful queue push. Two new test-only hooks (`g_snapshot_listed_test_hook`,
  `g_save_test_hook`).
* **Macro header (`svkt.hpp`, `svkt_c.h`).** Every macro family evaluates nothing when compiled
  out (decision 23); `SVKT_ZONE_DYN*` / `SVKT_ZONE_NAMED_DYN` / `SVKT_ZONE_ARGS` evaluate their
  name and args only for an active zone and end in `(z.active() ? z.name(n) : z.self_())`;
  level-stripped `SVKT_FIBER_ZONE*` no longer evaluates its fiber expression; zone variables are
  `[[maybe_unused]]` (clang). Documented: one zone macro per line (`__LINE__`-based names),
  which arguments are evaluated at run time (decision 24), UTF-8 save paths, the C API as static
  library only (decision 16), the ODR rule for `TracedPromise` (decision 15). New test TU
  `tests/client/test_macro_patterns.cpp` with the shared `macro_patterns.inc` (also included by
  `test_compile_levels.cpp` and `test_disabled.cpp`): chaining, braced names, coroutines,
  side-effecting arguments, fiber-argument evaluation, counters per mode. Warning-free with MSVC
  19.52 `/W4`, g++ 11 / 12 / 13 and clang 14 / 15 / 18 (`-Wall -Wextra -Wpedantic`).
  README: the C API line now says "for C code linked against the static library; bindings need a
  self-built shared library" (matches `svkt_c.h` and DESIGN 1.10).
* **Reader / CLI.** RD-1: a fully read file source closes its file (saving over a loaded file
  works on Windows). RD-2: `save_svkt` writes the stream's own clock log (identity samples,
  thinned), no invented samples. RD-3: `ClockMap::to_ns` / `to_ticks` keep the base in integers
  (1 ns resolution beyond 2^53 ns of uptime). RD-5: counter min / max summaries stay right after
  evictions. OPEN-6: item 6. CLI-1 / CLI-2: `svkt capture` validates before touching `-o`;
  count options take whole numbers only; `--help` exits 0; `.SVKT` suffix in any case. Reader
  tests write their files under the temp directory (`tests/reader/temp_path.hpp`, RAII, per-pid
  non-ASCII names) and never pass UTF-8 paths to narrow CRT calls. `reader_cli_smoke` magic
  check: `file(READ ... LIMIT 8)` without `HEX` appends "\n" when the first line runs past 8
  bytes (and on Windows an 0x1a byte ends the read), so the check passed on Windows by luck and
  failed on Linux; it now compares hex.
* **Viewer.** VIEW-1: Z / toolbar / View menu "zoom to range" turns off auto-fit and follow live
  (new `Timeline::zoom_to_range`; wheel and W/S zoom still keep following; pan, zoom to range /
  zone and fit all stop it; tooltip and DESIGN 4 say so). VIEW-2 / VIEW-3: revealing a zone makes
  its hidden process visible; a name click in the related list reveals without selecting. VIEW-4:
  the wall-clock step no longer overflows `int64`. VIEW-5: decision 12 (to revert: the
  `keep_selection_row` block in `timeline.cpp`, its two call sites, the thread-loop hunk, the extra
  `layout_signature` mix, the DESIGN 4 sentence and the test block). VIEW-6: text nits, `--related`
  without a value reports it.
* **Python.** PY-1: the Windows 3.8 / 3.9 clock offset (decision 18). PY-2: a fiber zone ended
  by another task, a loop callback or an abandoned async generator's `aclose()` task is
  `CROSS_CONTEXT` and no longer resets the owner's depth (one `current_task()` lookup per fiber
  zone end, about 0.3-0.4 us on a loaded machine). PY-3: Chrome export `FiberSlice` args are only
  `fiber_track`. PY-4: `flow_begin()` returns a valid id before `init()`. PY-5: a forked child
  closes its copies of the listener, connection, announcer and epoll fds (verified in WSL).
* **Docs / CI / hygiene.** README: 26 / 25 tests, CLI flags, `SVKT_BUILD_SOAK` / `STRESS` /
  `SVKT_ONLY`; DESIGN 3 CLI block matches `usage()`; soak docs: `fm_soak`'s second argument is
  a file prefix; soak / stress READMEs use VS 2026; `python/README.md` examples start with
  `cd python`; `ci.yml`: master pushes not cancelled, `::warning::` annotation for tests that
  needed a rerun (the grep expects ctest's `Test #N: name ... ***Failed` line; confirmed only
  against a fake log); `.gitignore` covers a local scratch directory under `.claude/`.

Second fix round (every re-review finding; patches applied after the first merged tree):

* **Attach (CA-1..CA-4).** Decision 10: waiting default restored, non-parking attach opt-in.
  `attach_slow` has three modes: implicit (waits unless the switch is set), park
  (`register_thread`, `current_slot`) and no-park (`~Fiber` / `emit_fiber_end`, counts
  `fiber_meta_lost`). Under 16x parallel load 'many short-lived threads' + 'thread table full'
  failed 0 of 64 runs (40 of 192 with the non-parking default). `t_exit` and `t_create` are
  sampled under the pool lock (decision 11; before, a `t_create` sampled before a waiting
  attach could span `Streamer::start`'s hold and break the streamer's baseline rule). The exit
  hand-off list head moved to `Global::fl` next to `closed_head` (same 64-byte line,
  `static_assert`; the cache effect was not benchmarked). In a `fork()` child the next pool-lock
  acquisition retires inherited hand-off entries. New `test_pool` cases for each.
* **Snapshot (CIO-R1, tier-1 holes).** Open item 10: placement of early copies by source
  location (batched `src_where()`, up to 256 pieces per pool-lock hold), re-ageing of aged
  copies, stale marking past tier k. `g_snapshot_listed_test_hook` now takes the tier. New
  `test_tiers` cases (see item 10). CIO-R3: `FileOut` tries exclusive creation (`wbx`) first and
  falls back to `wb`; `*created` is set only for the exclusive case.
* **Macro header (API-R1..R5).** As in the macro bullet above (the second round is what made
  chaining, `co_await` in disabled macros, fiber-argument evaluation and braced names work).
  One known and documented exception: decision 23.
* **Reader (RC-REV-1, LINUX-cli_smoke, VR-1).** As in the reader bullet above. VR-2: the description of
  Hide idle tracks in this file was corrected (decision 12).
* **Python (PY-R1..R3).** `announce_interfaces_for_bind` (same rule as the C++
  `announce_interface_for_bind`; PROTOCOL 7.1 updated); on Windows 3.8 / 3.9 `ClockSync` every
  100 ms with 60 s retention (PROTOCOL 2.2 names this exception; a live consumer holds Python
  events back about 100 ms instead of up to 250 ms); the QPC offset documented as bounded, not
  exact. Tests: `test_discovery.AnnounceInterfaceTests`, the clock cadence test in
  `test_stream.py`. Python 117 tests OK on Windows 3.11.5 (5 skipped) and 3.8.10 (6 skipped) on
  the fixer's tree; Linux and 3.10 were not run for this round.

### 2026-11-19

* Viewer: tooltips for the toolbar, menus, status bar, Settings, bottom panels, Selection rows
  and buttons, flows, Statistics / Find / Messages, the Log, the Sources panel (discovery,
  address field with a `host:port` hint, live session) and the file dialog; existing control
  tooltips use `SetItemTooltip` and were checked against the code (26fdaca, DESIGN 4
  "Tooltips"). Docker Linux CI was OK (25/25) for it.
* Viewer: related zone buttons at the top of the Selection panel (40cfccc), the Selection panel
  adapts to its width with a draggable divider (f4e4c78).
* c14bf58 / PR #3: fibermeta test accounting excuses same-thread orphans after overload losses
  (open item 7).

### 2026-11-18

* Viewer: every zoom to zone (Selection panel, context menu, double-click, Find) also scrolls
  the zone's row into view; a reveal from a panel scrolls to the zone's row; a fully visible row
  never scrolls; the frame that finishes a reveal forces a layout rebuild (with hide idle tracks
  and a layout > 1 ms the reveal could miss the zone) (4562803, d170558, DESIGN 4 "Reveal").
* Viewer: smaller, animated mouse wheel zoom (ba4f08a); Find results sort by begin or duration
  (9703f08) and search as you type with a 200 ms debounce (edd594b); PR #2 merged (coroutines
  example fix).

### 2026-11-17

* Viewer: arrange tracks by flow ("by flow: NAME" section at the top, key R, Shift+R clears;
  a snapshot on purpose, later selections do not reorder it; DESIGN 4 "Arrange by flow"); focus
  on the arranged tracks (key O, sticky); track filter by name (Sources panel "Threads and
  fibers": a text filter with `a, b` any of and `-c` excludes, show / hide / only listed,
  right-click hides a name; hidden names are a set that survives a cleared model; DESIGN 4
  "Track filter"); hide idle tracks (on by default, key H; only rows with something in the
  visible range; scroll anchoring on the selection's track or the first track; a zone in an
  unlaid depth row reports "not shown"); wall-clock date and time (no protocol change:
  `ClockMap::realtime_offset_at`, `Stream::wall_clock_ns`, `svkt/reader/wall_clock.hpp`;
  Selection row, ruler hover, local / UTC ruler axis, `svkt info` prints the span); W/S zoom
  around the cursor and wheel zoom on the ruler; flow arrows never bend back in time.
* CI: GitHub Actions added (2030875), reader backpressure test fixed and `viewer_selftest`
  excluded on Windows (13b3e14), PR #1.
* Coroutines example fix (b4a3d70): the legacy connection steps scheduled the next step while
  still inside their `FiberScope`; a preemption longer than the step delay let another pool
  thread start the next step while the first still owned the fiber (`fiber_enter` refused, the
  step recorded on the thread track, and its `note_wake()` replaced the pending flow id). Every
  step now notes the wake-up inside the scope, leaves, then posts (rule in `svkt/coro.hpp` and
  DESIGN 1.8). WSL with 12 CPUs + 24 busy-loop hogs: HEAD example 10 of 10 failed, fixed 0 of 10.

### 2026-11-16

* Related zones (viewer feature, DESIGN 4 "Related zones"): `reader::RelatedSearch` computes the
  transitive closure over nesting and flow arrows (also through coroutine fibers, which Chrome
  cannot do for async slices); preceding / following / all connected toggle independently, are
  sticky and combinable; example `examples/async_pipeline.cpp` with a smoke test. One adversarial
  review (no crash / UB / hang; unbounded per-step work and stale list caches fixed). Known
  semantics: a `TracedPromise` wake-up ends in the innermost zone open at resumption, so
  "following" a long-lived coroutine includes all its zones; with `FiberScope` alone the wake-up
  end is unbound and the chain stops; a join links only the callback that triggered it.
* Fiber groups in the viewer: one group per coroutine function (`fiber_short_name` /
  `fiber_group_key` in `viewer/src/format.cpp`), a header row with an alive-count strip, expanded
  groups packed into as many rows as needed; setting "expand fiber groups up to N alive"
  (default 4). Asked for after a burst of 270 concurrent coroutines was unreadable.
* Linux container CI passes (8c31ce3); fault-injection test fixed for Python 3.12 (see 11-15).

### 2026-11-15

* Rounds 1 to 5 committed (section 4). Toolchain: Visual Studio 2026 (MSVC 19.52.37029), CMake
  4.5, GitHub CLI, Docker Desktop 29.9.3; VS 2022 (MSVC 19.38) still installed. Two fixes for
  CMake 4: doctest v2.4.11 -> v2.4.12 (older tags declare `cmake_minimum_required(VERSION
  3.0)`) and the `cli_smoke.cmake` regex `\[` -> `\\[`. `.clang-format` (clang-format 22) added
  and all sources reformatted. First real-container run of `docker/ci.sh` (Ubuntu 24.04, g++
  13.3): warning-clean, 24/24 in 2 of 3 runs (the third: open item 12 gate), Python 105 tests;
  Python 3.12 exposed a test-harness bug in `test_robustness` "one async exception at any
  bytecode" (no opcode trace events on the first traced call of a code path; fixed with a
  non-injecting warm-up run per operation; library code unaffected).
