#!/usr/bin/env bash
# Linux CI script: configure, build, run C++ tests, Python tests, viewer smoke test.
set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD:-build/linux-ci}
cmake -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" -j"$(nproc)"
ctest --test-dir "$BUILD" --output-on-failure -j"$(nproc)"

if [ -d python/tests ]; then
  (cd python && python3 -m unittest discover -s tests -v)
fi

if [ -x "$BUILD/bin/svkt_viewer" ]; then
  xvfb-run -a -s "-screen 0 1600x900x24" "$BUILD/bin/svkt_viewer" --selftest
fi
echo "CI OK"
