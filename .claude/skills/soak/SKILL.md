---
name: soak
description: Build and run the opt-in soak (simulated CV application, fiber-metadata ground truth) or stress harnesses under CPU contention and judge the result. Use after changes to src/client concurrency, the chunk pool, lock policy or fiber handling.
disable-model-invocation: true
argument-hint: "[soak|fm|stress] [minutes] [windows|wsl]"
---

Run the requested harness: $ARGUMENTS (default: `soak 30 windows`). Full details: `tests/soak/README.md`, `tests/stress/README.md`; baselines to compare against are in those files (older ones: `docs/HISTORY.md` section 4).

Before starting, tell the user the expected wall-clock time and that it occupies 4 CPUs plus hogs; long runs go in the background.

## Build (Release)

Windows uses `-G "Visual Studio 18 2026" -A x64` and binaries land in `bin/Release`; WSL uses `-G Ninja -DCMAKE_BUILD_TYPE=Release`, builds in the WSL home (`~/...`, never `/mnt/d`) and binaries land in `bin`.

- soak / fm:
  `cmake -S . -B build/soak -DSVKT_BUILD_SOAK=ON -DSVKT_BUILD_TESTS=OFF -DSVKT_BUILD_VIEWER=OFF -DSVKT_BUILD_EXAMPLES=OFF -DSVKT_BUILD_BENCH=OFF -DSVKT_ONLY="src/client;src/reader;tools/cli;tests/soak"`
- stress:
  `cmake -S . -B build/stress -DSVKT_BUILD_STRESS=ON -DSVKT_ONLY="src/client;tests/stress"`

then `cmake --build <dir> --config Release -j 8`.

## Contention is mandatory

An idle 12-core machine stresses nothing. Pin the run to 4 CPUs and add 4 busy-loop hogs on the same CPUs:
- WSL: `taskset -c 0-3 ...`; hogs: `for i in 1 2 3 4; do (taskset -c 0-3 sh -c 'while :; do :; done' &) ; done`
- Windows: `Start-Process` the harness and set `$p.ProcessorAffinity = 0xF`; start 4 busy-loop processes with the same affinity.
Always kill the hogs afterwards, also on failure.

## Run

- soak: absolute paths are required (the driver changes directory):
  `python tests/soak/driver.py --bin <abs>/build/soak/bin/Release --cli <abs>/build/soak/bin/Release/svkt.exe --repo <abs repo> --data <abs>/build/soak-data --minutes <N>`
  then `python tests/soak/analyze.py <abs>/build/soak-data/<soak_app json report>`.
- fm: `fm_soak <seconds> <abs prefix>` (a file name prefix such as `<abs>/build/soak-data/fm`, not a directory) then `python tests/soak/analyze_truth.py <abs prefix>`.
- stress: `svkt_stress --seconds=<N>` (add `--hook` to reproduce STATUS open item 10).

## Judge

- soak: any `PROBLEM:` line in `driver.log` is a failure. No stall > 1 ms attributed to svkt (outliers must classify as off-CPU preemption in analyze.py); RSS and handle counts flat after warm-up; drops 0 or small and accounted.
- fm: named >= 99.9%, mismatched 0, anonymous-and-not-ended 0, TrackEnd for 100% of fibers dead before the save, alive-but-ended 0.
- stress: lines starting with `FAIL` and a non-zero exit code. Known: "silent holes" under the extreme-overload default are an open, pre-existing issue (STATUS open item 10); report counts against the baseline instead of calling it a regression.

Report numbers next to the baselines, then delete `build/soak-data` and other scratch output unless the user wants to keep them.
