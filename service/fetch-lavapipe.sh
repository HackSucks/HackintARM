#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# service/fetch-lavapipe.sh - the QEMU-only software Vulkan ICD.
#
# QEMU virt has no GPU, so the service's reims-vgpu backend is backed by
# Mesa's lavapipe (the lvp Vulkan driver over llvmpipe).  The bare-metal
# targets build their own Mesa against the real driver; for the QEMU
# development shelf we drop in Alpine's aarch64 musl packages, which match the
# service's libc.  This is dev-only: the shipping size gates exclude a
# software ICD, and only qemu-virt uses it.
#
# The install is done by Alpine's static apk, which resolves the transitive
# dependency closure (vulkan-loader, libdrm, libxshmfence, llvm*-libs, ...) so
# the staging root is complete without hand-listing packages.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build/service"
OUT="${OUT:-$BUILD/lavapipe-root}"
WORK="${WORK:-$BUILD/lavapipe-pkgs}"
ALPINE_VER="${ALPINE_VER:-v3.21}"
ARCH="${ARCH:-aarch64}"
REPOS="${REPOS:-main community}"
PKGS="${PKGS:-mesa-vulkan-swrast vulkan-loader}"

# The staging root is complete when both the Vulkan loader and the lvp ICD are
# present.  Re-running the wizard then costs nothing.
if [ -n "$(find "$OUT/usr/lib" -name 'libvulkan.so.1.*' -print -quit 2>/dev/null)" ] && \
   [ -n "$(find "$OUT/usr/share/vulkan/icd.d" -name '*lvp*.json' -print -quit 2>/dev/null)" ]; then
	echo "lavapipe ready (cached): $OUT"
	exit 0
fi

mkdir -p "$WORK"
cd "$WORK"

mirror="https://dl-cdn.alpinelinux.org/alpine/$ALPINE_VER"

# ---- an x86_64 apk.static to do the resolution -----------------------------
if [ ! -x apkst/sbin/apk.static ]; then
	echo "fetching apk-tools-static"
	curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 --max-time 300 \
	    -o x86main.tgz "$mirror/main/x86_64/APKINDEX.tar.gz"
	tar xzf x86main.tgz -O APKINDEX > x86main.idx
	v=$(awk -F: '/^P:apk-tools-static$/{p=1} p&&/^V:/{print $2; exit}' x86main.idx)
	curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 --max-time 300 \
	    -o apk-tools-static.apk \
	    "$mirror/main/x86_64/apk-tools-static-$v.apk"
	rm -rf apkst && mkdir apkst
	tar xzf apk-tools-static.apk -C apkst 2>/dev/null
fi

# ---- install the aarch64 closure into the staging root ---------------------
rm -rf "$OUT"
mkdir -p "$OUT"
repos=()
for r in $REPOS; do repos+=(--repository "$mirror/$r"); done
echo "installing $PKGS ($ARCH, $ALPINE_VER) into $OUT"
# --no-scripts: never run target binaries; --allow-untrusted: no keyring here.
# The trailing directory-permission warnings are apk chowning to aarch64 ids
# that do not exist on the host; the files are extracted correctly.
./apkst/sbin/apk.static --root "$OUT" --arch "$ARCH" --initdb --no-scripts \
    --allow-untrusted "${repos[@]}" add $PKGS || true

icd=$(find "$OUT/usr/share/vulkan/icd.d" -name '*lvp*.json' | head -1)
lib=$(find "$OUT/usr/lib" -name 'libvulkan.so.1.*' | head -1)
llvm=$(find "$OUT/usr/lib" -name 'libLLVM.so.*' | head -1)
if [ -z "$icd" ] || [ -z "$lib" ]; then
	echo "lavapipe staging incomplete (icd=$icd loader=$lib)" >&2
	exit 1
fi
echo "lavapipe ready:"
echo "  loader: $lib"
echo "  ICD:    $icd"
echo "  LLVM:   $llvm"
du -sh "$OUT"