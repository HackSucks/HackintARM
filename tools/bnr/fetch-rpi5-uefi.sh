#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# fetch-rpi5-uefi.sh - stage the pinned Raspberry Pi 5 UEFI firmware files.
#
# Output directory (default build/uefi/pi5):
#   RPI_EFI.fd              eotics-com/rpi5-uefi rpi5-20260730.1 (D0/CM5 build)
#   config.txt              the release's config.txt (DTB address 0x3e0000)
#   bcm2712-rpi-5-b.dtb     C1/C0 board tree
#   bcm2712d0-rpi-5-b.dtb   D0 board tree (the Pi EEPROM picks by board)
#
# The firmware is NOT built from source here.  Downloading the pinned release
# and verifying every byte keeps the USB image reproducible while leaving the
# user free to replace RPI_EFI.fd with a newer eotics or NumberOneGit build.
# See website/docs/installation/raspberry-pi-5.md for the UEFI setup step:
# System Table Mode must be set to Device Tree (DT), or Gatehouse stops with
# an explicit error instead of hanging without its storage backends.
#
# Environment:
#   UEFI_DIR     output directory (default build/uefi/pi5)
#   UEFI_FORCE   1 to redownload even when files verify

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT_DIR="${UEFI_DIR:-$ROOT/build/uefi/pi5}"
FORCE="${UEFI_FORCE:-0}"
RELEASE_URL="https://github.com/eotics-com/rpi5-uefi/releases/download/rpi5-20260730.1/RPi5_UEFI_Release_rpi5-20260730.1.zip"
RELEASE_SHA256="359f64595d5d03aee73b3fffcbaee9958ce563c6a2dd16e7c4e44e59e1a88656"
RPI_FW_COMMIT="9e4cd2592a1012a79b70e1abe6ed71953c4a0c37"
FW_BASE="https://raw.githubusercontent.com/raspberrypi/firmware/$RPI_FW_COMMIT/boot"
C1_DTB_SHA256="5dc2627ac581eb9f82366bc28011e1e70a7da41a63a10ecca908ab2719766945"
D0_DTB_SHA256="5a44e1041339a04a037f4ee60213a586c6105cf23153b20398f880ec7e535d11"

die() { echo "fetch-rpi5-uefi: $*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "missing '$1'"; }

for t in curl unzip sha256sum; do need "$t"; done

hash_ok() { # hash_ok FILE SHA256
	[ -s "$1" ] && [ "$(sha256sum "$1" | awk '{print $1}')" = "$2" ]
}

complete() {
	hash_ok "$OUT_DIR/RPI_EFI.fd" "a06a4afe7d6d102c86a5b679a9f170d8e7740282701a09a3e4d83dffdcd027da" &&
	hash_ok "$OUT_DIR/config.txt" "9c34ec9c0eee9e1d7baddda1011dc1df6211c37375eb43b1e9cef05a8ead457b" &&
	hash_ok "$OUT_DIR/bcm2712-rpi-5-b.dtb" "$C1_DTB_SHA256" &&
	hash_ok "$OUT_DIR/bcm2712d0-rpi-5-b.dtb" "$D0_DTB_SHA256"
}

if [ "$FORCE" != 1 ] && complete; then
	echo "fetch-rpi5-uefi: already staged in $OUT_DIR"
	exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/rpi5-uefi.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
mkdir -p "$OUT_DIR"

echo "== fetch eotics rpi5-uefi release =="
curl -fL --retry 5 --retry-delay 2 --connect-timeout 20 -o "$tmp/release.zip" "$RELEASE_URL"
[ "$(sha256sum "$tmp/release.zip" | awk '{print $1}')" = "$RELEASE_SHA256" ] || \
	die "release zip checksum mismatch"
unzip -q "$tmp/release.zip" -d "$tmp/release" RPI_EFI.fd config.txt

echo "== fetch Raspberry Pi 5 device trees =="
curl -fL --retry 5 --retry-delay 2 --connect-timeout 20 \
	-o "$tmp/bcm2712-rpi-5-b.dtb" "$FW_BASE/bcm2712-rpi-5-b.dtb"
curl -fL --retry 5 --retry-delay 2 --connect-timeout 20 \
	-o "$tmp/bcm2712d0-rpi-5-b.dtb" "$FW_BASE/bcm2712d0-rpi-5-b.dtb"

hash_ok "$tmp/release/RPI_EFI.fd" "a06a4afe7d6d102c86a5b679a9f170d8e7740282701a09a3e4d83dffdcd027da" || \
	die "RPI_EFI.fd checksum mismatch"
hash_ok "$tmp/release/config.txt" "9c34ec9c0eee9e1d7baddda1011dc1df6211c37375eb43b1e9cef05a8ead457b" || \
	die "config.txt checksum mismatch"
hash_ok "$tmp/bcm2712-rpi-5-b.dtb" "$C1_DTB_SHA256" || \
	die "bcm2712-rpi-5-b.dtb checksum mismatch"
hash_ok "$tmp/bcm2712d0-rpi-5-b.dtb" "$D0_DTB_SHA256" || \
	die "bcm2712d0-rpi-5-b.dtb checksum mismatch"

for f in RPI_EFI.fd config.txt bcm2712-rpi-5-b.dtb bcm2712d0-rpi-5-b.dtb; do
	if [ -f "$tmp/release/$f" ]; then
		cp "$tmp/release/$f" "$OUT_DIR/$f.part"
	else
		cp "$tmp/$f" "$OUT_DIR/$f.part"
	fi
	mv -f "$OUT_DIR/$f.part" "$OUT_DIR/$f"
done
echo "fetch-rpi5-uefi: staged in $OUT_DIR"
