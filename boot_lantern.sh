#!/bin/bash
# Lantern bring-up harness.  Boots the ESP through EDK2 into Gatehouse/XNU with
# the reims-vgpu host consumer attached.
#
# Environment:
#   ROOTIMG   guest root disk (default /mnt/windows2/combined2.qcow2)
#   ROOTFMT   qcow2|raw (default qcow2)
#   MEM       guest RAM (default 3G)
#   RAMFILE   backing file for guest RAM (default /tmp/lantern.shm, tmpfs);
#             point this at a real disk for MEM above the host's free RAM
#   CPUS      vCPU count; the ADT is regenerated to match (default 2)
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
MEM=${MEM:-3G}
# vCPUs.  Two is the known-good bring-up count; 4-6 can be faster on a big
# host (macOS boots its daemons in parallel) and the ADT is regenerated to
# match, but more vCPUs also contend harder under TCG.
CPUS=${CPUS:-2}
# TCG translation cache, in MiB.  The stock 1 GiB fills and flushes repeatedly
# during a macOS boot; a larger cache trades host RAM for far fewer flushes.
TB_SIZE=${TB_SIZE:-2048}
MON=${MON:-/tmp/qmon.sock}
TAG=${TAG:-$(date +%Y%m%d-%H%M%S)}

# Keep the device tree's CPU count in step with -smp.  /cpus and the GIC
# redistributor region must match the vCPUs QEMU actually creates, or
# AppleARMGICv3 panics "CPU count (N) is larger than redistributor count (M)".
# RAM is already dynamic (Gatehouse rewrites it at handover); the CPU count
# can be, because the ESP is a plain FAT image we can update in place.
if [ -f "$ROOT/build/esp.img" ] && [ -f "$ROOT/gatehouse/dt/build_adt.py" ]; then
	python3 "$ROOT/gatehouse/dt/build_adt.py" \
		-o "$ROOT/build/esp/gatehouse/gatehouse.adt" \
		--cpus "$CPUS" --lantern --gsrp syscfg >/dev/null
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
$ROOT/lantern/host/lantern-host "$SHM_FILE" \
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
qemu-system-aarch64 \
	-accel "tcg,thread=multi,tb-size=$TB_SIZE" \
	-M "virt,gic-version=3,virtualization=on,highmem-ecam=off,memory-backend=lantern_ram" \
	-object "memory-backend-file,id=lantern_ram,size=$MEM,mem-path=$SHM_FILE,share=on" \
	-cpu "max,sve=off,sme=off,pauth-impdef=on" \
	-m "$MEM" \
	-smp "$CPUS" \
	-bios /usr/share/edk2/aarch64/QEMU_EFI.fd \
	-drive if=none,id=hd0,format=raw,file=$ROOT/build/esp.img \
	-device virtio-blk-pci,drive=hd0,disable-legacy=on \
	-drive if=none,id=rootvol,format="$ROOTFMT",file="$ROOTIMG",cache=unsafe \
	-device virtio-blk-pci,drive=rootvol,disable-legacy=on \
	-display none \
	"${SERIAL_ARGS[@]}" \
	-d guest_errors -D "build/run/guest-$TAG.log" \
	-monitor "unix:$MON,server,nowait" \
	"${EXTRA_ARGS[@]}" \
	>"$QLOG" 2>&1 &

QPID=$!
echo "QEMU pid $QPID, lantern-host pid $LANTERN_PID"
echo "$QPID" > build/run/qemu.pid
echo "$LANTERN_PID" > build/run/lantern.pid
wait $QPID