# SPDX-License-Identifier: MIT
# The Linux that builds this repository where the host is not one (`uv run build.py`, on
# Windows or macOS, or anywhere with --docker). build.py makes the image from this file once
# and names it by this file's hash, so a change here is a new image.
#
# Nothing of the repository is in the image: the checkout is mounted at /src, copied into the
# volume at /work (a Linux filesystem: file modes, letter case, symbolic links, speed) and built
# there; what was built is copied back.
FROM debian:bookworm-slim

# Buildroot's mandatory host tools (its manual, "System requirements"), what the kernel's and
# U-Boot's builds add (OpenSSL, libelf, GnuTLS and uuid headers, kmod, swig and Python headers;
# bison and flex come from Buildroot itself), clang and lld for the MT7996 firmware, the host
# programs' libraries, and what the tests use when it is there.
#
# The firmware needs clang 17 or newer (firmware/build.py), and Debian 12's own `clang` is 14:
# it is the release's clang 19 that is installed, and its directory comes first on PATH so
# that it is `clang`, `ld.lld` and `llvm-objcopy`. Python is the release's 3.11.2 and NumPy its
# 1.24, which the build scripts and the tests are held to.
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        bash bc binutils build-essential bzip2 ca-certificates cpio curl diffutils file findutils \
        g++ gcc git gzip make patch perl rsync sed tar unzip wget xxd xz-utils zstd \
        libelf-dev libgnutls28-dev libncurses-dev libssl-dev uuid-dev kmod swig \
        python3 python3-dev python3-setuptools \
        clang-19 lld-19 llvm-19 \
        pkg-config libfftw3-dev libsoapysdr-dev zlib1g-dev \
        python3-numpy python3-scipy python3-serial \
        busybox-static iproute2 openssh-client squashfs-tools \
    && rm -rf /var/lib/apt/lists/*

# Buildroot does not build as root without being told to; nothing here needs root. On Linux
# build.py runs the container as the calling user instead, so that what comes back is theirs.
RUN useradd --create-home --uid 1000 build && mkdir -m 1777 /work
USER build
ENV PATH=/usr/lib/llvm-19/bin:$PATH
ENV LANG=C.UTF-8 PYTHONDONTWRITEBYTECODE=1
WORKDIR /work
