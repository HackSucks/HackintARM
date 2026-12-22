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
#
# Downloads resume from a .part file and source extraction is atomic, so an
# interrupted run can simply be repeated.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build/service"
LINUX_VER=${LINUX_VER:-6.18.67}
MUSL_VER=${MUSL_VER:-1.2.5}
CROSS=${CROSS:-aarch64-linux-gnu-}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}

die() { echo "fetch-deps: $*" >&2; exit 1; }
for cmd in curl tar xz make bc patch rsync "${CROSS}gcc" "${CROSS}strip"; do
	command -v "$cmd" >/dev/null 2>&1 || die "missing '$cmd'"
done

mkdir -p "$BUILD"
cd "$BUILD"

cleanup() {
	rm -rf -- "$BUILD/linux-$LINUX_VER.extract" "$BUILD/musl-$MUSL_VER.extract" 2>/dev/null || true
}
trap cleanup EXIT

# Downloads are the one network step, and the release hosts are not equally
# reachable from every runner (musl.libc.org timed out from a GitHub runner, so
# use the project's cgit snapshot as a fallback).  Try each URL with retries;
# LINUX_URL / MUSL_URL override the first one.
fetch() {
	local out="$1" url attempt
	shift
	[ -s "$out" ] && return 0
	local part="$out.part"
	for url in "$@"; do
		echo "fetching $url"
		for attempt in 1 2 3; do
			if [ -s "$part" ]; then
				if curl -fsSL --retry 5 --retry-delay 2 --retry-all-errors \
				    --connect-timeout 20 --max-time 900 -C - -o "$part" "$url"; then
					mv "$part" "$out"
					return 0
				fi
			else
				if curl -fsSL --retry 5 --retry-delay 2 --retry-all-errors \
				    --connect-timeout 20 --max-time 900 -o "$part" "$url"; then
					mv "$part" "$out"
					return 0
				fi
			fi
			# The server may reject a resumed Range request; retry from zero.
			rm -f -- "$part"
		done
		echo "  failed: $url" >&2
	done
	die "could not download $out"
}

extract_tar() { # extract_tar TARBALL DEST
	local tarball=$1 dest=$2 tmp="$2.extract"
	[ -d "$dest" ] && return 0
	rm -rf -- "$tmp"
	mkdir -p "$tmp"
	if ! tar -xf "$tarball" -C "$tmp" --strip-components=1; then
		rm -rf -- "$tmp"
		die "could not extract $tarball"
	fi
	rm -rf -- "$dest"
	mv "$tmp" "$dest"
}

# ---- Linux (6.18 LTS) ------------------------------------------------------
LINUX_DIR="linux-$LINUX_VER"
if [ ! -f "$LINUX_DIR/.complete" ]; then
	if [ -d "$LINUX_DIR" ] && [ -f "$LINUX_DIR/Makefile" ] && \
	   [ -f "$LINUX_DIR/arch/arm64/Kconfig" ]; then
		# Accept a complete tree created by an older version of this script.
		touch "$LINUX_DIR/.complete"
	else
		rm -rf -- "$LINUX_DIR"
		fetch "$LINUX_DIR.tar.xz" \
		    "${LINUX_URL:-https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$LINUX_VER.tar.xz}"
		extract_tar "$LINUX_DIR.tar.xz" "$LINUX_DIR"
		touch "$LINUX_DIR/.complete"
	fi
fi

# ---- musl, as an aarch64 sysroot ------------------------------------------
PREFIX="$BUILD/musl-aarch64"
MUSL_DIR="musl-$MUSL_VER"
if [ ! -f "$PREFIX/.installed" ]; then
	if [ -f "$PREFIX/lib/libc.a" ] && [ -f "$PREFIX/include/stdio.h" ] && \
	   [ -f "$PREFIX/lib/libc.so" ]; then
		touch "$PREFIX/.installed"
	else
		if [ ! -f "$MUSL_DIR/configure" ]; then
			rm -rf -- "$MUSL_DIR"
			fetch "$MUSL_DIR.tar.gz" \
			    "${MUSL_URL:-https://git.musl-libc.org/cgit/musl/snapshot/musl-$MUSL_VER.tar.gz}" \
			    "https://musl.libc.org/releases/musl-$MUSL_VER.tar.gz"
			extract_tar "$MUSL_DIR.tar.gz" "$MUSL_DIR"
		fi
		echo "building musl $MUSL_VER for aarch64 ($PREFIX)"
		mkdir -p musl-build
		if [ ! -f musl-build/Makefile ]; then
			(cd musl-build && "../$MUSL_DIR/configure" --target=aarch64-linux-musl \
			    --prefix="$PREFIX" CROSS_COMPILE="$CROSS" CC="${CROSS}gcc")
		fi
		make -C musl-build -j"$JOBS"
		make -C musl-build install
		touch "$PREFIX/.installed"
	fi
fi

[ -f "$PREFIX/lib/libc.a" ] && [ -f "$PREFIX/include/stdio.h" ] || \
	die "musl sysroot at $PREFIX is incomplete"
echo "deps ready: linux-$LINUX_VER, musl-aarch64"
