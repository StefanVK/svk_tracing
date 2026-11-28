# Linux build + test environment for SVKT.
#   docker build -t svkt-linux -f docker/Dockerfile .
#   docker run --rm -v svkt-ccache:/ccache svkt-linux   # configure, build, run ctest + python tests (g++ 13)
#                                                   # (the volume keeps the compiler cache between runs)
#   docker run --rm -e CC=gcc-14 -e CXX=g++-14 svkt-linux            # the same with g++ 14
#   docker run --rm -e CC=clang-18 -e CXX=clang++-18 svkt-linux      # the same with clang 18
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

WORKDIR /src
COPY . /src

# Software GL (llvmpipe) for headless viewer smoke tests under Xvfb.
ENV LIBGL_ALWAYS_SOFTWARE=1

CMD ["bash", "-lc", "docker/ci.sh"]
