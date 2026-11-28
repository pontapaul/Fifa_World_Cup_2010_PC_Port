# Build environment for the Linux port.
#
# Mirrors the package list of ReXGlue's own linux CI
# (.github/workflows/_build-platform.yaml at the pinned commit), on 24.04 so
# the distro's libstdc++ 13 already has <format> and CMake is >= 3.25.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates wget gnupg git lsb-release software-properties-common \
 && wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh \
 && chmod +x /tmp/llvm.sh \
 && /tmp/llvm.sh 20 \
 && apt-get install -y --no-install-recommends \
      clang-20 lld-20 cmake ninja-build build-essential curl unzip zip autoconf \
      python3 python3-venv pkg-config \
      libgtk-3-dev libx11-xcb-dev libxss-dev libvulkan-dev \
      libwayland-dev libwayland-bin wayland-protocols libxkbcommon-dev libdecor-0-dev \
      libasound2-dev libpulse-dev libpipewire-0.3-dev \
 && update-alternatives --install /usr/bin/clang clang /usr/bin/clang-20 200 \
 && update-alternatives --install /usr/bin/clang++ clang++ /usr/bin/clang++-20 200 \
 && rm -rf /var/lib/apt/lists/* /tmp/llvm.sh

# The build runs as the invoking user (docker run --user), which has no home
# in the image: give git and cmake somewhere writable.
ENV HOME=/tmp/home
RUN mkdir -p /tmp/home && chmod 1777 /tmp/home \
 && git config --system --add safe.directory '*'

WORKDIR /work
