# Project Bifrost: cross-build image for the R36S (dArkOS4Clone = Debian 13 trixie, arm64, glibc 2.41).
# Same Debian release as the handheld, so the C library and GLES dispatch library match; the
# compiler runs natively on the PC (x86-64) and targets aarch64.
FROM debian:trixie
RUN dpkg --add-architecture arm64 && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        gcc-aarch64-linux-gnu g++-aarch64-linux-gnu libc6-dev-arm64-cross \
        libgles-dev:arm64 libegl-dev:arm64 libstdc++6:arm64 \
        make ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
