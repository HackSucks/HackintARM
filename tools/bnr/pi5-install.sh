#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# pi5-install.sh - check the Raspberry Pi 4/5 images and optionally write them.
#
# HackintARM's Raspberry Pi path produces two whole-device images:
#
#   build/bnr/combined.img   the macOS disk (GPT: System/Data/Preboot + iSC)
#   build/esp.img            a 512 MiB FAT32 ESP with \EFI\BOOT\BOOTAA64.EFI
#
# The Pi 4/5 UEFI firmware boots the FAT32 ESP through its own boot manager; it
# does not need a QEMU launcher.  The ESP can live on microSD, USB or NVMe as
# long as UEFI can see it, and the macOS disk is normally a separate device
# (writing esp.img over the macOS disk would replace its partition table).
#
# Usage:
#   tools/bnr/pi5-install.sh [--check]
#   tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes
#
# Without --disk/--esp this only verifies the images and prints the exact
# install steps.  Writing block devices is irreversible and requires --yes.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
DISK_IMG="${DISK_IMG:-$ROOT/build/bnr/combined.img}"
ESP_IMG="${ESP_IMG:-$ROOT/build/esp.img}"
DISK_DEV=""
ESP_DEV=""
CONFIRM=0
CHECK_ONLY=0
BOARD_LABEL="Raspberry Pi"
if [ -s "$ROOT/build/bnr/machine" ]; then
	case "$(cat "$ROOT/build/bnr/machine")" in
		pi4) BOARD_LABEL="Raspberry Pi 4" ;;
		pi5) BOARD_LABEL="Raspberry Pi 5" ;;
	esac
fi

die() { echo "pi5-install: $*" >&2; exit 1; }
usage() {
	sed -n '/^# Usage:/,/^$/p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
		--check) CHECK_ONLY=1 ;;
		--disk) [ $# -ge 2 ] || die "--disk needs a path"; DISK_DEV=$2; shift ;;
		--esp) [ $# -ge 2 ] || die "--esp needs a path"; ESP_DEV=$2; shift ;;
		--yes) CONFIRM=1 ;;
		-h|--help) usage; exit 0 ;;
		*) die "unknown argument: $1 (try --help)" ;;
	esac
	shift
done

[ -s "$DISK_IMG" ] || die "macOS disk image missing: $DISK_IMG (run build with MACHINE=pi4 or MACHINE=pi5)"
[ -s "$ESP_IMG" ] || die "ESP image missing: $ESP_IMG (run build with MACHINE=pi4 or MACHINE=pi5)"

# The ESP must be the one Gatehouse boots; check the tree without mounting it.
if command -v mtype >/dev/null 2>&1; then
	mtype -i "$ESP_IMG" ::/EFI/BOOT/BOOTAA64.EFI >/dev/null 2>&1 || \
		die "ESP image has no \\EFI\\BOOT\\BOOTAA64.EFI: $ESP_IMG"
	mtype -i "$ESP_IMG" ::/gatehouse/kernel >/dev/null 2>&1 || \
		die "ESP image has no \\gatehouse\\kernel: $ESP_IMG"
else
	echo "pi5-install: mtype not found; skipping ESP content check" >&2
fi

echo "$BOARD_LABEL macOS disk : $DISK_IMG ($(stat -c %s "$DISK_IMG") bytes)"
echo "$BOARD_LABEL UEFI ESP   : $ESP_IMG ($(stat -c %s "$ESP_IMG") bytes)"
echo "ESP boot entry  : \\EFI\\BOOT\\BOOTAA64.EFI"

if [ "$CHECK_ONLY" = 1 ] || { [ -z "$DISK_DEV" ] && [ -z "$ESP_DEV" ]; }; then
	cat <<EOF

Flash the two whole-device images to separate UEFI-visible devices, for example:

  # macOS disk -> NVMe or a fast USB drive
  sudo dd if="$DISK_IMG" of=/dev/sdX bs=4M conv=fsync status=progress
  # UEFI ESP -> microSD or a small USB stick (FAT32 image, no partition table)
  sudo dd if="$ESP_IMG" of=/dev/sdY bs=4M conv=fsync status=progress

Or let this script do both after you have checked the device names twice:

  tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes

Then connect the ESP and macOS disk, power the $BOARD_LABEL with its UEFI
firmware, and select the macOS entry in Gatehouse's picker.  The ESP can live
on SD, USB or NVMe; the macOS disk must be separate from the ESP image unless
you build your own combined GPT layout.

Raspberry Pi bring-up notes:
  - No physical Pi 4 or Pi 5 boot has been validated yet; treat the first boot
    as bring-up and keep the 3-pin serial console at 115200 for logs.
  - Pi 4: use pftf/RPi4 UEFI with the Device Tree selected, and leave its
    3 GiB RAM limit on for the PCIe bridge's DMA window.
  - USB: USB 2 hubs are supported (up to eight ports per hub); SuperSpeed
    hubs and UAS are not, with at most four mass-storage devices and
    boot-protocol HID only.
  - Runtime CPU discovery rewrites the ADT from the firmware device tree;
    config.txt cpus=N can override the count.
EOF
	exit 0
fi

if [ "$CONFIRM" != 1 ]; then
	die "refusing to write block devices without --yes"
fi

canon_dev() {
	readlink -f -- "$1" 2>/dev/null || printf '%s\n' "$1"
}

if [ -n "$DISK_DEV" ] && [ -n "$ESP_DEV" ] && \
   [ "$(canon_dev "$DISK_DEV")" = "$(canon_dev "$ESP_DEV")" ]; then
	die "macOS disk and ESP must be different devices: $DISK_DEV"
fi

write_dev() { # write_dev IMAGE DEV LABEL
	local image=$1 dev=$2 label=$3 img_bytes dev_bytes
	case "$dev" in
		/dev/*) ;;
		*) die "$label device must be under /dev: $dev" ;;
	esac
	[ -b "$dev" ] || die "$label is not a block device: $dev"
	img_bytes=$(stat -c %s "$image")
	if command -v blockdev >/dev/null 2>&1; then
		dev_bytes=$(blockdev --getsize64 "$dev" 2>/dev/null || true)
		if [ -n "$dev_bytes" ] && [ "$dev_bytes" -lt "$img_bytes" ]; then
			die "$label device is too small: $dev has $dev_bytes bytes, image needs $img_bytes"
		fi
	fi
	echo "== writing $label: $image -> $dev =="
	dd if="$image" of="$dev" bs=4M conv=fsync status=progress
	echo "wrote $dev"
}

if [ -n "$DISK_DEV" ]; then
	write_dev "$DISK_IMG" "$DISK_DEV" "macOS disk"
fi
if [ -n "$ESP_DEV" ]; then
	write_dev "$ESP_IMG" "$ESP_DEV" "UEFI ESP"
fi
echo "$BOARD_LABEL images written. Boot it with UEFI and pick macOS in Gatehouse."
