# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

SVKT: C++20 instrumentation tracing library for industrial computer-vision applications, plus reader, `svkt` CLI, Dear ImGui viewer and a pure-Python client speaking the same protocol. Windows and Linux.

Start by reading `docs/STATUS.md` (current state, open items, open decisions, how to run every harness). `docs/PROTOCOL.md` is the normative wire/file format; `docs/DESIGN.md` is design and rationale (long: read the relevant section, not the whole file).

## Build and test

```
# Windows (CMake 4.x; VS 2022 also supported: -G "Visual Studio 17 2022")
cmake -S . -B build/<name> -G "Visual Studio 18 2026" -A x64
cmake --build build/<name> --config Release -j 8
ctest --test-dir build/<name> -C Release --output-on-failure        # ~2 min, run serially
ctest --test-dir build/<name> -C Release -R <test> --output-on-failure

# Python client tests (pure stdlib)
cd python && python -m unittest discover -s tests       # one module: ... discover -s tests -p "test_tiers.py"; one test: ... -k <part of its name>
```

- Build into a subdirectory of `build/` and delete scratch build dirs afterwards: build trees are large.
- `-DSVKT_ONLY="src/client;tests/client"` builds only the listed component dirs (much faster than the full tree).
- Each client test executable is a separate process on purpose: the library state is process-global and `init()` runs at most once per process. Don't merge them.
- Tests bind 127.0.0.1 ports with short heartbeat deadlines: don't run ctest in parallel (`-j`).
- Integration tests return 77 for "skipped".
- Builds must stay warning-clean (`/W4 /permissive-`, `-Wall -Wextra -Wpedantic`); `docker/ci.sh` fails on any warning outside `_deps`.
- Full Linux CI from Windows: `docker build -t svkt-linux -f docker/Dockerfile .` then `docker run --rm -v svkt-ccache:/ccache svkt-linux` (~5 min cold, ~4 min once the ccache volume is warm; Ubuntu 24.04 / g++ 13 / Python 3.12); the same with g++ 14: `docker run --rm -v svkt-ccache:/ccache -e CC=gcc-14 -e CXX=g++-14 svkt-linux`, and with clang 18: `docker run --rm -v svkt-ccache:/ccache -e CC=clang-18 -e CXX=clang++-18 svkt-linux`. Always pass the `svkt-ccache` volume: without it every run recompiles everything (~1.5-4 min of build per run). Run all three after a change to the library, reader or protocol: each compiler reports warnings the others do not. The three may run concurrently (they share the volume), but the client timing tests (`svkt_client_pool_tests` max_emit_us, `svkt_client_fibermeta_tests`, python `test_robustness` lock checks) are load-sensitive: a failure seen only in a concurrent run must be reproduced in a solo run before it is debugged. A GUI-only (`viewer/`) change needs no client timing tests: the Windows build and `svkt_viewer_tests`, plus for a non-trivial one a single Linux compiler with `-e CTEST_ARGS="-R viewer" -e SKIP_BENCH=1`. `.dockerignore` is an allowlist: a new top-level source directory must be added to it.
- Timing gates in the client tests measure wall time, so a loaded or virtualized machine can fail them once; rerun the single test case (`-tc="<name>"`) before calling it a regression, and record repeat failures in STATUS.md.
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
- Commit style: plain descriptive subject (no conventional-commit prefix), bullet-list body; docs (`STATUS.md`, `DESIGN.md`, `PROTOCOL.md`, `README.md`) are updated in the same commit as the code they describe.
- `.gitattributes` forces LF for `*.sh`, `*.py` and `Dockerfile`.
- C/C++ is formatted with clang-format **22** and `.clang-format` (other versions format differently). Format edited C/C++ files before committing: `<VS 2026>\VC\Tools\Llvm\x64\bin\clang-format.exe -i --style=file <files>`. `SortIncludes` is off on purpose (Windows include order).
