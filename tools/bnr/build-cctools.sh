#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# build-cctools.sh - build cctools-port's aarch64 Mach-O linker (ld64) from
# source, together with the small libdispatch/BlocksRuntime closure it needs.
#
# The injected kexts need ld64's -kext and arm64e pointer-auth relocation
# support; ld64.lld is not a reliable replacement.  This script keeps that
# toolchain inside build/cctools so a clean checkout needs no system
# cctools-port or libdispatch packages.
#
# cctools still uses the host's libuuid and libbsd (headers and link
# libraries), plus the host C/C++ runtime.  On Debian/Ubuntu those are
# uuid-dev and libbsd-dev; the script checks for them and fails with a clear
# hint before downloading or building anything.
#
# Environment:
#   CCTOOLS_BUILD      build tree (default build/cctools)
#   CCTOOLS_PREFIX     install prefix (default $CCTOOLS_BUILD)
#   CCTOOLS_REF        cctools-port commit to fetch (default pinned below)
#   LIBDISPATCH_REF    apple-libdispatch commit to fetch (default pinned)
#   CCTOOLS_URL / LIBDISPATCH_URL  override the source tarball URLs
#   JOBS               parallel build jobs (default nproc)
#
# Re-running is incremental and resumable: downloaded tarballs keep a .part
# file, extraction is atomic, libdispatch's CMake build and cctools' make
# build keep their object files, and the final marker is written only after
# the linker is installed and executable.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

CCTOOLS_REF="${CCTOOLS_REF:-7c795a0577400813459beed403ac1399197cd9a5}"
LIBDISPATCH_REF="${LIBDISPATCH_REF:-75d416fbffb9ef05e94559d193917ffb007c6f0d}"
CCTOOLS_URL="${CCTOOLS_URL:-https://github.com/tpoechtrager/cctools-port/archive/$CCTOOLS_REF.tar.gz}"
LIBDISPATCH_URL="${LIBDISPATCH_URL:-https://github.com/tpoechtrager/apple-libdispatch/archive/$LIBDISPATCH_REF.tar.gz}"

BUILD="${CCTOOLS_BUILD:-$ROOT/build/cctools}"
PREFIX="${CCTOOLS_PREFIX:-$BUILD}"
SRC="$BUILD/src"
CACHE="$BUILD/cache"
CCTOOLS_SRC="$SRC/cctools-port"
LIBDISPATCH_SRC="$SRC/apple-libdispatch"
LIBDISPATCH_BUILD="$BUILD/build-libdispatch"
DEPS_PREFIX="$BUILD/deps"
LD="$PREFIX/bin/aarch64-apple-darwin-ld"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
CC_BIN="${CCTOOLS_CC:-clang}"
CXX_BIN="${CCTOOLS_CXX:-clang++}"

log() { printf '==> %s\n' "$*"; }
die() { printf 'build-cctools: %s\n' "$*" >&2; exit 1; }
need() {
	local cmd=$1 hint=${2:-}
	command -v "$cmd" >/dev/null 2>&1 || \
		die "missing '$cmd'${hint:+ ($hint)}"
}

mkdir -p "$BUILD" "$SRC" "$CACHE" "$(dirname "$PREFIX")"

cleanup() {
	rm -rf -- "$CCTOOLS_SRC.extract" "$LIBDISPATCH_SRC.extract" \
		"$BUILD/.depcheck.c" "$BUILD/.depcheck" 2>/dev/null || true
}
trap cleanup EXIT

# A completed install is keyed by both source revisions.  Also make sure the
# cached linker actually starts (a missing runtime library is not a cache hit).
if [ -x "$LD" ] && \
   [ "$(cat "$BUILD/.cctools-ref" 2>/dev/null || true)" = "$CCTOOLS_REF" ] && \
   [ "$(cat "$BUILD/.libdispatch-ref" 2>/dev/null || true)" = "$LIBDISPATCH_REF" ] && \
   "$LD" -v >/dev/null 2>&1; then
	echo "cctools ready (cached): $LD"
	exit 0
fi

# If either revision changed, drop the old tree so configure/make cannot mix
# objects from two source versions.
if { [ -f "$BUILD/.cctools-ref" ] && [ "$(cat "$BUILD/.cctools-ref")" != "$CCTOOLS_REF" ]; } || \
   { [ -f "$BUILD/.libdispatch-ref" ] && [ "$(cat "$BUILD/.libdispatch-ref")" != "$LIBDISPATCH_REF" ]; }; then
	rm -rf -- "$CCTOOLS_SRC" "$LIBDISPATCH_SRC" "$LIBDISPATCH_BUILD" \
		"$DEPS_PREFIX" "$BUILD/.cctools-ref" "$BUILD/.libdispatch-ref"
fi

need curl "needed to fetch the cctools-port and libdispatch sources"
need tar "needed to unpack the source tarballs"
need "$CC_BIN" "install clang (cctools-port requires clang)"
need "$CXX_BIN" "install clang (cctools-port requires clang++)"
need make "install GNU make"
need cmake "needed to build the bundled libdispatch; install cmake"

check_link() { # check_link NAME LIBS SOURCE HINT
	local name=$1 libs=$2 source=$3 hint=$4
	local src="$BUILD/.depcheck.c" out="$BUILD/.depcheck"
	printf '%s\n' "$source" > "$src"
	if ! "$CC_BIN" -x c "$src" -o "$out" $libs >/dev/null 2>&1; then
		rm -f -- "$src" "$out"
		die "missing $name development files ($hint)"
	fi
	rm -f -- "$src" "$out"
}

check_link libuuid -luuid \
'#include <uuid/uuid.h>
int main(void) { unsigned char b[16]; uuid_generate_random(b); return 0; }' \
	"install uuid-dev on Debian/Ubuntu, uuid-devel on Fedora, util-linux-libs on Arch"
check_link libbsd -lbsd \
'#include <bsd/stdlib.h>
#include <stdlib.h>
int main(void) { void *p = reallocf(NULL, 1); free(p); return 0; }' \
	"install libbsd-dev on Debian/Ubuntu, libbsd-devel on Fedora, libbsd on Arch"

fetch() { # fetch DEST URL
	local dest=$1 url=$2 part="$1.part" attempt
	[ -s "$dest" ] && return 0
	log "fetch $url"
	for attempt in 1 2 3; do
		if [ -s "$part" ]; then
			if curl -fL --retry 5 --retry-delay 2 --retry-all-errors \
			    --connect-timeout 20 --max-time 900 -C - -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		else
			if curl -fL --retry 5 --retry-delay 2 --retry-all-errors \
			    --connect-timeout 20 --max-time 900 -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		fi
		# A server that does not honour Range can reject -C -; retry fresh.
		rm -f -- "$part"
	done
	die "could not download $url"
}

extract() { # extract TARBALL DEST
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

# ---- libdispatch + BlocksRuntime (cctools configure requires both) ----------
fetch "$CACHE/apple-libdispatch-$LIBDISPATCH_REF.tar.gz" "$LIBDISPATCH_URL"
extract "$CACHE/apple-libdispatch-$LIBDISPATCH_REF.tar.gz" "$LIBDISPATCH_SRC"

if [ ! -f "$DEPS_PREFIX/.installed" ]; then
	log "configuring libdispatch ($LIBDISPATCH_REF)"
	cmake -S "$LIBDISPATCH_SRC" -B "$LIBDISPATCH_BUILD" \
		-DCMAKE_C_COMPILER="$CC_BIN" \
		-DCMAKE_CXX_COMPILER="$CXX_BIN" \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
		-DBUILD_TESTING=OFF
	log "building libdispatch"
	cmake --build "$LIBDISPATCH_BUILD" --parallel "$JOBS"
	cmake --install "$LIBDISPATCH_BUILD"
	touch "$DEPS_PREFIX/.installed"
	printf '%s\n' "$LIBDISPATCH_REF" > "$BUILD/.libdispatch-ref"
fi

for f in "$DEPS_PREFIX/include/dispatch/dispatch.h" \
         "$DEPS_PREFIX/include/Block.h"; do
	[ -f "$f" ] || die "libdispatch install is incomplete: missing $f"
done
if ! find "$DEPS_PREFIX/lib" -maxdepth 1 \( -name 'libdispatch.*' -o -name 'libBlocksRuntime.*' \) -print -quit | grep -q .; then
	die "libdispatch install is incomplete: libraries missing under $DEPS_PREFIX/lib"
fi

# ---- cctools-port / ld64 ----------------------------------------------------
fetch "$CACHE/cctools-port-$CCTOOLS_REF.tar.gz" "$CCTOOLS_URL"
extract "$CACHE/cctools-port-$CCTOOLS_REF.tar.gz" "$CCTOOLS_SRC"

(
	cd "$CCTOOLS_SRC/cctools"
	need_configure=no
	if [ ! -f config.status ] || [ ! -f Makefile ]; then
		need_configure=yes
	elif ! grep -q -- '-DHAVE_UUID_UUID_H=1' Makefile || \
	     ! grep -q -- '-DHAVE_REALLOCF=1' Makefile; then
		# A partial/old configure run may have missed libuuid or libbsd.
		log "reconfiguring cctools-port (libuuid/libbsd detection changed)"
		need_configure=yes
	fi
	if [ "$need_configure" = yes ]; then
		log "configuring cctools-port ($CCTOOLS_REF) for aarch64-apple-darwin"
		CC="$CC_BIN" CXX="$CXX_BIN" ./configure \
			--prefix="$PREFIX" \
			--target=aarch64-apple-darwin \
			--disable-lto-support \
			--disable-tapi-support \
			--disable-xar-support \
			--with-libdispatch="$DEPS_PREFIX" \
			--with-libblocksruntime="$DEPS_PREFIX"
	fi
	grep -q -- '-DHAVE_UUID_UUID_H=1' Makefile || \
		die "cctools configure did not find libuuid (install uuid-dev and re-run)"
	grep -q -- '-DHAVE_REALLOCF=1' Makefile || \
		die "cctools configure did not find libbsd (install libbsd-dev and re-run)"
	log "building cctools-port ld64"
	make -j"$JOBS"
	make install
)

[ -x "$LD" ] || die "cctools build finished but $LD is missing"
"$LD" -v >/dev/null 2>&1 || \
	die "built $LD but it cannot run; check the runtime libuuid/libbsd/libstdc++ libraries"
printf '%s\n' "$CCTOOLS_REF" > "$BUILD/.cctools-ref"
echo "cctools ready: $LD"
