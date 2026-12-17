#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# service/run-qemu.sh - boot the co-located GPU service on QEMU `virt`.
#
# This is the development shelf for the service: a stock QEMU machine whose
# display is QEMU's own (virtio-gpu), so the service's KMS scanout lands on a
# GTK window with no Lantern host and no Apple guest in the picture.  On real
# metal the same /init drives the physical panel through the same KMS calls;
# only the DRM driver and the panel change.
#
# Environment:
#   TARGET   target directory under machines/ (default qemu-virt)
#   DISPLAY_MODE  QEMU display backend (default gtk)
#   TAG      log tag (default virt)
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TARGET=${TARGET:-qemu-virt}
TAG=${TAG:-$TARGET}
OUT="$ROOT/build/service/out/$TARGET"
KERNEL="$ROOT/build/service/linux-6.18.67/arch/arm64/boot/Image"
INITRD="$OUT/initramfs.cpio.gz"
LOG="$ROOT/build/run/serial-$TAG.log"

mkdir -p "$ROOT/build/run"
[ -f "$KERNEL" ] || { echo "no kernel at $KERNEL; run: make -C service kernel" >&2; exit 1; }
[ -f "$INITRD" ] || { echo "no initramfs at $INITRD; run: make -C service" >&2; exit 1; }

# The guest's console is the pl011; rdinit names the service as PID 1.
APPEND="console=ttyAMA0,115200 rdinit=/init loglevel=7"

echo "booting service: $TAG (display ${DISPLAY_MODE:-gtk}, log $LOG)"
qemu-system-aarch64 \
	-M "virt,gic-version=3" \
	-cpu max \
	-m 256M \
	-smp 1 \
	-kernel "$KERNEL" \
	-initrd "$INITRD" \
	-append "$APPEND" \
	-device virtio-gpu-pci,xres=1280,yres=720 \
	-display "${DISPLAY_MODE:-gtk}" \
	-serial "file:$LOG" \
	-monitor "unix:$ROOT/build/run/qmon-$TAG.sock,server,nowait" \
	-qmp "unix:$ROOT/build/run/qmp-$TAG.sock,server=on,wait=off" \
	"$@"
