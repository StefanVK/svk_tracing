# Linux build + test environment for SVKT.
#   docker build -t svkt-linux -f docker/Dockerfile .
#   docker run --rm -v svkt-ccache:/ccache svkt-linux   # configure, cppcheck, build, ctest + python tests (g++ 13)
#                                                   # (the volume keeps the compiler cache between runs)
#   docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux            # the same with g++ 14
#   docker run --rm -e CC=gcc-15 -e CXX=g++-15 svkt-linux            # the same with g++ 15
#   docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux      # the same with clang 18, plus clang-tidy
#   docker run --rm -e BUILD_TYPE=Debug svkt-linux                   # Debug build (same warning check)
#   docker run --rm -e SANITIZE=asan-ubsan svkt-linux                # ASan + UBSan (RelWithDebInfo, serial ctest)
#   docker run --rm -it svkt-linux bash             # interactive
# Add -v svkt-ccache:/ccache to every run; the other options of docker/ci.sh are listed at its top.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential g++ g++-14 clang-18 cmake ninja-build git ca-certificates pkg-config \
        libgl-dev libgl1-mesa-dev libglu1-mesa-dev libxrandr-dev libxinerama-dev \
        libxcursor-dev libxi-dev \
        xvfb xauth libgl1-mesa-dri python3 \
    && rm -rf /var/lib/apt/lists/*

# Compiler cache. A separate layer so the toolchain layer above stays cached. Every `docker run` starts from a
# fresh container, so keep the cache in a named volume (stays inside the Docker VM; no Windows-drive bridge):
#   docker run --rm -v svkt-ccache:/ccache svkt-linux
# Without the volume ccache still works, it just starts cold every run. Concurrent runs may share the volume.
RUN apt-get update && apt-get install -y --no-install-recommends ccache && rm -rf /var/lib/apt/lists/*
ENV CCACHE_DIR=/ccache CCACHE_MAXSIZE=5G

# clang-tidy 18 (the distribution's, the version the GitHub CI job uses): docker/ci.sh runs it in the clang 18
# Release run (TIDY there). Before the PPA below, so it cannot come from there.
RUN apt-get update && apt-get install -y --no-install-recommends clang-tidy-18 && rm -rf /var/lib/apt/lists/*

# g++ 15: not in Ubuntu 24.04, taken from the toolchain test PPA. A layer after the stock toolchain, and only this
# one package is installed from the PPA, so g++ 13 / 14 and clang 18 stay the distribution's builds. Two things
# change for them all the same: g++-15 needs a newer shared libstdc++.so.6 / libgcc_s.so.1 than Ubuntu 24.04 has
# (apt takes the PPA's newest, a GCC 16 snapshot), so every binary built in the image runs with that one; and clang
# builds against the newest libstdc++ headers installed, now 15.
RUN apt-get update && apt-get install -y --no-install-recommends software-properties-common gpg-agent \
    && add-apt-repository -y ppa:ubuntu-toolchain-r/test \
    && apt-get update && apt-get install -y --no-install-recommends g++-15 \
    && rm -rf /var/lib/apt/lists/*

# cppcheck, the version docker/ci.sh's cppcheck step is kept clean with, built from source (Ubuntu 24.04 has 2.13).
# Only the script is copied first, so the layer is rebuilt (~2 min) only when the pinned version changes.
COPY docker/build_cppcheck.sh /tmp/build_cppcheck.sh
RUN bash /tmp/build_cppcheck.sh /usr/local && rm /tmp/build_cppcheck.sh

WORKDIR /src
COPY . /src

# Software GL (llvmpipe) for headless viewer smoke tests under Xvfb.
ENV LIBGL_ALWAYS_SOFTWARE=1

CMD ["bash", "-lc", "docker/ci.sh"]
