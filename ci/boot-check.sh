#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# ci/boot-check.sh - the optional self-hosted boot gate.
#
# Boots the checkout's Gatehouse and service through boot_lantern.sh on a
# headless QEMU and waits for the display path to come up: the guest's GPU
# device links and reims presents its first frame to the KMS scanout.  A panic
# or a timeout fails the gate.  On a self-hosted runner the boot is the last
# word on "works" (docs/branches.md); hosted runners cannot run it because the
# Apple root image is not distributable.
#
# The runner must provide, besides the ci/build.sh tools:
#   - build/esp.img           a prepared ESP (boot_lantern.sh patches its ADT)
#   - ROOTIMG                 the guest root image (a repository variable in
#                             the workflow, LANTERN_ROOTIMG)
#   - QEMU + EDK2             qemu-system-aarch64 and AAVMF's QEMU_EFI.fd
#   - mtools                  mcopy, to refresh the ESP's Gatehouse
#
# Environment: ROOTIMG (required), ROOTFMT (default qcow2), CPUS (4),
# TIMEOUT seconds (1800), TAG (ci).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

ROOTIMG="${ROOTIMG:?set ROOTIMG to the guest root image (LANTERN_ROOTIMG)}"
ROOTFMT="${ROOTFMT:-qcow2}"
CPUS="${CPUS:-4}"
TIMEOUT="${TIMEOUT:-1800}"
TAG="${TAG:-ci}"

if [ ! -s build/esp.img ]; then
	echo "boot-check: build/esp.img is missing; prepare one (see docs/bringup.md)" >&2
	exit 2
fi
if ! command -v qemu-system-aarch64 >/dev/null; then
	echo "boot-check: qemu-system-aarch64 is not on PATH" >&2
	exit 2
fi

# A fresh checkout has no build inputs; the gate must stand on its own.
if [ ! -s build/service/linux-6.18.67/arch/arm64/boot/Image ] ||
   [ ! -s build/service/out/qemu-virt/initramfs.cpio.gz ]; then
	echo "boot-check: building the service"
	ci/build.sh
	[ -d build/service/lavapipe-root ] || service/fetch-lavapipe.sh
	make -C service -j"$(nproc)" kernel
	make -C service -j"$(nproc)"
fi

# Boot this checkout's Gatehouse, not whatever the ESP was last built with.
make -C gatehouse -j"$(nproc)"
if command -v mcopy >/dev/null; then
	mcopy -o -i build/esp.img gatehouse/BOOTAA64.EFI \
		::/EFI/BOOT/BOOTAA64.EFI
fi

SLOG="build/run/serial-$TAG.log"
rm -f "$SLOG"

export DISPLAY_MODE=none SVC=1 OCC=1 HOST=0 INPUT=usb CPUS TAG
export ROOTIMG ROOTFMT

./boot_lantern.sh &
HARNESS=$!
QPID_FILE=build/run/qemu.pid

cleanup() {
	kill "$HARNESS" 2>/dev/null || true
	if [ -f "$QPID_FILE" ]; then
		kill "$(cat "$QPID_FILE")" 2>/dev/null || true
	fi
	pkill -9 -x qemu-system-aar 2>/dev/null || true
	pkill -9 -x lantern-host 2>/dev/null || true
}
trap cleanup EXIT

deadline=$((SECONDS + TIMEOUT))
while [ "$SECONDS" -lt "$deadline" ]; do
	if grep -aqE 'linked=1' "$SLOG" 2>/dev/null &&
	   grep -aqE 'reims: present #[0-9]+' "$SLOG" 2>/dev/null; then
		echo "boot-check: display linked and reims presented to KMS"
		tail -n 5 "$SLOG"
		exit 0
	fi
	if grep -aqiE 'kernel panic|Attempted to kill init|reims.*(fault|abort)' \
	    "$SLOG" 2>/dev/null; then
		echo "boot-check: failure marker in the serial log" >&2
		tail -n 60 "$SLOG" >&2
		exit 1
	fi
	sleep 10
done

echo "boot-check: timed out after ${TIMEOUT}s" >&2
tail -n 80 "$SLOG" >&2 || true
exit 1