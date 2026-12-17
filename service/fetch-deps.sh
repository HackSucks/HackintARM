#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# service/fetch-deps.sh - the service's build inputs.
#
# Three things are not in the repo and are not vendored: the Linux tree (GPL,
# large), musl, and the target's uapi headers (installed by the service
# Makefile).  This fetches the first two and builds an aarch64 musl sysroot
# using the host's `aarch64-linux-gnu-` cross prefix.  The kernel is built by
# `make -C service kernel`, from tinyconfig plus machines/<target>/kernel.fragment.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build/service"
LINUX_VER=${LINUX_VER:-6.18.67}
MUSL_VER=${MUSL_VER:-1.2.5}
CROSS=${CROSS:-aarch64-linux-gnu-}

mkdir -p "$BUILD"
cd "$BUILD"

# Downloads are the one network step, and the release hosts are not equally
# reachable from every runner (musl.libc.org timed out from a GitHub runner, so
# use the project's cgit snapshot as a fallback).  Try each URL with retries;
# LINUX_URL / MUSL_URL override the first one.
fetch() {
	local out="$1" url
	shift
	for url in "$@"; do
		echo "fetching $url"
		if curl -fsSL --retry 5 --retry-delay 2 --retry-all-errors \
		    --connect-timeout 20 --max-time 900 -o "$out.part" "$url"; then
			mv "$out.part" "$out"
			return 0
		fi
		echo "  failed: $url" >&2
	done
	rm -f "$out.part"
	return 1
}

# ---- Linux (6.18 LTS) ------------------------------------------------------
if [ ! -d "linux-$LINUX_VER" ]; then
	fetch "linux-$LINUX_VER.tar.xz" \
	    "${LINUX_URL:-https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$LINUX_VER.tar.xz}"
	tar xf "linux-$LINUX_VER.tar.xz"
fi

# ---- musl, as an aarch64 sysroot ------------------------------------------
PREFIX="$BUILD/musl-aarch64"
if [ ! -f "$PREFIX/lib/libc.a" ]; then
	echo "building musl $MUSL_VER for aarch64 ($PREFIX)"
	if [ ! -d "musl-$MUSL_VER" ]; then
		fetch "musl-$MUSL_VER.tar.gz" \
		    "${MUSL_URL:-https://git.musl-libc.org/cgit/musl/snapshot/musl-$MUSL_VER.tar.gz}" \
		    "https://musl.libc.org/releases/musl-$MUSL_VER.tar.gz"
		tar xf "musl-$MUSL_VER.tar.gz"
	fi
	rm -rf musl-build && mkdir musl-build && cd musl-build
	../musl-$MUSL_VER/configure --target=aarch64-linux-musl \
	    --prefix="$PREFIX" CROSS_COMPILE="$CROSS" CC="${CROSS}gcc"
	make -j"$(nproc)"
	make install
	cd "$BUILD"
fi

echo "deps ready: linux-$LINUX_VER, musl-aarch64"
