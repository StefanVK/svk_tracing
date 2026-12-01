---
name: sanitize
description: Build and run the test suite and/or stress harness under ThreadSanitizer or ASan+UBSan in WSL, with the exact compiler, flags and options this repo needs.
disable-model-invocation: true
argument-hint: "[tsan|asan] [tests|stress]"
---

Run: $ARGUMENTS (default: `tsan tests`). Sanitizer builds run only in WSL2 Ubuntu 22.04, built in the WSL home (`~/...`, never `/mnt/d`), with `-G Ninja`. Source of truth: `tests/stress/README.md`.

## TSan

- Use g++-12 for BOTH compilers: `-DCMAKE_CXX_COMPILER=g++-12 -DCMAKE_C_COMPILER=gcc-12`. A gcc-11 C compiler pulls in gcc-11's libtsan and produces false positives.
- `-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" -DCMAKE_C_FLAGS="-fsanitize=thread -g"`
- `TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 history_size=4 report_signal_unsafe=0"`
- If every TSan binary dies at start with `FATAL: ThreadSanitizer: unexpected memory mapping` (WSL kernel with `vm.mmap_rnd_bits=32`, seen 2026-11-20), start them with `setarch x86_64 -R <binary>` (for ctest: `setarch x86_64 -R ctest ...`); no system setting needs to change.
- Expect 13 `-Wtsan` compile notes (2026-12-01; 12 before), all while compiling `src/client/core.cpp`: the existing `atomic_thread_fence` seqlock pattern, one note per inlined call site of its helpers, so the count moves when core.cpp's callers change. A note from any other file is new.

## ASan + UBSan

- `-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer` in C and C++ flags.
- `ASAN_OPTIONS=detect_leaks=1`. Never set `fast_unwind_on_malloc=0`.
- `LIBGL_ALWAYS_SOFTWARE=1` when the viewer tests run; with `DISPLAY` unset the viewer tests use xvfb.

## Targets

- tests: full tree, `ctest --test-dir <dir> --output-on-failure` (serially). Timing gates in the unit tests are disabled under sanitizers.
- stress: `-DSVKT_BUILD_STRESS=ON -DSVKT_ONLY="src/client;tests/stress"`, then `taskset -c 0-3 <dir>/bin/svkt_stress --seconds=300`.

## Judge

Count `WARNING: ThreadSanitizer`, `ERROR: AddressSanitizer`, `runtime error` and `ERROR: LeakSanitizer` in the logs (baseline: 0 for the client tests and the free-stack stress). The ASan stress run has a known harness-only leak report (`pure_writer`, stress.cpp:188). Report each finding with its stack, then delete the build dir unless the user wants to keep it.
