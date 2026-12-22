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
# the staging root is complete without hand-listing packages.  It stages into
# a sibling directory and renames on success, so an interrupted run never
# destroys a previously complete staging root.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build/service"
OUT="${OUT:-$BUILD/lavapipe-root}"
WORK="${WORK:-$BUILD/lavapipe-pkgs}"
ALPINE_VER="${ALPINE_VER:-v3.21}"
ARCH="${ARCH:-aarch64}"
REPOS="${REPOS:-main community}"
PKGS="${PKGS:-mesa-vulkan-swrast vulkan-loader}"

die() { echo "fetch-lavapipe: $*" >&2; exit 1; }
for cmd in curl tar find; do
	command -v "$cmd" >/dev/null 2>&1 || die "missing '$cmd'"
done

# The staging root is complete when both the Vulkan loader and the lvp ICD are
# present (and the marker is written only after verification).  Re-running the
# wizard then costs nothing.
if [ -d "$OUT" ]; then
	if [ ! -f "$OUT/.complete" ] && \
	   [ -n "$(find "$OUT/usr/lib" -name 'libvulkan.so.1.*' -print -quit 2>/dev/null)" ] && \
	   [ -n "$(find "$OUT/usr/share/vulkan/icd.d" -name '*lvp*.json' -print -quit 2>/dev/null)" ]; then
		touch "$OUT/.complete"
	fi
	if [ -f "$OUT/.complete" ]; then
		echo "lavapipe ready (cached): $OUT"
		exit 0
	fi
fi

mkdir -p "$WORK"
cd "$WORK"

mirror="https://dl-cdn.alpinelinux.org/alpine/$ALPINE_VER"

fetch() { # fetch URL DEST
	local url=$1 dest=$2 part="$2.part" attempt
	[ -s "$dest" ] && return 0
	for attempt in 1 2 3; do
		if [ -s "$part" ]; then
			if curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 \
			    --max-time 300 -C - -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		else
			if curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 \
			    --max-time 300 -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		fi
		rm -f -- "$part"
	done
	die "could not download $url"
}

# ---- an x86_64 apk.static to do the resolution -----------------------------
if [ ! -x apkst/sbin/apk.static ]; then
	echo "fetching apk-tools-static"
	fetch "$mirror/main/x86_64/APKINDEX.tar.gz" x86main.tgz
	rm -f x86main.idx
	tar xzf x86main.tgz -O APKINDEX > x86main.idx.part
	mv x86main.idx.part x86main.idx
	v=$(awk -F: '/^P:apk-tools-static$/{p=1} p&&/^V:/{print $2; exit}' x86main.idx)
	[ -n "$v" ] || die "could not find apk-tools-static in the Alpine index"
	fetch "$mirror/main/x86_64/apk-tools-static-$v.apk" apk-tools-static.apk
	rm -rf apkst.part
	mkdir apkst.part
	if ! tar xzf apk-tools-static.apk -C apkst.part 2>/dev/null; then
		rm -rf apkst.part
		die "could not unpack apk-tools-static"
	fi
	[ -x apkst.part/sbin/apk.static ] || { rm -rf apkst.part; die "apk.static missing from package"; }
	rm -rf apkst
	mv apkst.part apkst
fi

# ---- install the aarch64 closure into the staging root ---------------------
STAGE="$OUT.staging"
rm -rf "$STAGE"
mkdir -p "$STAGE"
repos=()
for r in $REPOS; do repos+=(--repository "$mirror/$r"); done
echo "installing $PKGS ($ARCH, $ALPINE_VER) into $OUT"
# --no-scripts: never run target binaries; --allow-untrusted: no keyring here.
# The trailing directory-permission warnings are apk chowning to aarch64 ids
# that do not exist on the host; the files are extracted correctly, so a
# non-zero exit is checked by verifying the expected files below.
./apkst/sbin/apk.static --root "$STAGE" --arch "$ARCH" --initdb --no-scripts \
    --allow-untrusted "${repos[@]}" add $PKGS || true

icd=$(find "$STAGE/usr/share/vulkan/icd.d" -name '*lvp*.json' -print -quit 2>/dev/null || true)
lib=$(find "$STAGE/usr/lib" -name 'libvulkan.so.1.*' -print -quit 2>/dev/null || true)
llvm=$(find "$STAGE/usr/lib" -name 'libLLVM.so.*' -print -quit 2>/dev/null || true)
if [ -z "$icd" ] || [ -z "$lib" ]; then
	rm -rf "$STAGE"
	die "lavapipe staging incomplete (icd=$icd loader=$lib)"
fi
touch "$STAGE/.complete"
rm -rf "$OUT"
mv "$STAGE" "$OUT"
icd=${icd#"$STAGE"}
lib=${lib#"$STAGE"}
llvm=${llvm#"$STAGE"}
echo "lavapipe ready:"
echo "  loader: $lib"
echo "  ICD:    $icd"
echo "  LLVM:   $llvm"
du -sh "$OUT"
