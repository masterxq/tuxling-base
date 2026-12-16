# SPDX-License-Identifier: GPL-3.0-or-later
# Build environment of build.sh: the Debian suite of the phone (common/suite.conf) with the compilers and libraries
# the helper programs of the devices need. Used for linux/arm64 (natively or through qemu-user).
ARG SUITE
FROM debian:${SUITE}
RUN apt-get update -qq \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
	gcc libc6-dev linux-libc-dev dpkg-dev binutils pkgconf \
	clang lld llvm \
	libpam0g-dev libsystemd-dev libfprint-2-dev libglib2.0-dev \
 && rm -rf /var/lib/apt/lists/*
