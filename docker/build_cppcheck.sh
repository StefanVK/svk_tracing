#!/usr/bin/env bash
# Builds the cppcheck version that tools/cppcheck.py is kept clean with, from its release tag, into PREFIX
# (default /usr/local). Used by docker/Dockerfile and the cppcheck job of .github/workflows/ci.yml (which caches
# PREFIX keyed on this file's hash: changing the version here rebuilds it there).
#   docker/build_cppcheck.sh [PREFIX]
# Needs cmake, ninja, a C++ compiler and python3 (download + checksum; no curl in the Docker image). About 2 min
# on 12 cores, 5-6 min on a 2-core runner.
# Why built and not the distribution's: Ubuntu 24.04 ships 2.13 (2023), whose false positives on this tree are
# mostly gone in later versions; a pinned version also keeps CI and the Docker run reporting the same findings.
set -euo pipefail
VERSION=2.22.0
SHA256=d74945deb2d50393430e07596b766f8a779512c7f60dac2a30ea64e059ece57b   # GitHub's tag archive
PREFIX=${1:-/usr/local}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
python3 - "$VERSION" "$SHA256" "$work/src.tar.gz" <<'EOF'
import hashlib, sys, urllib.request
version, sha256, out = sys.argv[1:4]
url = "https://github.com/danmar/cppcheck/archive/refs/tags/%s.tar.gz" % version
data = urllib.request.urlopen(url, timeout=120).read()
got = hashlib.sha256(data).hexdigest()
if got != sha256:
    sys.exit("error: %s has sha256 %s, expected %s" % (url, got, sha256))
open(out, "wb").write(data)
EOF
tar -xzf "$work/src.tar.gz" -C "$work"
# The match compiler (python3) makes the token matching code generated C++ instead of interpreted: faster runs.
cmake -S "$work/cppcheck-$VERSION" -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DUSE_MATCHCOMPILER=ON \
  -DHAVE_RULES=OFF -DBUILD_GUI=OFF -DBUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX="$PREFIX" >"$work/configure.log" ||
  { cat "$work/configure.log"; exit 1; }
cmake --build "$work/build" -j"$(nproc)" >"$work/build.log" || { tail -50 "$work/build.log"; exit 1; }
cmake --install "$work/build" >/dev/null
"$PREFIX/bin/cppcheck" --version
