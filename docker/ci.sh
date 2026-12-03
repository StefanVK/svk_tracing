#!/usr/bin/env bash
# Linux CI script: check that the public headers are ASCII, configure + build everything (library, reader, CLI,
# viewer, examples, bench, tests), with clang also clang-tidy (.clang-tidy, tools/clang_tidy.py), then run
#   1. ctest in parallel: client, reader, viewer and example smoke tests plus the cross-component integration tests
#      (tests/integration: C++ and Python producers -> svkt capture -> info/convert/JSON, SaveRequest,
#      multi-process flows, viewer --open --screenshot under xvfb-run), performance gates not enforced,
#   2. the pure-Python client test suite,
#   3. Release build without sanitizers only: the viewer self-test at scale (2M synthetic zones, zoom/pan sweep)
#      under Xvfb with software GL (ctest's viewer_selftest runs a smaller one in every mode),
#   4. with PERF=1 only: the performance gates (ctest label perf, serially) and a short svkt_bench run
#      (informational; prints overhead numbers, never fails the build on timing).
# The Release run with the default g++ also runs cppcheck (tools/cppcheck.py, fails on any finding) right after the
# configure: it needs the compile commands, not the build.
#
# Usage (from the repo root):   docker/ci.sh            or inside the container: docker run --rm svkt-linux
# Environment: BUILD (build dir, default build/linux-ci; build/linux-ci-<build type>[-asan] for the other modes),
#              BUILD_TYPE (CMAKE_BUILD_TYPE, default Release; e.g. Debug, RelWithDebInfo),
#              SANITIZE=asan-ubsan for an AddressSanitizer + UndefinedBehaviorSanitizer build (default build type
#              RelWithDebInfo, tests serially unless CTEST_JOBS is set; recipe: .claude/skills/sanitize/SKILL.md),
#              JOBS (parallel build jobs, default nproc),
#              CTEST_JOBS (parallel tests, default nproc), CTEST_ARGS (extra ctest arguments),
#              PERF=1 to enforce the wall-clock performance gates (C++ and Python) and run the benchmark: after a
#              change to hot-path, lock or timing code, on an otherwise idle machine; Release without SANITIZE only;
#              SKIP_BENCH=1 skips the benchmark,
#              SVKT_STRESS_SECONDS=N runs the time-bounded stress loops for N seconds (default 2-3),
#              TIDY=0 / 1: clang-tidy-18 over the sources after the build (fails on any finding); default 1 in the
#              clang Release build without SANITIZE, else 0; needs CXX=clang++-*,
#              CC / CXX (compiler, read by CMake when BUILD is first configured; default: the system g++),
#              CCACHE=0 to build without ccache (used when installed; persist it with -v svkt-ccache:/ccache),
#              CPPCHECK=0 / 1: cppcheck over the sources (~30 s on 12 cores); default 1 in the Release build without
#              SANITIZE with the default compiler (CXX unset), else 0.
# g++ 14:      docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux
# g++ 15:      docker run --rm -e CC=gcc-15 -e CXX=g++-15 svkt-linux
# clang 18:    docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux   (builds against the newest libstdc++
#              installed, 15 in the image, not the default g++'s: the "Selected GCC installation" line below;
#              runs clang-tidy too)
# Debug:       docker run --rm -e BUILD_TYPE=Debug svkt-linux
# ASan+UBSan:  docker run --rm -e SANITIZE=asan-ubsan svkt-linux   (LeakSanitizer needs ptrace: on a Docker without
#              ptrace in its default seccomp profile add --cap-add SYS_PTRACE)
set -euo pipefail
cd "$(dirname "$0")/.."

SANITIZE=${SANITIZE:-}
case "$SANITIZE" in
  "" | 0) SANITIZE="" ;;
  asan-ubsan) ;;
  *) echo "error: SANITIZE=$SANITIZE is not supported (use asan-ubsan)"; exit 2 ;;
esac
if [ -n "$SANITIZE" ]; then
  BUILD_TYPE=${BUILD_TYPE:-RelWithDebInfo}
else
  BUILD_TYPE=${BUILD_TYPE:-Release}
fi
if [ "$BUILD_TYPE" = "Release" ] && [ -z "$SANITIZE" ]; then
  DEFAULT_MODE=1
  BUILD=${BUILD:-build/linux-ci}
else
  DEFAULT_MODE=0
  BUILD=${BUILD:-build/linux-ci-${BUILD_TYPE,,}${SANITIZE:+-asan}}
fi
JOBS=${JOBS:-$(nproc)}
if [ -n "$SANITIZE" ]; then
  CTEST_JOBS=${CTEST_JOBS:-1}
else
  CTEST_JOBS=${CTEST_JOBS:-$(nproc)}
fi
IS_CLANG=0
case "$(basename "${CXX:-c++}")" in clang++*) IS_CLANG=1 ;; esac
if [ "$IS_CLANG" = "1" ] && [ "$DEFAULT_MODE" = "1" ]; then
  TIDY=${TIDY:-1}
else
  TIDY=${TIDY:-0}
fi
if [ "$TIDY" = "1" ] && [ "$IS_CLANG" != "1" ]; then
  echo "error: TIDY=1 needs the clang build (CC=clang-18 CXX=clang++-18): clang-tidy reads its compile commands"
  exit 2
fi
PERF=${PERF:-0}
if [ "$PERF" = "1" ] && [ "$DEFAULT_MODE" != "1" ]; then
  echo "error: PERF=1 measures wall time and needs the Release build without SANITIZE (BUILD_TYPE=$BUILD_TYPE)"
  exit 2
fi
# One of the compiler runs is enough: cppcheck parses the sources itself, it reads only the -I / -D of the commands.
if [ "$DEFAULT_MODE" = "1" ] && [ -z "${CXX:-}" ]; then
  CPPCHECK=${CPPCHECK:-1}
else
  CPPCHECK=${CPPCHECK:-0}
fi
section() { printf '\n==== %s ====\n' "$*"; }

section "public headers are ASCII"
# MSVC reads a source file without a BOM in the system code page: on a CJK code page a non-ASCII byte in a header
# that users include gives warning C4819 (or misreads the line). The headers users compile against stay ASCII.
if LC_ALL=C grep -rnP '[^\x00-\x7F]' include src/common; then
  echo "error: non-ASCII bytes in include/ or src/common/ (see above)"; exit 1
fi

section "configure ($BUILD_TYPE${SANITIZE:+, $SANITIZE})"
"${CXX:-c++}" --version | sed -n 1p   # sed reads to the end: no SIGPIPE under pipefail
"${CXX:-c++}" -v -x c++ -E /dev/null -o /dev/null 2>&1 | grep "Selected GCC installation" || true   # clang only
LAUNCHER=()
if [ "${CCACHE:-1}" != "0" ] && command -v ccache >/dev/null; then
  LAUNCHER=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi
SAN_FLAGS=()
if [ "$SANITIZE" = "asan-ubsan" ]; then
  san="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
  SAN_FLAGS=("-DCMAKE_C_FLAGS=$san" "-DCMAKE_CXX_FLAGS=$san")
  # Never fast_unwind_on_malloc=0 (very slow). The caller's options win: the last occurrence of a flag counts.
  export ASAN_OPTIONS="detect_leaks=1${ASAN_OPTIONS:+:$ASAN_OPTIONS}"
  export UBSAN_OPTIONS="print_stacktrace=1${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}"
fi
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON "${LAUNCHER[@]}" \
  "${SAN_FLAGS[@]}"

if [ "$CPPCHECK" = "1" ]; then
  section "cppcheck"
  python3 tools/cppcheck.py -p "$BUILD" -j"$JOBS"
fi

section "build"
[ ${#LAUNCHER[@]} -gt 0 ] && ccache --zero-stats >/dev/null
cmake --build "$BUILD" -j"$JOBS" 2>&1 | tee "$BUILD/build.log"
[ ${#LAUNCHER[@]} -gt 0 ] && ccache --show-stats | sed -n '1,6p'   # hit rate (shared volume: includes concurrent runs)
if grep -E "warning:" "$BUILD/build.log" | grep -v "/_deps/" ; then
  if [ -n "$SANITIZE" ]; then
    # The instrumentation changes g++'s flow analysis: -Warray-bounds / -Wstringop-overflow false positives
    # inside libstdc++ (stl_algobase.h) that the plain builds do not have. Those builds are the warning check.
    echo "note: compiler warnings in a sanitizer build are not an error (see above)"
  else
    echo "error: compiler warnings in SVKT sources (see above)"; exit 1
  fi
fi

section "vendored crypto symbols"
# Monocypher is compiled as C++ in namespace svkt_mc (third_party/monocypher/README.md): neither library may define an
# unmangled crypto_* symbol, which could clash with a Monocypher the application links itself.
for lib in "$BUILD/lib/libsvkt.a" "$BUILD/lib/libsvkt_reader.a"; do
  if [ ! -f "$lib" ]; then echo "error: $lib not found"; exit 1; fi
  if nm -g --defined-only "$lib" | awk 'NF >= 3 {print $3}' | grep -E '^crypto_'; then
    echo "error: $lib defines unmangled crypto_ symbols (see above)"; exit 1
  fi
  n=$(nm -g --defined-only "$lib" | grep -c '7svkt_mc' || true)
  if [ "$n" -eq 0 ]; then echo "error: $lib holds no svkt_mc:: symbols (Monocypher objects missing?)"; exit 1; fi
  echo "$(basename "$lib"): $n svkt_mc:: symbols, no unmangled crypto_"
done

if [ "$TIDY" = "1" ]; then
  section "clang-tidy"
  python3 tools/clang_tidy.py -p "$BUILD" --clang-tidy clang-tidy-18 -j"$JOBS"
fi

section "ctest"
# Parallel: every test server binds 127.0.0.1 port 0 and each process has private registry / temp dirs. The
# wall-clock performance gates (label perf, SVKT_PERF_EXPECT_*) are not enforced here; PERF=1 runs them below,
# serially. Without a DISPLAY the viewer tests use xvfb-run themselves.
env -u DISPLAY ctest --test-dir "$BUILD" --output-on-failure --timeout 600 -j"$CTEST_JOBS" -LE perf ${CTEST_ARGS:-}

section "python client tests"
(cd python && PYTHONDONTWRITEBYTECODE=1 SVKT_PERF_GATES="$PERF" python3 -m unittest discover -s tests -v)

if [ "$DEFAULT_MODE" = "1" ]; then
  section "viewer selftest (Xvfb, software GL)"
  xvfb-run -a -s "-screen 0 1600x900x24" "$BUILD/bin/svkt_viewer" --selftest --zones 2000000
fi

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
