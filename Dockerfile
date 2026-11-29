# kern36 build environment: everything needed to build kern36, run it in QEMU, do the labs
# and debug the kernel. See docs/BUILDING.md.
#
#   docker build -t kern36-dev .                     (once, about 5 minutes, ~1.5 GB)
#   labs/tools/k36-shell                             (a shell in the container, tree mounted)
#
# Ubuntu 24.04 is the reference system: the same packages work natively on Ubuntu 24.04
# and in WSL2 (docs/BUILDING.md). labs/tools/k36-shell builds and runs the image as
# linux/amd64 everywhere, including on Apple Silicon Macs (Docker Desktop runs it under
# Rosetta 2 / QEMU emulation): slower there, but exactly the same tools as everywhere.
#
# This image also builds natively for linux/arm64 (e.g. `docker buildx build
# --platform linux/arm64 -t kern36-dev-arm64 .`, or an arm64 host's default `docker build`):
# TARGETARCH picks the x86_64 cross toolchain (gcc-x86-64-linux-gnu, binutils-x86-64-linux-gnu)
# instead of the native one, so the Makefiles' CROSS autodetection (see the top-level
# Makefile) picks it up and only QEMU itself still emulates the x86-64 CPU.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
ARG TARGETARCH
RUN apt-get update \
    && if [ "$TARGETARCH" = "arm64" ]; then CCPKGS="gcc-x86-64-linux-gnu binutils-x86-64-linux-gnu"; \
       else CCPKGS="gcc binutils"; fi \
    && apt-get install -y --no-install-recommends \
        build-essential make $CCPKGS clang lld llvm \
        python3 qemu-system-x86 ovmf mtools gdisk dosfstools \
        musl-tools gdb socat git pandoc less vim-tiny nano file xxd ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# A non-root user with the same uid as most single-user Linux/macOS accounts; k36-shell
# passes the caller's uid/gid anyway so that files in the mounted tree stay yours.
RUN useradd -m -u 1001 -s /bin/bash student || true
WORKDIR /kern36
CMD ["/bin/bash"]
