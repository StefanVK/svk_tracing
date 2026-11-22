#!/usr/bin/env bash
# Linux CI script: configure + build everything (library, reader, CLI, viewer, examples, bench, tests), then run
#   1. ctest: client, reader, viewer and example smoke tests plus the cross-component integration tests
#      (tests/integration: C++ and Python producers -> svkt capture -> info/convert/JSON, SaveRequest,
#      multi-process flows, viewer --open --screenshot under xvfb-run),
#   2. the pure-Python client test suite,
#   3. the viewer self-test (synthetic data, zoom/pan sweep) under Xvfb with software GL,
#   4. a short svkt_bench run (informational; prints overhead numbers, never fails the build on timing).
#
# Usage (from the repo root):   docker/ci.sh            or inside the container: docker run --rm svkt-linux
# Environment: BUILD (build dir, default build/linux-ci), JOBS (parallel build jobs, default nproc),
#              CTEST_ARGS (extra ctest arguments), SKIP_BENCH=1 to skip the benchmark,
#              CC / CXX (compiler, read by CMake when BUILD is first configured; default: the system g++),
#              CCACHE=0 to build without ccache (used when installed; persist it with -v svkt-ccache:/ccache).
# g++ 14:      docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux
# clang 18:    docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux   (builds against the newest libstdc++
#              installed, 14 in the image, not the default g++'s: the "Selected GCC installation" line below)
set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build/linux-ci}
JOBS=${JOBS:-$(nproc)}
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
# Serial on purpose: the streaming-server tests use short heartbeat/send deadlines and the integration tests
# start several producer processes; running them side by side on a small container makes them timing-flaky.
# Without a DISPLAY the viewer tests use xvfb-run themselves.
env -u DISPLAY ctest --test-dir "$BUILD" --output-on-failure --timeout 600 ${CTEST_ARGS:-}

section "python client tests"
(cd python && PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests -v)

section "viewer selftest (Xvfb, software GL)"
xvfb-run -a -s "-screen 0 1600x900x24" "$BUILD/bin/svkt_viewer" --selftest --zones 2000000

if [ "${SKIP_BENCH:-0}" != "1" ]; then
  section "svkt_bench (informational)"
  timeout 600 "$BUILD/bin/svkt_bench" --quick || echo "warning: svkt_bench exited with $?"
fi
echo
echo "CI OK"
