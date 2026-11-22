#!/usr/bin/env bash
# Linux CI script: configure + build everything (library, reader, CLI, viewer, examples, bench, tests), then run
#   1. ctest in parallel: client, reader, viewer and example smoke tests plus the cross-component integration tests
#      (tests/integration: C++ and Python producers -> svkt capture -> info/convert/JSON, SaveRequest,
#      multi-process flows, viewer --open --screenshot under xvfb-run), performance gates not enforced,
#   2. the pure-Python client test suite,
#   3. the viewer self-test (synthetic data, zoom/pan sweep) under Xvfb with software GL,
#   4. with PERF=1 only: the performance gates (ctest label perf, serially) and a short svkt_bench run
#      (informational; prints overhead numbers, never fails the build on timing).
#
# Usage (from the repo root):   docker/ci.sh            or inside the container: docker run --rm svkt-linux
# Environment: BUILD (build dir, default build/linux-ci), JOBS (parallel build jobs, default nproc),
#              CTEST_JOBS (parallel tests, default nproc), CTEST_ARGS (extra ctest arguments),
#              PERF=1 to enforce the wall-clock performance gates (C++ and Python) and run the benchmark: after a
#              change to hot-path, lock or timing code, on an otherwise idle machine; SKIP_BENCH=1 skips the benchmark,
#              SVKT_STRESS_SECONDS=N runs the time-bounded stress loops for N seconds (default 2-3),
#              CC / CXX (compiler, read by CMake when BUILD is first configured; default: the system g++),
#              CCACHE=0 to build without ccache (used when installed; persist it with -v svkt-ccache:/ccache).
# g++ 14:      docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux
# clang 18:    docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux   (builds against the newest libstdc++
#              installed, 14 in the image, not the default g++'s: the "Selected GCC installation" line below)
set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build/linux-ci}
JOBS=${JOBS:-$(nproc)}
CTEST_JOBS=${CTEST_JOBS:-$(nproc)}
PERF=${PERF:-0}
section() { printf '\n==== %s ====\n' "$*"; }

section "configure"
"${CXX:-c++}" --version | sed -n 1p   # sed reads to the end: no SIGPIPE under pipefail
"${CXX:-c++}" -v -x c++ -E /dev/null -o /dev/null 2>&1 | grep "Selected GCC installation" || true   # clang only
LAUNCHER=()
if [ "${CCACHE:-1}" != "0" ] && command -v ccache >/dev/null; then
  LAUNCHER=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release "${LAUNCHER[@]}"

section "build"
[ ${#LAUNCHER[@]} -gt 0 ] && ccache --zero-stats >/dev/null
cmake --build "$BUILD" -j"$JOBS" 2>&1 | tee "$BUILD/build.log"
[ ${#LAUNCHER[@]} -gt 0 ] && ccache --show-stats | sed -n '1,6p'   # hit rate (shared volume: includes concurrent runs)
if grep -E "warning:" "$BUILD/build.log" | grep -v "/_deps/" ; then
  echo "error: compiler warnings in SVKT sources (see above)"; exit 1
fi

section "ctest"
# Parallel: every test server binds 127.0.0.1 port 0 and each process has private registry / temp dirs. The
# wall-clock performance gates (label perf, SVKT_PERF_CHECK) are not enforced here; PERF=1 runs them below,
# serially. Without a DISPLAY the viewer tests use xvfb-run themselves.
env -u DISPLAY ctest --test-dir "$BUILD" --output-on-failure --timeout 600 -j"$CTEST_JOBS" -LE perf ${CTEST_ARGS:-}

section "python client tests"
(cd python && PYTHONDONTWRITEBYTECODE=1 SVKT_PERF_GATES="$PERF" python3 -m unittest discover -s tests -v)

section "viewer selftest (Xvfb, software GL)"
xvfb-run -a -s "-screen 0 1600x900x24" "$BUILD/bin/svkt_viewer" --selftest --zones 2000000

if [ "$PERF" = "1" ]; then
  section "ctest performance gates (serial)"
  env -u DISPLAY ctest --test-dir "$BUILD" --output-on-failure --timeout 600 -L perf ${CTEST_ARGS:-}
  if [ "${SKIP_BENCH:-0}" != "1" ]; then
    section "svkt_bench (informational)"
    timeout 600 "$BUILD/bin/svkt_bench" --quick || echo "warning: svkt_bench exited with $?"
  fi
fi
echo
echo "CI OK"
