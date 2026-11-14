# Linux build + test environment for SVKT.
#   docker build -t svkt-linux -f docker/Dockerfile .
#   docker run --rm svkt-linux                      # configure, build, run ctest + python tests
#   docker run --rm -it svkt-linux bash             # interactive
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential g++ clang cmake ninja-build git ca-certificates pkg-config \
        libgl-dev libgl1-mesa-dev libglu1-mesa-dev libxrandr-dev libxinerama-dev \
        libxcursor-dev libxi-dev libxkbcommon-dev libwayland-dev wayland-protocols \
        xvfb xauth mesa-utils libgl1-mesa-dri python3 python3-pip \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . /src

# Software GL (llvmpipe) for headless viewer smoke tests under Xvfb.
ENV LIBGL_ALWAYS_SOFTWARE=1

CMD ["bash", "-lc", "docker/ci.sh"]
