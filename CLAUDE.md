# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

SVKT: C++20 instrumentation tracing library for industrial computer-vision applications, plus reader, `svkt` CLI, Dear ImGui viewer and a pure-Python client speaking the same protocol. Windows and Linux.

Start by reading `docs/STATUS.md` (current state, open items, open decisions, how to run every harness). `docs/USER_GUIDE.md` is the user-facing usage documentation (the README is a short overview); `docs/PROTOCOL.md` is the normative wire/file format; `docs/DESIGN.md` is design and rationale (long: read the relevant section, not the whole file).

## Build and test

```
# Windows (CMake 4.x; VS 2022 also supported: -G "Visual Studio 17 2022")
cmake -S . -B build/<name> -G "Visual Studio 18 2026" -A x64
cmake --build build/<name> --config Release -j 8
ctest --test-dir build/<name> -C Release -j 8 -LE perf --output-on-failure   # everyday run, parallel
ctest --test-dir build/<name> -C Release -L perf --output-on-failure         # performance gates (serial, idle machine)
ctest --test-dir build/<name> -C Release -R <test> --output-on-failure

# Python client tests (pure stdlib)
cd python && python -m unittest discover -s tests       # one module: ... discover -s tests -p "test_tiers.py"; one test: ... -k <part of its name>
```

- Build into a subdirectory of `build/` and delete scratch build dirs afterwards: build trees are large.
- `-DSVKT_ONLY="src/client;tests/client"` builds only the listed component dirs (much faster than the full tree).
- Each client test executable is a separate process on purpose: the library state is process-global and `init()` runs at most once per process. Don't merge them.
- Tests bind 127.0.0.1 port 0 and use private registry / temp dirs, so ctest runs in parallel (exception: `svkt_example_minimal_smoke` runs the README example with its defaults, port 47474 with probing and the user's registry; no test may rely on 47474 being free). Wall-clock performance gates (`SVKT_PERF_EXPECT_LT/LE/GT/GE` in `tests/client/perf_gate.hpp`, Python `PERF_GATES` in `python/tests/helpers.py`) only fail with `SVKT_PERF_GATES=1`, which the `<test>_perf` ctest entries (label `perf`, `RUN_SERIAL`, `--gtest_filter=*Perf.*`) set; elsewhere a missed gate is only reported. Run them (`ctest -L perf`, Docker `-e PERF=1`) after a change to hot-path, lock or timing code, on an otherwise idle machine. A new latency / duty-cycle / promptness threshold goes through `SVKT_PERF_EXPECT_*` in a test whose suite name ends in `Perf` (`TEST(PoolPerf, ...)`; register its binary with `svkt_client_perf_test`); hang guards with a wide margin stay plain `EXPECT_*`s. `SVKT_STRESS_SECONDS=N` lengthens the time-bounded stress loops.
- C++ tests use plain GoogleTest (`#include <gtest/gtest.h>`); `tests/common/svkt_gtest.hpp` adds the two things it lacks, include it only where used: a fatal check inside a helper function or lambda is `SVKT_THROW_ON_FAILURE(EXPECT_...)` (`ASSERT_*` only returns from the helper and does not compile in one that returns a value; on the test's own thread only), `SVKT_NOTE(...)` prints a measurement. Tests must not depend on the order they run in (they share one process per binary): check a new or changed test by running its binary with `--gtest_shuffle` and a few `--gtest_random_seed=N`, and the test alone with `--gtest_filter=<Suite>.<Name>`.
- Integration tests return 77 for "skipped".
- The tree must stay cppcheck-clean with the version `docker/build_cppcheck.sh` pins (CI: the `cppcheck` job, and the Docker g++ 13 run, `CPPCHECK=0` skips it): `python3 tools/cppcheck.py -p <Ninja build dir with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON> [paths]` (CONTRIBUTING "cppcheck"; checks and the reason for each suppressed id are in its docstring). A false positive: `// cppcheck-suppress <id> ; <reason>` on the line before; don't enable `style` / `performance` or unsuppress an id without measuring its findings and cost on the tree first.
- Builds must stay warning-clean (`/W4 /permissive-`, `-Wall -Wextra -Wpedantic`); `docker/ci.sh` fails on any warning outside `_deps`.
- The tree must also stay clang-tidy-clean (`.clang-tidy`: defect checks only; it lists why each left-out check is out) with clang-tidy 18 (CI: the `clang-tidy 18` job, and the Docker clang 18 run, `TIDY=0` skips it) and 22 (Visual Studio 2026). Run: `python3 tools/clang_tidy.py -p <Ninja build dir with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON> --clang-tidy clang-tidy-18 [paths]` (CONTRIBUTING "clang-tidy"). An intentional exception: `// NOLINT(<check>): <reason>` at the line; don't add a check to the config without measuring its findings and cost on the tree first.
- Full Linux CI from Windows: `docker build -t svkt-linux -f docker/Dockerfile .` then `docker run --rm -v svkt-ccache:/ccache svkt-linux` (~2.5 min cold, ~1.5 min once the ccache volume is warm; Ubuntu 24.04 / g++ 13 / Python 3.12; parallel ctest without the perf entries; `-e PERF=1` adds them, the Python perf gates and `svkt_bench`; `-e BUILD_TYPE=Debug` builds and tests Debug, `-e SANITIZE=asan-ubsan` an ASan + UBSan build); the same with g++ 14: `docker run --rm -v svkt-ccache:/ccache -e CC=gcc-14 -e CXX=g++-14 svkt-linux`, with g++ 15 (from the toolchain test PPA): `docker run --rm -v svkt-ccache:/ccache -e CC=gcc-15 -e CXX=g++-15 svkt-linux`, and with clang 18: `docker run --rm -v svkt-ccache:/ccache -e CC=clang-18 -e CXX=clang++-18 svkt-linux`. Always pass the `svkt-ccache` volume: without it every run recompiles everything (~1.5-4 min of build per run). Run all four after a change to the library, reader or protocol: each compiler reports warnings the others do not. The four may run concurrently (they share the volume; never with `PERF=1`); a failure seen only in a concurrent run must still be reproduced in a solo run before it is debugged. A GUI-only (`viewer/`) change needs no client timing tests: the Windows build and `svkt_viewer_tests`, plus for a non-trivial one a single Linux compiler with `-e CTEST_ARGS="-R viewer"`. `.dockerignore` is an allowlist: a new top-level source directory must be added to it.
- Performance gates measure wall time, so even in the serial perf run a loaded or virtualized machine can fail them once; rerun the single test (`--gtest_filter=<Suite>.<Name>`, with `SVKT_PERF_GATES=1`) before calling it a regression, and record repeat failures in STATUS.md.
- Soak, stress and sanitizer harnesses are opt-in (`SVKT_BUILD_SOAK`, `SVKT_BUILD_STRESS`): use `/soak` and `/sanitize`.
- Exclude `build*/`, `out/`, `.vs/`, `.cache/` from searches: they hold thousands of third-party and scratch files.

## Hot-path rules (src/client)

Goal: tracing must never stall the traced application.

- Recording path: no heap allocation, no syscalls, no I/O.
- Locks are acceptable on the hot path only if held briefly (no allocation, syscall or I/O inside). Lock-freedom is not a goal in itself; prefer simple briefly-locked designs over complex lock-free ones.
- Trace memory is a shared chunk pool across threads. Never introduce per-thread rings or large per-thread buffers (idle threads must not reserve memory).
- App threads never wait for the pool lock on the chunk-switch path: bounded `try_lock` spin, then drop the event with accounting (`events_dropped_no_chunk`) and back off. App threads only `try_lock` tier mutexes.
- Nothing on the app path may wake another thread (the service thread is polled). No yielding in loops (`SwitchToThread` can give away a whole quantum).
- Bulk users (service, snapshot, streamer) never park in the kernel on the pool lock: use `lock_bulk()` / `lock_urgent()` / `polite_lock()` (DESIGN.md "lock policy").
- Memory-ordering sequences in DESIGN.md (chunk switch, committed publication, closed list) are load-bearing: change them only together with the doc.
- Trace memory contains no pointers (DLL unload must never make the streamer dereference freed memory).
- `thread_local` state must stay trivially constructible and destructible; global state is never destroyed in an exe, and is released only on Windows DLL unload (DESIGN.md "global state").

## Protocol and cross-implementation

- A change to wire messages, record kinds or the file format must update `src/common/svkt/protocol.hpp`, the client, the reader, the Python client, both test decoders and `docs/PROTOCOL.md` together: see the `protocol-change` skill.
- Python mirrors the C++ client in `python/svkt` (no chunk pool; budgets in records). Keep behaviour consistent where PROTOCOL.md specifies it.
- The reader must never crash on malformed input.

## Repo

- `.vscode/` is the user's and stays uncommitted.
- Commit style: plain descriptive subject (no conventional-commit prefix), bullet-list body; docs (`STATUS.md`, `DESIGN.md`, `PROTOCOL.md`, `USER_GUIDE.md`, `README.md`) are updated in the same commit as the code they describe. `STATUS.md` holds only the current state, open items and decisions (keep each item short: state, what is left, next step); a closed item is removed (its number stays reserved), and its closing note plus measurements and investigation detail go into the change log of `docs/HISTORY.md`.
- `.gitattributes` forces LF for `*.sh`, `*.py` and `Dockerfile`.
- Prebuilt `svkt_viewer` / `svkt` (release archives, PyPI `svkt-viewer`): `tools/release/`, `.github/workflows/binaries.yml` (CONTRIBUTING "Releasing"). They must need nothing beyond the OS: no new linked library (Linux: only glibc / libstdc++ / libgcc_s, glibc 2.28 symbols; Windows: static C++ runtime, no DLLs); a new runtime dependency breaks the release build, which runs outside the everyday CI matrix (master pushes, packaging PRs, by hand).
- C/C++ is formatted with clang-format **22** and `.clang-format` (other versions format differently). Format edited C/C++ files before committing: `<VS 2026>\VC\Tools\Llvm\x64\bin\clang-format.exe -i --style=file <files>`. `SortIncludes` is off on purpose (Windows include order).
- Performance numbers: the tables of `docs/PERFORMANCE.md` are generated from the result files in `bench/results` (`python bench/bench_report.py report "bench/results/*.json" --into docs/PERFORMANCE.md`); never edit them by hand. A new machine: `bench/bench_report.py run` (CONTRIBUTING "Benchmark results of a machine"). The text above the tables and the few numbers in `README.md` and `docs/USER_GUIDE.md` ("What SVKT does") are written by hand: check them against the tables after a change, and state a claim about latency tails as what was measured where (they differ per machine and per day).
