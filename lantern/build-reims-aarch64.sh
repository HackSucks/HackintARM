#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# lantern/build-reims-aarch64.sh - cross-build Lantern's reims-vgpu fork for
# the co-located service (aarch64, musl).
#
# Lantern vendors reims-vgpu as a *fork* (third_party/reims-vgpu) so the service
# can diverge from upstream where the target requires it.  Two divergences
# matter for this build, both already in the tree:
#
#   * `sdl-no-link`: the window crate builds SDL3 on Linux, but the co-located
#     service scans out through KMS and never opens a window, so SDL3 is left
#     unbuilt and unlinked.
#   * base ARMv8.0 atomics: the raw guest-pointer helpers used LSE/LSE2/LRCPC
#     instructions (ldsetal/ldapr/ldar/stlr).  LSE2 is not a floor on the
#     real targets (Cortex-A76/A55 lack it), so they are barriered ldr/str
#     with base LL/SC for the aligned atomics.
#
# The output is a static library the service's /init links against; libvulkan
# itself is dlopen'd at run time (ash's `loaded`), provided on the QEMU shelf by
# lavapipe (service/fetch-lavapipe.sh).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${SYSROOT:-$ROOT/build/service/musl-aarch64}"
SRC="${SRC:-$ROOT/third_party/reims-vgpu}"
OUT="${OUT:-$ROOT/build/service/reims-aarch64}"
TARGET=aarch64-unknown-linux-musl
HDR="${HDR:-$ROOT/third_party/reims-vgpu/crates/reims-vgpu-c/include/reims_vgpu.h}"

die() { echo "build-reims: $*" >&2; exit 1; }
for cmd in cargo rustc patch; do
	command -v "$cmd" >/dev/null 2>&1 || die "missing '$cmd'"
done
[ -f "$SYSROOT/lib/libc.a" ] && [ -f "$SYSROOT/include/stdio.h" ] || \
	die "no musl sysroot at $SYSROOT (run service/fetch-deps.sh)"

TARGET_LIBDIR=$(rustc --print target-libdir --target "$TARGET" 2>/dev/null || true)
if [ ! -d "$TARGET_LIBDIR" ] || \
   [ -z "$(find "$TARGET_LIBDIR" -maxdepth 1 -name 'libstd-*' -print -quit 2>/dev/null)" ]; then
	if command -v rustup >/dev/null 2>&1; then
		echo "installing Rust target $TARGET"
		rustup target add "$TARGET" || die "could not add Rust target $TARGET"
	else
		die "Rust target $TARGET is not installed; run: rustup target add $TARGET"
	fi
fi
# The C linker is clang with the musl sysroot; lay the archive's debug info out
# compactly (the .a is only an intermediate).
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=clang
export CARGO_PROFILE_RELEASE_DEBUG=false
# No unwinder: the service links with musl, which has no libgcc_eh (and the
# glibc one needs _dl_find_object).  A Rust panic aborts, which is what a
# firmware-class service wants anyway.
export CARGO_PROFILE_RELEASE_PANIC=abort
export RUSTFLAGS="-C link-arg=--target=$TARGET -C link-arg=--sysroot=$SYSROOT -C link-arg=-static"

# ---- fetched-source patches ------------------------------------------------
# metal2vulkan is a git dependency, not vendored like the reims-vgpu fork, so
# its one Lantern divergence is applied to the checkout Cargo makes, as the
# service Makefile patches its fetched kernel tree.  The patch makes the AIR
# translator's per-attempt wall-clock deadline (a fixed 20 s) follow
# METAL2VULKAN_STANDARD_DEADLINE_SECS: under emulation, with a share of a core,
# 20 s is not enough for a WindowServer shader, and the process ends when the
# deadline passes.  Idempotent -- a checkout already carrying the patch is left
# alone -- and the fetch recreates a missing checkout to patch it again.
M2V_PATCHES=("$ROOT/service/patches/0002-metal2vulkan-air-attempt-deadline.patch")
CARGO_HOME_DIR="${CARGO_HOME:-$HOME/.cargo}"
for p in "${M2V_PATCHES[@]}"; do
	[ -f "$p" ] || die "missing patch $p"
done
have_m2v=0
for chk in "$CARGO_HOME_DIR"/git/checkouts/metal2vulkan-*/*; do
	[ -d "$chk/crates/metal2vulkan-air" ] && have_m2v=1
done
if [ "$have_m2v" = 0 ]; then
	(cd "$SRC" && cargo fetch --locked --target "$TARGET" >/dev/null) || \
		die "cargo fetch failed (network access is needed on the first build)"
fi
applied=0
for chk in "$CARGO_HOME_DIR"/git/checkouts/metal2vulkan-*/*; do
	[ -d "$chk/crates/metal2vulkan-air" ] || continue
	for p in "${M2V_PATCHES[@]}"; do
		if patch -d "$chk" -p1 -R --dry-run -f <"$p" >/dev/null 2>&1; then
			:
		elif patch -d "$chk" -p1 --dry-run -f <"$p" >/dev/null 2>&1; then
			echo "reims: applying $(basename "$p") to $chk"
			patch -d "$chk" -p1 -f <"$p" || exit 1
			applied=1
		else
			echo "reims: $(basename "$p") does not apply to $chk" >&2
			exit 1
		fi
	done
done
# Cargo fingerprints a git dependency by its pinned revision and never stats
# the checkout's files, so a patch applied here is invisible to it and the
# crates would stay "Fresh".  Drop their fingerprints and artifacts so the
# patched chain recompiles (the removal above only happens once per patch).
if [ "$applied" = 1 ]; then
	echo "reims: the metal2vulkan patch is new; forcing its crates to rebuild"
	rm -rf "$SRC/target/$TARGET/release/.fingerprint"/metal2vulkan-*
	rm -f "$SRC/target/$TARGET/release/deps"/*metal2vulkan*
fi

echo "building reims-vgpu (Lantern fork) for $TARGET"
LOCKED=()
[ -f "$SRC/Cargo.lock" ] && LOCKED=(--locked)
(cd "$SRC" && cargo build "${LOCKED[@]}" -p reims-vgpu-c --no-default-features \
    --features "vulkan sdl-no-link" --release --target "$TARGET")

mkdir -p "$OUT/lib" "$OUT/include"
cp "$SRC/target/$TARGET/release/libreims_vgpu_c.a" "$OUT/lib/"
if [ -s "$HDR" ]; then
	cp "$HDR" "$OUT/include/"
else
	echo "warning: $HDR missing; the C API header was not staged" >&2
fi
echo "staged $OUT/lib/libreims_vgpu_c.a$([ -s "$HDR" ] && echo " and reims_vgpu.h")"
ls -l "$OUT/lib/libreims_vgpu_c.a"