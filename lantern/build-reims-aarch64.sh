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
HDR="${HDR:-$ROOT/build/reims-dist-2/include/reims_vgpu.h}"

[ -f "$SYSROOT/lib/libc.a" ] || { echo "no musl sysroot at $SYSROOT (service/fetch-deps.sh)" >&2; exit 1; }

rustup target add "$TARGET" >/dev/null 2>&1 || true
# The C linker is clang with the musl sysroot; lay the archive's debug info out
# compactly (the .a is only an intermediate).
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=clang
export CARGO_PROFILE_RELEASE_DEBUG=false
# No unwinder: the service links with musl, which has no libgcc_eh (and the
# glibc one needs _dl_find_object).  A Rust panic aborts, which is what a
# firmware-class service wants anyway.
export CARGO_PROFILE_RELEASE_PANIC=abort
export RUSTFLAGS="-C link-arg=--target=$TARGET -C link-arg=--sysroot=$SYSROOT -C link-arg=-static"

echo "building reims-vgpu (Lantern fork) for $TARGET"
(cd "$SRC" && cargo build -p reims-vgpu-c --no-default-features \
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