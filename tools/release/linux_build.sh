#!/usr/bin/env bash
# Builds the Linux release binaries svkt_viewer and svkt and packages them (package.py: the .tar.gz for the
# GitHub release and the svkt-viewer wheel for PyPI). Runs inside the manylinux_2_28 container (AlmaLinux 8,
# glibc 2.28, gcc-toolset), as the release workflow does (.github/workflows/binaries.yml); from a checkout:
#
#   docker run --rm -v "$PWD:/src" -w /src quay.io/pypa/manylinux_2_28_x86_64 tools/release/linux_build.sh
#
# Output in dist/ (DIST); the build tree is BUILD (default /tmp/svkt-release, inside the container).
# The binaries need only glibc and libstdc++.so.6 at the levels of glibc 2.28 / GCC 8 (gcc-toolset links the
# newer parts of libstdc++ statically). GLFW loads libX11 and libGL at run time (dlopen), so they are not
# linked: the binaries run on any x86_64 distribution with glibc 2.28 or later, the viewer with an X11 or
# XWayland display. Both checks below (NEEDED libraries, auditwheel) fail the build otherwise.
set -euo pipefail
cd "$(dirname "$0")/../.."
BUILD=${BUILD:-/tmp/svkt-release}
DIST=${DIST:-dist}
PYTHON=${PYTHON:-/opt/python/cp312-cp312/bin/python}
PLATFORM=manylinux_2_28_x86_64

# GLFW's X11 backend needs the X11 headers at build time only.
dnf install -y -q libX11-devel libXext-devel libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel

cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
  -DSVKT_BUILD_TESTS=OFF -DSVKT_BUILD_EXAMPLES=OFF -DSVKT_BUILD_BENCH=OFF
cmake --build "$BUILD" -j"$(nproc)" --target svkt_viewer svkt_cli
strip "$BUILD/bin/svkt_viewer" "$BUILD/bin/svkt"

allowed=" libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libstdc++.so.6 libgcc_s.so.1 ld-linux-x86-64.so.2 "
for f in svkt_viewer svkt; do
  needed=$(readelf -d "$BUILD/bin/$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')
  echo "$f needs: $needed"
  for lib in $needed; do
    case "$allowed" in
      *" $lib "*) ;;
      *) echo "error: $f links $lib, which is not part of every Linux system" >&2; exit 1 ;;
    esac
  done
done

"$PYTHON" tools/release/package.py --bin "$BUILD/bin" --platform "$PLATFORM" --out "$DIST"

# auditwheel reads the symbol versions the binaries need (glibc, libstdc++, libgcc_s) and reports the most
# compatible manylinux tag they allow: it must be manylinux_2_28 or an older one (0.1.0: manylinux_2_27).
wheel=$(ls "$DIST"/svkt_viewer-*-"$PLATFORM".whl)
report=$(auditwheel show "$wheel" | tr '\n' ' ')
echo "$report"
glibc_minor=$(sed -n 's/.*following platform tag: *"manylinux_2_\([0-9]*\)_x86_64".*/\1/p' <<<"$report")
if [ -z "$glibc_minor" ] || [ "$glibc_minor" -gt 28 ]; then
  echo "error: auditwheel does not confirm $PLATFORM for $wheel" >&2
  exit 1
fi
