# Soak harness: simulated industrial computer-vision application

Opt-in (default OFF), not part of the default build or CI. Sources only; nothing here
is product code. Kept so that any later round, or you, can re-run the long, adversarial
scenarios that found most of the round 4 and 5 defects.

## What it simulates

`soak_app` (C++, links `svkt::internal` for the slow-path counters):

* 4 cameras at 60 fps -> 2 decoders -> 8 worker threads (churned) -> a publisher that
  sends results by HTTP to a Python WSGI app (`py_app.py`, uses the Python client).
* a coroutine IO layer (hundreds of `TracedPromise` fibers, waker flows) plus
  `FiberScope` "legacy connections", short-lived housekeeping threads and thread bursts.
* periodic `svkt::save()`, one `export_chrome_json()`, `set_min_level()` cycles.
* self-measures the latency of a sample of macro calls (and an empty timing baseline) and
  samples RSS / commit / handles / threads every 10 s; writes a JSON report.

`driver.py` runs `soak_app` + `py_app.py` for N minutes while consumers connect, capture,
disconnect and get killed, send SaveRequests and SetStreamLevel, misbehave on a raw
socket, optionally run the viewer, and validates every capture/save with
`soak_ctl validate` (`--edge-ms`: ignore the newest/oldest edge). `analyze.py` summarises
the JSON report (latency percentiles, >1 ms outliers classified on-CPU/off-CPU,
preempted/blocked). `soak_ctl` is the validating consumer / SaveRequest / level client.

`fm_soak` (+ `analyze_truth.py`): the round-5 fiber-metadata soak. About 3000 fibers/s
(TracedPromise sessions + child tasks, FiberScope connections, explicit Fiber churn,
long-lived fibers) with a **ground-truth log** of every fiber (create parent/name/t_create,
renames, destruction), periodic `save()` and in-process connect histories. The analyzer
cross-checks every TrackDef (name, parent, t_create), TrackEnd for fibers dead before the
save, and no TrackEnd for fibers alive after it. Small probes: `fiber_probe*.cpp`,
`fiber_many.cpp` (200k fibers), `wake_probe.cpp`.

## Build

In tree (builds the whole tree incl. the CLI; restrict with `SVKT_ONLY`):

    cmake -S . -B build/soak -DSVKT_BUILD_SOAK=ON -DSVKT_BUILD_TESTS=OFF -DSVKT_BUILD_VIEWER=OFF \
          -DSVKT_BUILD_EXAMPLES=OFF -DSVKT_BUILD_BENCH=OFF -DSVKT_ONLY="src/client;src/reader;tools/cli;tests/soak"
    cmake --build build/soak --config Release -j 8

Standalone: `cmake -S tests/soak -B build/soak`. Windows uses
`-G "Visual Studio 18 2026" -A x64`, WSL/Linux `-G Ninja -DCMAKE_BUILD_TYPE=Release`. On WSL
build in the Linux filesystem (`~/...`), not under `/mnt/d`.

## Run

**Use absolute paths** (the driver changes directory). Executables land in `build/soak/bin` (`bin/Release` with the VS generator).

    python tests/soak/driver.py --bin <abs>/build/soak/bin/Release --cli <abs>/build/soak/bin/Release/svkt.exe \
        --repo <abs repo> --data <abs>/build/soak-data --minutes 30 [--viewer <svkt_viewer>] [--seed N]
    python tests/soak/analyze.py build/soak-data/<soak_app json report>

(`driver.py` writes `driver.log` and `driver_summary.json` into `--data`; any line
`PROBLEM:` is a failure.) Without the driver: `soak_app --minutes 10 --out report.json
--save-every 120 --port-file ports.txt` and use `soak_ctl` by hand.

Constrained CPUs and CPU hogs (this is what exposed the lock-latency problems; on an idle
12-core machine nothing is stressed):

* WSL/Linux: `taskset -c 0-3 python3 tests/soak/driver.py ...` and 4 hogs:
  `for i in 1 2 3 4; do (taskset -c 0-3 sh -c 'while :; do :; done' &) ; done` (kill them
  afterwards).
* Windows: `start /affinity F /b ...` or `Start-Process` + `$p.ProcessorAffinity = 0xF`, and
  a few busy-loop processes with the same affinity.

fiber-metadata soak: `fm_soak <seconds> <prefix> [...]` (`<prefix>` is a file name prefix such as `<abs>/build/soak-data/fm`, not a
directory: it writes `<prefix>.truth`, `<prefix>.saves`, `<prefix>_s1.svkt`) then
`python tests/soak/analyze_truth.py <prefix>` (see the header comment of `fm_soak.cpp`).

## What to check

* `driver.log` has no `PROBLEM:`; every capture/save validates (no torn records, valid
  nesting, flows resolved, Dropped accounted, JSON parses).
* soak_app: no stall > 1 ms attributed to svkt (>1 ms outliers should be off-CPU
  preemption: `analyze.py` "off-cpu preempted"), RSS and handle counts flat after warm-up,
  0 or small accounted drops, `slow_path` counters plausible (self-recycles, lock timeouts,
  backoff drops).
* fm_soak: named >= 99.9%, mismatched 0, anonymous-and-not-ended 0, TrackDef after first
  reference 0, TrackEnd for 100% of fibers dead before the save, alive-but-ended 0.

## Baselines (12-thread desktop; details in the change log of docs/HISTORY.md)

* 2026-12-01, `driver.py --minutes 30` (Windows, CPUs 0-3 + 4 hogs, machine otherwise idle), judged
  by the FIFO validator: 1975 s, 14 captures, 39 files valid, unexplained flows 0; drops 0,
  self-recycles 29, max chunk switch 945 us; 1 outlier > 1 ms among the timed app calls (1.9 ms
  wall, 5 us CPU: off-CPU, not svkt); handles 112-114, 26 threads; RSS 114-237 MB after warm-up.
* 2026-12-01, the same on Linux (WSL2 Ubuntu 22.04, g++ 12, `taskset -c 0-3` + 4 hogs): 1839 s, 37
  files valid, unexplained flows 0; drops 0, self-recycles 26, max chunk switch 4.0 ms; 49 outliers
  > 1 ms, all `preempted(niv)` (~10 us CPU; 6 in the uninstrumented baseline calls), none with a
  chunk switch; fds 11-13, 26 threads; RSS ~300 MB after warm-up, 412 MB at most (a capture).

* 2026-11-23, `driver.py --minutes 30` on 4dfaeed (Windows, CPUs 0-3 + 4 hogs, machine otherwise
  idle): 1838 s, 11 captures; drops 0, self-recycles 29, max chunk switch 366 us; 11 outliers
  > 1 ms among the timed app calls (frame max 18.1 ms), all off-CPU preemption, none attributed
  to svkt; handles 113-114, 26 threads; RSS 102 MB -> 196-220 MB once the pool had filled
  (~10 min), flat after that. Its flows were judged by a validator rule replaced since (f1e5a41,
  FIFO frontiers); the 2026-12-01 run above is judged by that.
* 2026-11-23, `fm_soak` 60 s, same setup: 2917 fibers/s, named 99.981% (worst file 99.95%),
  mismatched 0, TrackEnd for 100% of 555834 dead fibers, `fiber_meta_lost` 0, dropped 0.

* round-4 `soak_app`, 30 min, saves every 180 s (Windows): RSS 102 -> 108 MB, handle count
  120 -> 120, 0 drops; fiber names 99.97-99.99% named with parent in every save;
  TrackEnd for 99.67-100% (the rest alive).
* round-5 `fm_soak`, 60 s, 3130 fibers/s, default tiers: named 99.97-99.99% (Windows),
  99.9% (WSL), 0 misattributed, TrackEnd for 100% of dead fibers.
* hot-path overhead of the instrumented app calls: see `tests/stress/README.md`.
