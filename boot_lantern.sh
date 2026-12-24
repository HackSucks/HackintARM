#!/bin/bash
# Lantern boot harness.  Boots the ESP through EDK2 into Gatehouse/XNU and the
# co-located lantern-service (docs/two-guest.md) by default: no extra vCPU, no
# pinning, and no host process.
#
# Environment:
#   ROOTIMG   guest root disk (default /mnt/windows2/combined_lss2.img)
#   ROOTFMT   qcow2|raw (default raw)
#   MEM       guest RAM (default 6G)
#   RAMFILE   backing file for guest RAM (default /tmp/lantern.shm, tmpfs);
#             point this at a real disk for MEM above the host's free RAM
#   CPUS      vCPU count; the ADT is regenerated to match (default 4)
#   TB_SIZE   TCG translation cache in MiB (default 2048)
#   SVC       1 = boot the co-located service (default), 0 = XNU only
#   OCC       1 = time-share the service under overcommit (default)
#   HOST      1 = legacy diagnostic: start standalone lantern-host (default 0;
#                 the co-located service is the supported path)
#   MODE      WxH display mode (default 1280x720, cheap under TCG).  Sets the
#             virtio-gpu's size and tells the service to use it; on a board the
#             service follows the panel's preferred mode instead.
#   INPUT     usb (default), tablet, mouse, keyboard, both or none
#   CONFIG    optional config.txt to install on the ESP for this boot
#   QEMU_EXTRA  extra QEMU arguments (the harness already adds the one display)
#   MON       QEMU monitor socket (default /tmp/qmon.sock)
#   TAG       log tag (default timestamp)
#   MACHINE   machine id under machines/ (default qemu-virt); its [boot]
#             section supplies -M, -cpu and the service earlycon
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

# The machine this boot describes.  Everything machine-specific -- QEMU's -M
# and -cpu, the ADT builder's machine, the service's earlycon -- comes from
# machines/<MACHINE>/machine.toml instead of being hard-coded here.  A board's
# own front-end replaces this script.
MACHINE=${MACHINE:-qemu-virt}
boot_field() { python3 "$ROOT/machines/boot.py" --machine "$MACHINE" "$1"; }
if [ -z "${QEMU_MACHINE:-}" ]; then QEMU_MACHINE=$(boot_field qemu-machine) || exit 1; fi
if [ -z "${QEMU_CPU:-}" ]; then QEMU_CPU=$(boot_field qemu-cpu) || exit 1; fi
if [ -z "${EARLYCON:-}" ]; then EARLYCON=$(boot_field earlycon) || exit 1; fi

# lantern-host opens its display window through SDL.  Without a display in its
# environment ("No available video device") no window opens and the library
# never draws the guest's frames (host presents stay 0).  Fill in the host's
# Wayland/Xwayland from the running session only when the caller has none.
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/1000}
export WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-wayland-1}
export DISPLAY=${DISPLAY:-:0}

# EDK2 AAVMF firmware.  Debian/Ubuntu installs it under either the edk2 or the
# AAVMF name depending on the package; accept both.
FW_CODE=${FW_CODE:-/usr/share/edk2/aarch64/QEMU_EFI.fd}
if [ ! -f "$FW_CODE" ]; then
	for f in /usr/share/AAVMF/AAVMF_CODE.fd /usr/share/qemu-efi-aarch64/QEMU_EFI.fd; do
		[ -f "$f" ] && { FW_CODE=$f; break; }
	done
fi

ROOTIMG=${ROOTIMG:-/mnt/windows2/combined_lss2.img}
ROOTFMT=${ROOTFMT:-raw}
MEM=${MEM:-6G}
# vCPUs.  Four is the sweet spot for TCG: enough to parallelise daemon
# bring-up, not so many that the single-threaded OOBE render contends.  The
# ADT is regenerated to match, so any count up to 8 works.
CPUS=${CPUS:-4}
# Co-located service guest (docs/two-guest.md).  SVC=1 boots the mini-Linux
# service as a second EL1 guest under Gatehouse; the service files (kernel,
# initramfs, device tree) are installed onto the ESP for the boot.  SVC=0 is
# the plain XNU-only boot.
SVC=${SVC:-1}
# OCC=1 (default) runs the service under the overcommit scheduler: it is not a
# core of its own but a vCPU Gatehouse time-shares with XNU on core 0, so the
# machine needs no extra vCPU and the service's device tree names cpu@0.
# OCC=0 falls back to the dedicated-core bring-up path, needing one extra vCPU.
OCC=${OCC:-1}
# HOST=0 (default) leaves Lantern's mailbox to the co-located service, so no
# host process runs.  HOST=1 starts lantern-host instead; decided before the
# service DTB is built because the service learns to consume from its kernel
# command line.
HOST=${HOST:-0}
# Display mode.  The service picks its scanout from what the display offers
# (lantern_mode=WxH wins if present), so the one place a resolution is chosen
# on QEMU is the virtio-gpu below.
MODE=${MODE:-1280x720}
if [[ "$MODE" =~ ^([0-9]+)x([0-9]+)$ ]]; then
	XRES=${BASH_REMATCH[1]}; YRES=${BASH_REMATCH[2]}
	if [ "$XRES" -lt 320 ] || [ "$YRES" -lt 200 ]; then
		echo "MODE must be at least 320x200, got '$MODE'" >&2; exit 1
	fi
else
	echo "MODE must be WxH (for example 1280x720), got '$MODE'" >&2; exit 1
fi
[ -s "$ROOT/build/esp.img" ] || {
	echo "boot_lantern: build/esp.img missing; run the build stage first" >&2; exit 1
}
[ -s "${ROOTIMG:-/mnt/windows2/combined_lss2.img}" ] || {
	echo "boot_lantern: ROOTIMG not found: ${ROOTIMG:-/mnt/windows2/combined_lss2.img}" >&2; exit 1
}
[ -f "$FW_CODE" ] || {
	echo "boot_lantern: EDK2 AAVMF firmware not found (tried FW_CODE and common paths); install qemu-efi-aarch64 or set FW_CODE=" >&2; exit 1
}
command -v qemu-system-aarch64 >/dev/null 2>&1 || {
	echo "boot_lantern: qemu-system-aarch64 not found; install QEMU" >&2; exit 1
}
# Falling back to an XNU-only boot when the service has not been built keeps a
# plain macOS boot working; the service is the honest default once it exists.
SERVICE_TARGET=${SERVICE_TARGET:-$MACHINE}
SVC_INITRAMFS="$ROOT/build/service/out/$SERVICE_TARGET/initramfs.cpio.gz"
if [ ! -s "$SVC_INITRAMFS" ] && [ "$SERVICE_TARGET" != qemu-virt ] && \
   [ -s "$ROOT/build/service/out/qemu-virt/initramfs.cpio.gz" ]; then
	SVC_INITRAMFS="$ROOT/build/service/out/qemu-virt/initramfs.cpio.gz"
fi
if [ "${SVC}" = 1 ] && { [ ! -s "$ROOT/build/service/kernel/qemu-virt/Image" ] || \
                         [ ! -s "$SVC_INITRAMFS" ]; }; then
	echo "service: not built; booting XNU only" >&2
	echo "service: build it with: make -C service kernel && make -C service" >&2
	SVC=0
fi
if [ "${OCC}" = 1 ] && [ "${SVC}" = 1 ]; then
	SVC_CPU=0
	TOTAL_CPUS=$CPUS
else
	SVC_CPU=$CPUS
	TOTAL_CPUS=$((CPUS + SVC))
fi
# TCG translation cache, in MiB.  The stock 1 GiB fills and flushes repeatedly
# during a macOS boot; a larger cache trades host RAM for far fewer flushes.
TB_SIZE=${TB_SIZE:-2048}
MON=${MON:-/tmp/qmon.sock}
# QMP socket for input injection (lantern-host forwards the window's pointer
# and keys into the guest's USB tablet/keyboard).
QMP=${QMP:-/tmp/qmp.sock}
# QEMU display backend.  SDL, not GTK: GTK has input problems on the dev host.
# `none` runs headless and still drives the service's virtio-gpu scanout (grab
# it with QMP screendump), which is what an automated check uses.
DISPLAY_MODE=${DISPLAY_MODE:-sdl}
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
	mkdir -p build/run
	python3 "$ROOT/gatehouse/dt/build_adt.py" \
		-o "$ROOT/build/run/gatehouse.adt" \
		--machine "$MACHINE" \
		--cpus "$CPUS" --gsrp syscfg --root "$ROOTIMG" \
		${ADT_MODEL:+--model "$ADT_MODEL"} \
		${ADT_CHIP:+--soc-name "$ADT_CHIP"} \
		${ADT_SERIAL:+--serial "$ADT_SERIAL"} >/dev/null || {
		echo "boot_lantern: could not build the device tree" >&2; exit 1
	}
	mcopy -o -i "$ROOT/build/esp.img" \
		"$ROOT/build/run/gatehouse.adt" \
		::/gatehouse/gatehouse.adt >/dev/null 2>&1 || {
		echo "boot_lantern: could not install gatehouse.adt on the ESP" >&2; exit 1
	}
fi

# Optional boot configuration: CONFIG=/path/to/config.txt installs that file
# as \gatehouse\config.txt for this boot (boot args, boot log, logo, serial and
# debug flags -- see gatehouse/config.txt).  Without CONFIG the ESP keeps
# whatever config.txt it already carries.
if [ -n "${CONFIG:-}" ]; then
	[ -f "$CONFIG" ] || { echo "boot_lantern: CONFIG not found: $CONFIG" >&2; exit 1; }
	mcopy -o -i "$ROOT/build/esp.img" "$CONFIG" ::/gatehouse/config.txt \
		>/dev/null 2>&1 || {
		echo "boot_lantern: could not install config.txt on the ESP" >&2; exit 1
	}
fi

mkdir -p build/run

# Co-located service guest: install its kernel, initramfs and device tree onto
# the ESP, and turn it on in the boot config.  The device tree is QEMU's own
# machine tree narrowed to the service's core (see
# gatehouse/dt/build_service_dtb.py); the loader patches its RAM window.
if [ "${SVC}" = 1 ]; then
	SK=$ROOT/build/service/kernel/qemu-virt/Image
	SI=$SVC_INITRAMFS
	if [ ! -s "$SK" ] || [ ! -s "$SI" ]; then
		echo "service: $SK or $SI missing; run: make -C service kernel && make -C service" >&2
		exit 1
	fi
	# `service=1` without editing the user's config file.
	CFG_IN=${CONFIG:-$ROOT/gatehouse/config.txt}
	CFG_TMP=$ROOT/build/run/config-service.txt
	{ grep -viE '^[[:space:]]*(service|overcommit)[[:space:]]*=' "$CFG_IN" 2>/dev/null || true; } > "$CFG_TMP"
	echo "service=1" >> "$CFG_TMP"
	[ "${OCC}" = 1 ] && echo "overcommit=1" >> "$CFG_TMP"
	SVC_EXTRA=""
	[ "$HOST" = 0 ] && SVC_EXTRA=" lantern_mailbox=1"
	[ -n "${SVCBOOTARGS:-}" ] && SVC_EXTRA=" $SVCBOOTARGS"
	SVC_EXTRA="$SVC_EXTRA lantern_mode=$MODE"
	mcopy -o -i "$ROOT/build/esp.img" "$CFG_TMP" ::/gatehouse/config.txt \
		>/dev/null 2>&1 || { echo "service: ESP too small for the config" >&2; exit 1; }
	# QEMU's machine tree for this exact machine (-S: dump and stop).
	DUMP=$ROOT/build/run/machine.dtb
	rm -f "$DUMP"
	timeout 10 qemu-system-aarch64 \
		-M "$QEMU_MACHINE,dumpdtb=$DUMP" \
		-accel tcg -cpu "$QEMU_CPU" -m "$MEM" \
		-smp "$TOTAL_CPUS" -display none -S >/dev/null 2>&1 || true
	if [ ! -s "$DUMP" ]; then
		echo "service: could not dump QEMU's machine tree" >&2
		exit 1
	fi
	python3 "$ROOT/gatehouse/dt/build_service_dtb.py" --in "$DUMP" \
		--out "$ROOT/build/run/service.dtb" --cpu "$SVC_CPU" \
		--bootargs "console=ttyAMA0,115200 earlycon=$EARLYCON rdinit=/init loglevel=7$SVC_EXTRA" >/dev/null
	mcopy -o -i "$ROOT/build/esp.img" "$SK" ::/gatehouse/service-kernel \
		>/dev/null 2>&1 || { echo "service: ESP too small for service-kernel" >&2; exit 1; }
	mcopy -o -i "$ROOT/build/esp.img" "$SI" ::/gatehouse/service-initramfs \
		>/dev/null 2>&1 || { echo "service: ESP too small for service-initramfs (enlarge it)" >&2; exit 1; }
	mcopy -o -i "$ROOT/build/esp.img" "$ROOT/build/run/service.dtb" ::/gatehouse/service.dtb \
		>/dev/null 2>&1 || { echo "service: ESP too small for service.dtb" >&2; exit 1; }
	# Gatehouse injects every \gatehouse\*.kext, so stage the ones the service
	# path needs: HackintARMFixup (already on the ESP) and Stevedore, the kext
	# that schedules the service on XNU's own cores over the GH_SVC_HVC.
	for k in "$ROOT"/kexts/*.kext; do
		[ -f "$k" ] || continue
		mcopy -o -i "$ROOT/build/esp.img" "$k" \
			::/gatehouse/"$(basename "$k")" >/dev/null 2>&1 || \
			{ echo "service: ESP too small for $(basename "$k")" >&2; exit 1; }
	done
	echo "service: $([ "${OCC}" = 1 ] && echo "overcommit on core 0" || echo "core $SVC_CPU"), kernel $(stat -c %s "$SK") bytes, initramfs $(stat -c %s "$SI") bytes"
fi

QLOG=build/run/qemu-$TAG.log
LLOG=build/run/lantern-$TAG.log
SLOG=build/run/serial-$TAG.log
ln -sf "qemu-$TAG.log" build/run/qemu-latest.log
ln -sf "lantern-$TAG.log" build/run/lantern-latest.log
ln -sf "serial-$TAG.log" build/run/serial-latest.log

# Stop only a previous instance launched by this tree (recorded in
# build/run/*.pid), never an unrelated QEMU/Lantern the user is running.
stop_recorded() { # stop_recorded PIDFILE COMM MATCH
	local pidfile=$1 comm=$2 match=$3 pid cmdline
	[ -f "$pidfile" ] || return 0
	pid=$(cat "$pidfile" 2>/dev/null || true)
	case "$pid" in ''|*[!0-9]*) rm -f "$pidfile"; return 0 ;; esac
	[ "$pid" != "$$" ] || return 0
	if [ -r "/proc/$pid/comm" ] && [ "$(cat "/proc/$pid/comm" 2>/dev/null)" = "$comm" ]; then
		cmdline=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null || true)
		case "$cmdline" in
			*"$match"*) kill -9 "$pid" 2>/dev/null || true; sleep 1 ;;
		esac
	fi
	rm -f "$pidfile"
}
stop_recorded "$ROOT/build/run/lantern.pid" lantern-host "$ROOT/lantern/host/lantern-host"
stop_recorded "$ROOT/build/run/qemu.pid" qemu-system-aar "$ROOT/build/esp.img"

SHM_FILE=${RAMFILE:-/tmp/lantern.shm}
rm -f "$SHM_FILE"
truncate -s "$MEM" "$SHM_FILE"

# The xART seed is the guest keystore's persistent blob -- losing it means the
# root volume cannot be unlocked until the guest mints a new one (which it can
# only do on a boot that reaches the save).  Keep it OFF tmpfs: a reboot must
# not wipe it.  Override with XART_STATE=...; the default lives in build/.
XART_STATE=${XART_STATE:-$ROOT/build/xart.state}
mkdir -p "$(dirname "$XART_STATE")"
export LANTERN_XART_STATE="$XART_STATE"

echo "Starting lantern-host (log: $LLOG)"
# HOST=0 leaves the Lantern mailbox to the co-located service: the service
# maps it via /dev/mem and drives the PVG itself.  HOST=1 uses lantern-host.
if [ "$HOST" = 1 ]; then
	echo "warning: HOST=1 (standalone lantern-host) is a legacy diagnostic path;" >&2
	echo "         the supported path is the co-located service (HOST=0, the default)." >&2
	export LD_LIBRARY_PATH="$ROOT/build/reims-dist-2/lib:${LD_LIBRARY_PATH:-}"
	QMP_SOCK="$QMP" $ROOT/lantern/host/lantern-host "$SHM_FILE" \
		>"$LLOG" 2>&1 &
	LANTERN_PID=$!
else
	echo "lantern-host disabled (HOST=0); the service consumes the mailbox"
	: > "$LLOG"
	LANTERN_PID=0
fi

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
# Extra QEMU arguments, word-split on whitespace.  The single virtio-gpu
# display is part of the normal command line below; QEMU_EXTRA is for
# diagnostics, not for adding another display device.
read -r -a EXTRA_ARGS <<< "${QEMU_EXTRA:-}"
# Guest-error logging is off by default: it writes one line per guest error and
# is pure overhead for a CPU-bound TCG boot.  GUEST_ERRORS=1 re-enables it.
if [ -n "${QDEBUG:-}" ]; then
	DEBUG_ARGS=(-d "$QDEBUG" -D "build/run/debug-$TAG.log")
elif [ "${GUEST_ERRORS:-0}" = 1 ]; then
	DEBUG_ARGS=(-d guest_errors -D "build/run/guest-$TAG.log")
else
	DEBUG_ARGS=()
fi
# GDBSTUB=1 exposes QEMU's gdbstub on :1234 (for live inspection).
[ "${GDBSTUB:-0}" = 1 ] && DEBUG_ARGS+=(-s -S)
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
# absolute pointer and virtio-keyboard the keyboard.
#
# The default is the USB path, not virtio: it is the one shape that also
# works on bare metal, where there is no virtio-input and the guest has to see
# the pointer and the keyboard as USB HID devices.  `qemu-xhci` plus
# `usb-tablet` and `usb-kbd` gives macOS exactly that, and it is a single PCIe
# function, so it fits the one INTx line the layout above allows.  INPUT selects
# the shape (usb, tablet, keyboard, both, mouse, none) for bring-up experiments.
case "${INPUT:-usb}" in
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
# One display for the whole machine.  EDK2's VirtioGpuDxe puts the UEFI
# console and Gatehouse's splash on this scanout; Gatehouse then publishes the
# same framebuffer in boot_args.Video and in the service's /chosen, so XNU's
# early boot graphics and the service's reims frames are all drawn into the
# same virtio-gpu resource.  There is deliberately no ramfb: a second display
# device would give QEMU a second window and hand the firmware a different
# framebuffer than the one the guest later uses.
# The display is virtio-gpu on virtio-mmio, not PCIe.  XNU has no
# virtio-mmio device tree node and never touches this device, so its PCIe
# enumeration cannot reset the scanout; the service's Linux virtio-gpu driver
# owns it after handoff and QEMU has exactly one display window.  QEMU's
# virtio-mmio default is the legacy transport, which modern kernels reject,
# so force version 2.
case "${GPU:-mmio}" in
	mmio) GPU_ARGS=(-global virtio-mmio.force-legacy=false
	                -device "virtio-gpu-device,xres=$XRES,yres=$YRES") ;;
	pci)  GPU_ARGS=(-device "virtio-gpu-pci,disable-legacy=on,xres=$XRES,yres=$YRES,addr=0x5") ;;
	none) GPU_ARGS=() ;;
	*)    GPU_ARGS=(-global virtio-mmio.force-legacy=false
	                -device "virtio-gpu-device,xres=$XRES,yres=$YRES") ;;
esac
# The service guest still needs its virtio-mmio xART disk.  QEMU's
# virtio-mmio defaults to the *legacy* (version 1) transport, which a kernel
# without CONFIG_VIRTIO_MMIO_LEGACY silently rejects (-ENODEV), so force the
# modern (version 2) transport.  The GPU is on virtio-mmio and is not in XNU's
# device tree, so only the service's Linux driver owns it; Gatehouse owns the
# scanout.
if [ "${SVC}" = 1 ]; then
	SVC_ARGS=()
	# Durable xART keystore backing: a small raw image on virtio-mmio that
	# the service reads and rewrites (header + partition-1 blob, no
	# filesystem).  It must live on a real disk, not tmpfs, or a reboot
	# loses the seed and the root volume cannot unlock.
	XART_DEV=${XART_DEV:-$ROOT/build/xart.img}
	mkdir -p "$(dirname "$XART_DEV")"
	[ -s "$XART_DEV" ] || truncate -s 256K "$XART_DEV"
	SVC_ARGS+=(-drive "if=none,id=xartdev,format=raw,file=$XART_DEV"
	           -device "virtio-blk-device,drive=xartdev")
else
	SVC_ARGS=()
fi
qemu-system-aarch64 \
	-accel "tcg,thread=multi,tb-size=$TB_SIZE" \
	-M "$QEMU_MACHINE,memory-backend=lantern_ram" \
	-object "memory-backend-file,id=lantern_ram,size=$MEM,mem-path=$SHM_FILE,share=on" \
	-cpu "$QEMU_CPU" \
	-m "$MEM" \
	-smp "$TOTAL_CPUS" \
	-boot order= \
	-bios "$FW_CODE" \
	"${GPU_ARGS[@]}" \
	"${DISK_ARGS[@]}" \
	"${INPUT_ARGS[@]}" \
	"${NIC_ARGS[@]}" \
	"${SVC_ARGS[@]}" \
	-display "$DISPLAY_MODE" \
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

wait $QPID