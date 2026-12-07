#!/bin/bash
# Lantern bring-up harness.  Boots the ESP through EDK2 into Gatehouse/XNU with
# the reims-vgpu host consumer attached.
#
# Environment:
#   ROOTIMG   guest root disk (default /mnt/windows2/combined2.qcow2)
#   ROOTFMT   qcow2|raw (default qcow2)
#   MEM       guest RAM (default 6G)
#   RAMFILE   backing file for guest RAM (default /tmp/lantern.shm, tmpfs);
#             point this at a real disk for MEM above the host's free RAM
#   CPUS      vCPU count; the ADT is regenerated to match (default 4)
#   TB_SIZE   TCG translation cache in MiB (default 2048)
#   CONFIG    optional config.txt to install on the ESP for this boot
#   QEMU_EXTRA  extra QEMU arguments, e.g. "-device ramfb" for a GOP framebuffer
#   MON       QEMU monitor socket (default /tmp/qmon.sock)
#   TAG       log tag (default timestamp)
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

# lantern-host opens its display window through SDL.  Without a display in its
# environment ("No available video device") no window opens and the library
# never draws the guest's frames (host presents stay 0).  Fill in the host's
# Wayland/Xwayland from the running session only when the caller has none.
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/1000}
export WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-wayland-1}
export DISPLAY=${DISPLAY:-:0}

ROOTIMG=${ROOTIMG:-/mnt/windows2/combined_lss2.img}
ROOTFMT=${ROOTFMT:-raw}
MEM=${MEM:-6G}
# vCPUs.  Four is the sweet spot for TCG: enough to parallelise daemon
# bring-up, not so many that the single-threaded OOBE render contends.  The
# ADT is regenerated to match, so any count up to 8 works.
CPUS=${CPUS:-4}
# TCG translation cache, in MiB.  The stock 1 GiB fills and flushes repeatedly
# during a macOS boot; a larger cache trades host RAM for far fewer flushes.
TB_SIZE=${TB_SIZE:-2048}
MON=${MON:-/tmp/qmon.sock}
# QMP socket for input injection (lantern-host forwards the window's pointer
# and keys into the guest's USB tablet/keyboard).
QMP=${QMP:-/tmp/qmp.sock}
TAG=${TAG:-$(date +%Y%m%d-%H%M%S)}

# Keep the device tree's CPU count in step with -smp.  /cpus and the GIC
# redistributor region must match the vCPUs QEMU actually creates, or
# AppleARMGICv3 panics "CPU count (N) is larger than redistributor count (M)".
# RAM is already dynamic (Gatehouse rewrites it at handover); the CPU count
# can be, because the ESP is a plain FAT image we can update in place.
if [ -f "$ROOT/build/esp.img" ] && [ -f "$ROOT/gatehouse/dt/build_adt.py" ]; then
	# Machine identity: model= names the computer and chip= names the
	# processor shown in About This Mac.  The ADT is rebuilt every boot, so
	# a config edit takes effect on reboot; with no chip= the host CPU's
	# model name is used.  The boot config is $CONFIG if set, else the
	# in-tree gatehouse/config.txt the user edits.
	CFG_ADT=${CONFIG:-$ROOT/gatehouse/config.txt}
	ADT_MODEL=""
	ADT_CHIP=""
	ADT_SERIAL=""
	if [ -f "$CFG_ADT" ]; then
		ADT_MODEL=$(sed -n 's/^[[:space:]]*model[[:space:]]*=[[:space:]]*//p' "$CFG_ADT" | tail -1)
		ADT_CHIP=$(sed -n 's/^[[:space:]]*chip[[:space:]]*=[[:space:]]*//p' "$CFG_ADT" | tail -1)
		ADT_SERIAL=$(sed -n 's/^[[:space:]]*serial-number[[:space:]]*=[[:space:]]*//p' "$CFG_ADT" | tail -1)
	fi
	python3 "$ROOT/gatehouse/dt/build_adt.py" \
		-o "$ROOT/build/esp/gatehouse/gatehouse.adt" \
		--cpus "$CPUS" --lantern --gsrp syscfg \
		${ADT_MODEL:+--model "$ADT_MODEL"} \
		${ADT_CHIP:+--soc-name "$ADT_CHIP"} \
		${ADT_SERIAL:+--serial "$ADT_SERIAL"} >/dev/null
	mcopy -o -i "$ROOT/build/esp.img" \
		"$ROOT/build/esp/gatehouse/gatehouse.adt" \
		::/gatehouse/gatehouse.adt >/dev/null 2>&1 || true
fi

# Optional boot configuration: CONFIG=/path/to/config.txt installs that file
# as \gatehouse\config.txt for this boot (boot args, boot log, logo, serial and
# debug flags -- see gatehouse/config.txt).  Without CONFIG the ESP keeps
# whatever config.txt it already carries.
if [ -n "${CONFIG:-}" ] && [ -f "$CONFIG" ] && [ -f "$ROOT/build/esp.img" ]; then
	mcopy -o -i "$ROOT/build/esp.img" "$CONFIG" ::/gatehouse/config.txt \
		>/dev/null 2>&1 || true
fi

mkdir -p build/run
QLOG=build/run/qemu-$TAG.log
LLOG=build/run/lantern-$TAG.log
SLOG=build/run/serial-$TAG.log
ln -sf "qemu-$TAG.log" build/run/qemu-latest.log
ln -sf "lantern-$TAG.log" build/run/lantern-latest.log
ln -sf "serial-$TAG.log" build/run/serial-latest.log

# Exact-name matches only: never match a shell whose command line merely
# mentions these names, and never touch the x86-64 guest.
pkill -9 -x lantern-host 2>/dev/null || true
pkill -9 -x qemu-system-aar 2>/dev/null || true
sleep 1

SHM_FILE=${RAMFILE:-/tmp/lantern.shm}
rm -f "$SHM_FILE"
truncate -s "$MEM" "$SHM_FILE"

echo "Starting lantern-host (log: $LLOG)"
export LD_LIBRARY_PATH="$ROOT/build/reims-dist-2/lib:${LD_LIBRARY_PATH:-}"
QMP_SOCK="$QMP" $ROOT/lantern/host/lantern-host "$SHM_FILE" \
	>"$LLOG" 2>&1 &
LANTERN_PID=$!

sleep 2

echo "Starting QEMU (log: $QLOG, root: $ROOTIMG, fmt: $ROOTFMT)"
export QEMU_AUDIO_DRV=none
rm -f "$MON"
if [ -n "${SER_SOCK:-}" ]; then
	rm -f "$SER_SOCK"
	SERIAL_ARGS=(-serial "unix:$SER_SOCK,server=on,wait=off,logfile=$SLOG")
else
	SERIAL_ARGS=(-serial "file:$SLOG")
fi
# Extra QEMU arguments, e.g. QEMU_EXTRA="-device ramfb" to give the firmware a
# GOP framebuffer for config.txt's boot-logo.  Word-split on whitespace.
read -r -a EXTRA_ARGS <<< "${QEMU_EXTRA:-}"
# Guest-error logging is off by default: it writes one line per guest error and
# is pure overhead for a CPU-bound TCG boot.  GUEST_ERRORS=1 re-enables it.
if [ "${GUEST_ERRORS:-0}" = 1 ]; then
	DEBUG_ARGS=(-d guest_errors -D "build/run/guest-$TAG.log")
else
	DEBUG_ARGS=()
fi
# PCI slot assignment is explicit so the INTx lines are deterministic.  QEMU
# virt's gpex aliases slot 4+ back onto line (slot % 4) (interrupt-map-mask
# keeps only the low two device-number bits), and Gatehouse teaches the
# guest's resolver the same fold (patch.c, driven by /arm-io/pcie's
# interrupt-line-count from build_adt.py).
#
# This guest cannot survive two devices on one INTx line: whichever pair
# shares stalls the boot (two inputs stall at PCI configuration, an input and
# the NIC stall network init, and even the two disks stall).  So with four or
# fewer functions every device gets its own line:
#
#   slot 1 -> line 1   boot ESP disk (UEFI + Gatehouse reader)
#   slot 2 -> line 2   NIC
#   slot 3 -> line 3   virtio-tablet and/or virtio-keyboard
#   slot 4 -> line 0   root volume
#
# With two inputs that is five functions and four lines, and no arrangement
# fits: keyboard support therefore needs a real per-device vector (the GICv2m
# MSI frame), not INTx.  INPUT=both is left wired for that work.
#
# Input devices.  The guest's own AppleVirtIOInput driver classifies a
# virtio-input device from its capabilities: EV_ABS with ABS_X/ABS_Y is a
# "Trackpad", EV_REL a "Mouse", EV_KEY a "Keyboard".  So virtio-tablet is the
# absolute pointer and virtio-keyboard the keyboard.  INPUT selects which are
# attached (tablet, keyboard, both, none, usb) for bring-up experiments.
case "${INPUT:-both}" in
	tablet)   INPUT_ARGS=(-device "virtio-tablet-pci,disable-legacy=on,addr=0x3")
		  ROOT_SLOT=0x4 ;;
	mouse)    INPUT_ARGS=(-device "virtio-mouse-pci,disable-legacy=on,addr=0x3")
		  ROOT_SLOT=0x4 ;;
	keyboard) INPUT_ARGS=(-device "virtio-keyboard-pci,disable-legacy=on,addr=0x3")
		  ROOT_SLOT=0x4 ;;
	both)     INPUT_ARGS=(-device "virtio-tablet-pci,disable-legacy=on,addr=0x3"
			      -device "virtio-keyboard-pci,disable-legacy=on,addr=0x4")
		  ROOT_SLOT=0x5 ;;
	usb)      INPUT_ARGS=(-device "qemu-xhci,id=xhci,addr=0x3"
			      -device usb-tablet,bus=xhci.0
			      -device usb-kbd,bus=xhci.0)
		  ROOT_SLOT=0x4 ;;
	none)     INPUT_ARGS=()
		  ROOT_SLOT=0x4 ;;
	*)        INPUT_ARGS=(-device "virtio-tablet-pci,disable-legacy=on,addr=0x3"
			      -device "virtio-keyboard-pci,disable-legacy=on,addr=0x4")
		  ROOT_SLOT=0x5 ;;
esac
DISK_ARGS=(
	-drive "if=none,id=hd0,format=raw,file=$ROOT/build/esp.img"
	-device "virtio-blk-pci,drive=hd0,disable-legacy=on,addr=0x1"
	-drive "if=none,id=rootvol,format=$ROOTFMT,file=$ROOTIMG,cache=unsafe"
	-device "virtio-blk-pci,drive=rootvol,disable-legacy=on,addr=$ROOT_SLOT"
)
# NIC: QEMU's automatic default NIC lands in slot 1, which would collide with
# the ESP disk there, so add it explicitly in slot 2 instead.  NIC=none
# disables it (bring-up only).
case "${NIC:-user}" in
	none) NIC_ARGS=(-nic none) ;;
	*)    NIC_ARGS=(-netdev "user,id=net0"
			-device "virtio-net-pci,netdev=net0,addr=0x2") ;;
esac
qemu-system-aarch64 \
	-accel "tcg,thread=multi,tb-size=$TB_SIZE" \
	-M "virt,gic-version=3,virtualization=on,highmem-ecam=off,msi=gicv2m,memory-backend=lantern_ram" \
	-object "memory-backend-file,id=lantern_ram,size=$MEM,mem-path=$SHM_FILE,share=on" \
	-cpu "max,sve=off,sme=off,pauth-impdef=on" \
	-m "$MEM" \
	-smp "$CPUS" \
	-bios /usr/share/edk2/aarch64/QEMU_EFI.fd \
	"${DISK_ARGS[@]}" \
	"${INPUT_ARGS[@]}" \
	"${NIC_ARGS[@]}" \
	-display none \
	"${SERIAL_ARGS[@]}" \
	"${DEBUG_ARGS[@]}" \
	-monitor "unix:$MON,server,nowait" \
	-qmp "unix:$QMP,server=on,wait=off" \
	"${EXTRA_ARGS[@]}" \
	>"$QLOG" 2>&1 &

QPID=$!
echo "QEMU pid $QPID, lantern-host pid $LANTERN_PID"
echo "$QPID" > build/run/qemu.pid
echo "$LANTERN_PID" > build/run/lantern.pid

# Pin each TCG vCPU thread to a distinct core.  A busy host otherwise migrates
# the vCPUs across cores and they fight over the translation cache.  On hosts
# whose first $CPUS logical CPUs are distinct physical cores this gives each
# vCPU its own core; PIN=0 disables it, PIN_OFFSET shifts the first core.
if [ "${PIN:-1}" = 1 ]; then
	off=${PIN_OFFSET:-0}
	i=0
	pinned=""
	# QEMU creates the vCPU threads just after launch; retry until they appear.
	for _try in $(seq 1 40); do
		for t in /proc/$QPID/task/*; do
			comm=$(cat "$t/comm" 2>/dev/null)
			case "$comm" in
				"CPU "*)
					tid=$(basename "$t")
					case " $pinned " in *" $tid "*) continue ;; esac
					if taskset -pc "$((off + i))" "$tid" >/dev/null 2>&1; then
						pinned="$pinned $tid"; i=$((i + 1))
					fi ;;
			esac
		done
		[ "$i" -ge "$CPUS" ] && break
		sleep 0.25
	done
	[ "$i" -gt 0 ] && echo "pinned $i vCPU thread(s) to cores $off..$((off + i - 1))"
fi

wait $QPID