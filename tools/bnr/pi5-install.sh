#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# pi5-install.sh - check the Raspberry Pi 4/5 images and optionally write them.
#
# Raspberry Pi 5 builds one self-contained GPT USB image:
#
#   build/bnr/combined.img   GPT disk:
#                             1  FAT32 ESP (UEFI firmware, DTBs, config.txt,
#                                Gatehouse, service.dtb, kernel, kexts)
#                             2  Apple_APFS_ISC
#                             3  Apple_APFS (macOS System/Data/Preboot)
#
# build/esp.img is still written as the raw FAT32 partition image for
# inspection or separate-device layouts, but the Pi 5 single-USB image already
# contains it.
#
# Raspberry Pi 4 keeps the previous two-image layout (combined.img plus a
# separate esp.img); the installer continues to write both to separate devices
# when --esp is given.
#
# Usage:
#   tools/bnr/pi5-install.sh [--check]
#   tools/bnr/pi5-install.sh --disk /dev/sdX --yes          # Pi 5 single image
#   tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes  # Pi 4 / legacy
#
# Without --disk/--esp this only verifies the images and prints the exact
# install steps.  Writing block devices is irreversible and requires --yes.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ -z "${DISK_IMG:-}" ]; then
	if [ -s "$ROOT/build/bnr/out" ] && [ -s "$(cat "$ROOT/build/bnr/out")" ]; then
		DISK_IMG=$(cat "$ROOT/build/bnr/out")
	else
		DISK_IMG="$ROOT/build/bnr/combined.img"
	fi
fi
ESP_IMG="${ESP_IMG:-$ROOT/build/esp.img}"
DISK_DEV=""
ESP_DEV=""
CONFIRM=0
CHECK_ONLY=0
BOARD_LABEL="Raspberry Pi"
MACHINE_ID=""
if [ -s "$ROOT/build/bnr/machine" ]; then
	MACHINE_ID=$(cat "$ROOT/build/bnr/machine")
	case "$MACHINE_ID" in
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

# Inspect the GPT without mounting anything.  A Pi 5 single-USB image starts
# with a FAT partition (Microsoft basic data or EFI System) followed by the
# Apple_APFS partition.
layout=$(
	python3 - "$DISK_IMG" <<'PY'
import struct, sys
path = sys.argv[1]
try:
    f = open(path, "rb")
except OSError:
    print("IMAGE_SINGLE=0")
    print("ESP_OFFSET=0")
    raise SystemExit(0)
fat_types = {
    "a2a0d0ebe5b9334487c068b6b72699c7",  # Microsoft basic data
    "28732ac11ff8d211ba4b00a0c93ec93b",  # EFI System Partition
}
apfs_type = "ef57347c0000aa11aa1100306543ecac"  # Apple_APFS
single = 0
esp_offset = 0
try:
    f.seek(512)
    hdr = f.read(92)
    if len(hdr) == 92 and hdr[:8] == b"EFI PART":
        entries_lba = struct.unpack_from("<Q", hdr, 72)[0]
        n = struct.unpack_from("<I", hdr, 80)[0]
        esz = struct.unpack_from("<I", hdr, 84)[0]
        f.seek(entries_lba * 512)
        first_fat = False
        has_apfs = False
        for i in range(min(n, 16)):
            e = f.read(esz)
            if len(e) < esz:
                break
            typ = e[:16].hex()
            if typ == "00" * 16:
                continue
            first = struct.unpack_from("<Q", e, 32)[0]
            if i == 0 and typ in fat_types:
                first_fat = True
                esp_offset = first * 512
            if typ == apfs_type:
                has_apfs = True
        single = 1 if (first_fat and has_apfs) else 0
finally:
    f.close()
print("IMAGE_SINGLE=%d" % single)
print("ESP_OFFSET=%d" % esp_offset)
PY
)
eval "$layout"
IMAGE_SINGLE=${IMAGE_SINGLE:-0}
ESP_OFFSET=${ESP_OFFSET:-0}

if [ "$IMAGE_SINGLE" = 1 ]; then
	ESP_SPEC="$DISK_IMG@@$ESP_OFFSET"
	if [ -n "$ESP_DEV" ]; then
		die "this combined image already contains the ESP; pass only --disk (omit --esp)"
	fi
else
	[ -s "$ESP_IMG" ] || die "ESP image missing: $ESP_IMG (run build with MACHINE=pi4 or MACHINE=pi5)"
	ESP_SPEC="$ESP_IMG"
fi

# The ESP must be the one Gatehouse boots; check the tree without mounting it.
if command -v mtype >/dev/null 2>&1; then
	mtype -i "$ESP_SPEC" ::/EFI/BOOT/BOOTAA64.EFI >/dev/null 2>&1 || \
		die "ESP has no \\EFI\\BOOT\\BOOTAA64.EFI: $ESP_SPEC"
	mtype -i "$ESP_SPEC" ::/gatehouse/kernel >/dev/null 2>&1 || \
		die "ESP has no \\gatehouse\\kernel: $ESP_SPEC"
	if [ "$IMAGE_SINGLE" = 1 ]; then
		for f in RPI_EFI.fd config.txt bcm2712-rpi-5-b.dtb \
		    bcm2712d0-rpi-5-b.dtb; do
			mtype -i "$ESP_SPEC" "::$f" >/dev/null 2>&1 || \
				die "ESP has no \\$f: $ESP_SPEC"
		done
		for f in gatehouse/service.dtb gatehouse/gatehouse.adt \
		    gatehouse/service-kernel gatehouse/service-initramfs; do
			mtype -i "$ESP_SPEC" "::/$f" >/dev/null 2>&1 || \
				die "ESP has no \\$f: $ESP_SPEC"
		done
	fi
else
	echo "pi5-install: mtype not found; skipping ESP content check" >&2
fi

echo "$BOARD_LABEL image      : $DISK_IMG ($(stat -c %s "$DISK_IMG") bytes)"
if [ "$IMAGE_SINGLE" = 1 ]; then
	echo "Layout          : single GPT (FAT32 ESP + Apple_APFS_ISC + Apple_APFS)"
	echo "ESP boot entry  : \\EFI\\BOOT\\BOOTAA64.EFI (first partition, offset $ESP_OFFSET)"
	if [ -s "$ESP_IMG" ]; then
		echo "Raw ESP image   : $ESP_IMG ($(stat -c %s "$ESP_IMG") bytes; for inspection/recovery)"
	fi
else
	echo "$BOARD_LABEL UEFI ESP   : $ESP_IMG ($(stat -c %s "$ESP_IMG") bytes)"
	echo "Layout          : GPT Apple_APFS_ISC + Apple_APFS, separate FAT32 ESP"
	echo "ESP boot entry  : \\EFI\\BOOT\\BOOTAA64.EFI"
fi

if [ "$CHECK_ONLY" = 1 ] || { [ -z "$DISK_DEV" ] && [ -z "$ESP_DEV" ]; }; then
	if [ "$IMAGE_SINGLE" = 1 ]; then
		cat <<EOF

Flash the single image to ONE USB device (check the path twice - this erases it):

  sudo dd if="$DISK_IMG" of=/dev/sdX bs=4M conv=fsync status=progress

Or let this script write it after confirmation:

  tools/bnr/pi5-install.sh --disk /dev/sdX --yes

Then connect ONLY that USB stick, power on the $BOARD_LABEL with a keyboard and
an HDMI display (no UART required), and complete the one-time UEFI setup:

  1. On the EDK2 logo press Esc to enter UEFI setup.
  2. Device Manager -> Raspberry Pi Configuration -> ACPI / Device Tree ->
     System Table Mode -> Device Tree.
  3. Save and exit (reset).  The settings are written back into RPI_EFI.fd on
     the USB stick; keep the stick inserted and allow a few seconds for reset.

Gatehouse needs UEFI's Device Tree table.  If System Table Mode is left on
ACPI, Gatehouse shows this exact error on HDMI and saves a copy of its boot log
to \\gatehouse\\boot.log on partition 1:

  System Table Mode is not DT mode!! Please reboot, go into UEFI settings and
  select DT mode.

Then reboot, re-enter UEFI setup, and select Device Tree.  Re-running the
build/re-flashing writes a fresh RPI_EFI.fd and resets UEFI settings.

Recovery: keep your Raspberry Pi OS microSD (if any) as a recovery boot option.
Gatehouse's persistent log is \\gatehouse\\boot.log on the FAT partition.

Board bring-up notes:
  - Pi 5: the first boot is bring-up; use HDMI to see the Gatehouse picker or
    error, and keep a serial console optional at 115200.
  - USB: USB 2 hubs are supported (up to eight ports per hub); SuperSpeed
    hubs and UAS are not, with at most four mass-storage devices and
    boot-protocol HID only.
  - Runtime CPU discovery rewrites the ADT from the firmware device tree;
    config.txt cpus=N can override the count.
EOF
	else
		cat <<EOF

Flash the two whole-device images to separate UEFI-visible devices, for example:

  # macOS disk -> NVMe or a fast USB drive
  sudo dd if="$DISK_IMG" of=/dev/sdX bs=4M conv=fsync status=progress
  # UEFI ESP -> microSD or a small USB stick (FAT32 image, no partition table)
  sudo dd if="$ESP_IMG" of=/dev/sdY bs=4M conv=fsync status=progress

Or let this script do both after you have checked the device names twice:

  tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes

Then connect the ESP and macOS disk, power the $BOARD_LABEL with its UEFI
firmware, and select the macOS entry in Gatehouse's picker.

Raspberry Pi bring-up notes:
  - No physical Pi 4 or Pi 5 boot has been validated yet; treat the first boot
    as bring-up and keep the 3-pin serial console at 115200 for logs.
  - Pi 4: use pftf/RPi4 UEFI with the Device Tree selected, and leave its
    3 GiB RAM limit on for the PCIe bridge's DMA window.
  - Pi 5: rebuild with the current tree (its single-USB layout carries the
    eotics UEFI firmware, DTBs, config.txt and Gatehouse service DTB) and set
    System Table Mode to Device Tree in UEFI setup.
  - USB: USB 2 hubs are supported (up to eight ports per hub); SuperSpeed
    hubs and UAS are not, with at most four mass-storage devices and
    boot-protocol HID only.
  - Runtime CPU discovery rewrites the ADT from the firmware device tree;
    config.txt cpus=N can override the count.
EOF
	fi
	exit 0
fi

if [ "$CONFIRM" != 1 ]; then
	die "refusing to write block devices without --yes"
fi

canon_dev() {
	readlink -f -- "$1" 2>/dev/null || printf '%s\n' "$1"
}

if [ "$IMAGE_SINGLE" != 1 ] && [ -n "$DISK_DEV" ] && [ -n "$ESP_DEV" ] && \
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

if [ "$IMAGE_SINGLE" = 1 ]; then
	[ -n "$DISK_DEV" ] || die "single-USB image needs --disk /dev/sdX (the ESP is inside it)"
	write_dev "$DISK_IMG" "$DISK_DEV" "single USB image"
else
	if [ -n "$DISK_DEV" ]; then
		write_dev "$DISK_IMG" "$DISK_DEV" "macOS disk"
	fi
	if [ -n "$ESP_DEV" ]; then
		write_dev "$ESP_IMG" "$ESP_DEV" "UEFI ESP"
	fi
fi
echo "$BOARD_LABEL image written. Boot it with UEFI and pick macOS in Gatehouse."
if [ "$IMAGE_SINGLE" = 1 ]; then
	echo "First boot: in UEFI setup select Device Manager -> Raspberry Pi Configuration -> ACPI / Device Tree -> System Table Mode -> Device Tree."
fi
