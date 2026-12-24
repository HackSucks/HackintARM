#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# assemble.sh WORK -- build the combined APFS disk and (by default) the ESP.
#
# Inputs (environment, after prepare.sh):
#   OUT        output image (default build/bnr/combined.img)
#   SIZE       APFS container size in bytes (default 40 GiB)
#   DATA_SRC   existing combined image whose Data volume is preserved (optional)
#   QUIET_OOBE 1 (default) or 0
#   MACHINE    machine id under machines/ (default qemu-virt); Gatehouse, the
#              ADT and the ESP are built for that one machine
#   CPUS       CPU count for the generated ADT template (default: the machine
#              description's cpus; on a board Gatehouse discovers the real
#              count/topology from firmware and config.txt cpus= can override)
#   BUILD_ESP  1 (default) or 0
#   LD         Mach-O linker (default: build/cctools/bin/aarch64-apple-darwin-ld
#              when built, else aarch64-apple-darwin-ld on PATH)
#
# The disk image and ESP are written to temporary files and renamed into place
# only after success, so an interrupted build leaves the previous working
# outputs intact.  If the image inputs have not changed since the last
# successful run, the APFS image is reused and only the ESP is rebuilt.

set -euo pipefail

WORK=${1:?usage: assemble.sh WORK}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
export GOTMPDIR=${GOTMPDIR:-$WORK/.gotmp}
export GOCACHE=${GOCACHE:-$WORK/.gocache}
mkdir -p "$GOTMPDIR" "$GOCACHE"

die() { echo "assemble: $*" >&2; exit 1; }

if [ ! -f "$WORK/members.env" ]; then
	die "$WORK/members.env missing (run prepare first)"
fi
# shellcheck disable=SC1090
. "$WORK/members.env"

OUT=${OUT:-build/bnr/combined.img}
SIZE=${SIZE:-42949672960}
DATA_SRC=${DATA_SRC:-}
QUIET_OOBE=${QUIET_OOBE:-1}
MACHINE=${MACHINE:-qemu-virt}
CPUS=${CPUS:-}
BUILD_ESP=${BUILD_ESP:-1}
MACHINE_KIND=$(python3 -c 'import sys; sys.path.insert(0, "machines"); import machine; print(machine.load(sys.argv[1]).kind)' "$MACHINE") || \
	die "cannot load machine description: $MACHINE"

SYSTEMOS=${SYSTEMOS_IMG:-$WORK/systemos.dmg}
APPOS=${APPOS_IMG:-$WORK/appos.dmg}
DYLD=${DYLD:-$WORK/dyld}
LSS=${LSS:-$WORK/lss.dylib}

[ -s "$WORK/root.dmg" ] || die "$WORK/root.dmg missing"
[ -s "$WORK/isc.img" ] || die "$WORK/isc.img missing"
if [ -n "$DATA_SRC" ] && [ ! -s "$DATA_SRC" ]; then
	die "DATA_SRC not found: $DATA_SRC"
fi

PART_IMAGE=""
PART_ESP=""
cleanup() {
	[ -n "$PART_IMAGE" ] && rm -f -- "$PART_IMAGE" 2>/dev/null || true
	[ -n "$PART_ESP" ] && rm -f -- "$PART_ESP" 2>/dev/null || true
}
trap cleanup EXIT

# Check the ESP inputs before the expensive disk-image write.
if [ "$BUILD_ESP" = 1 ]; then
	KERNEL_KC=${KERNEL_KC:-$WORK/kernel.kc}
	[ -s "$KERNEL_KC" ] || KERNEL_KC=kernel/kernelcache.release.vma2.kc
	if [ ! -s "$KERNEL_KC" ]; then
		die "no kernel collection found (checked $WORK/kernel.kc and kernel/); the IPSW step must produce $WORK/kernel.kc before the ESP can be built"
	fi
	if [ -z "${LD:-}" ]; then
		if [ -x "$ROOT/build/cctools/bin/aarch64-apple-darwin-ld" ]; then
			LD="$ROOT/build/cctools/bin/aarch64-apple-darwin-ld"
		else
			LD=aarch64-apple-darwin-ld
		fi
	fi
	if ! command -v "$LD" >/dev/null 2>&1; then
		die "'$LD' not found; run tools/bnr/build-cctools.sh (or ./buildnrun run deps), or set LD="
	fi
	for tool in mcopy mkfs.vfat python3; do
		command -v "$tool" >/dev/null 2>&1 || \
			die "missing '$tool' (needed to build the ESP; run ./buildnrun check)"
	done
	export LD
fi

echo "== build mkcombined =="
(cd tools/mkcombined && go build -o mkcombined .)

# Build the ESP's binaries before the expensive APFS image write, so a compile
# or linker error does not cost a full disk-image pass.
if [ "$BUILD_ESP" = 1 ]; then
	echo "== build injected kexts =="
	for b in "$ROOT"/kexts/*/build.sh; do
		[ -x "$b" ] || continue
		KC="$KERNEL_KC" LD="$LD" "$b"
	done
	echo "== build Gatehouse for $MACHINE =="
	make -C gatehouse MACHINE="$MACHINE"
	# A physical board carries the co-located service on its ESP; build the
	# target's mini Linux, initramfs and Vulkan ICD now.  qemu-virt's service
	# is built by the deps stage and copied onto the ESP by boot_lantern.sh.
	if [ "$MACHINE_KIND" = board ]; then
		echo "== build service for $MACHINE =="
		make -C service TARGET="$MACHINE" kernel
		make -C service TARGET="$MACHINE"
	fi
fi

image_fingerprint() {
	{
		printf 'v3 OUT=%s SIZE=%s DATA_SRC=%s QUIET_OOBE=%s\n' \
			"$OUT" "$SIZE" "$DATA_SRC" "$QUIET_OOBE"
		local f
		for f in "$WORK/root.dmg" "$WORK/isc.img" "$SYSTEMOS" "$APPOS" \
			"$LSS"; do
			if [ -e "$f" ]; then
				stat -c '%n %s %y' "$f"
			else
				printf '%s missing\n' "$f"
			fi
		done
		for f in "$ROOT/mkimage.sh" "$ROOT/tools/mkcombined/mkcombined"; do
			if [ -f "$f" ]; then
				sha256sum "$f"
			else
				printf '%s missing\n' "$f"
			fi
		done
		if [ -d "$DYLD" ]; then
			find "$DYLD" -type f -printf '%P %s %T@\n' | LC_ALL=C sort | sha256sum
		else
			printf 'dyld missing\n'
		fi
		if [ -d "$ROOT/tools/quiet-oobe" ]; then
			find "$ROOT/tools/quiet-oobe" -type f -print0 | LC_ALL=C sort -z | \
				xargs -0 sha256sum
		fi
		if [ -n "$DATA_SRC" ] && [ -e "$DATA_SRC" ]; then
			stat -c '%n %s %y' "$DATA_SRC"
		fi
	} | sha256sum | awk '{print $1}'
}

image_stamp="$WORK/assemble-image.stamp"
fp=$(image_fingerprint)
cur_stat=""
[ -s "$OUT" ] && cur_stat=$(stat -c '%s %y' "$OUT" 2>/dev/null || true)
stamp_fp=""
stamp_stat=""
if [ -f "$image_stamp" ]; then
	stamp_fp=$(sed -n '1p' "$image_stamp")
	stamp_stat=$(sed -n '2p' "$image_stamp")
fi

if [ -s "$OUT" ] && [ "$stamp_fp" = "$fp" ] && [ "$stamp_stat" = "$cur_stat" ]; then
	echo "== reuse $OUT (inputs unchanged) =="
else
	mkdir -p "$(dirname "$OUT")"
	PART_IMAGE="$OUT.part"
	rm -f -- "$PART_IMAGE"
	echo "== write $OUT =="
	SRC="$WORK/root.dmg" \
	ISC="$WORK/isc.img" \
	OUT="$PART_IMAGE" SIZE="$SIZE" DATA_SRC="$DATA_SRC" QUIET_OOBE="$QUIET_OOBE" \
	SYSTEMOS="$SYSTEMOS" APPOS="$APPOS" DYLD="$DYLD" LSS="$LSS" \
	./mkimage.sh
	[ -s "$PART_IMAGE" ] || die "mkimage did not produce $OUT"
	mv -f -- "$PART_IMAGE" "$OUT"
	PART_IMAGE=""
	printf '%s\n%s\n' "$fp" "$(stat -c '%s %y' "$OUT")" > "$image_stamp.part"
	mv -f -- "$image_stamp.part" "$image_stamp"
fi

if [ "$BUILD_ESP" != 1 ]; then
	mkdir -p "$ROOT/build/bnr"
	printf '%s\n' "$MACHINE" > "$ROOT/build/bnr/machine.part"
	mv -f "$ROOT/build/bnr/machine.part" "$ROOT/build/bnr/machine"
	printf '%s\n' "$OUT" > "$ROOT/build/bnr/out.part"
	mv -f "$ROOT/build/bnr/out.part" "$ROOT/build/bnr/out"
	echo "assemble: image done (ESP skipped)"
	exit 0
fi

echo "== build Gatehouse and the ESP for $MACHINE =="
ESP_DIR="$ROOT/build/esp"
rm -rf "$ESP_DIR"
mkdir -p "$ESP_DIR/EFI/BOOT" "$ESP_DIR/gatehouse"
ADT_ARGS=(--machine "$MACHINE" --gsrp syscfg --root "$OUT")
[ -n "$CPUS" ] && ADT_ARGS+=(--cpus "$CPUS")
python3 gatehouse/dt/build_adt.py -o "$ESP_DIR/gatehouse/gatehouse.adt" \
	"${ADT_ARGS[@]}"
cp gatehouse/BOOTAA64.EFI "$ESP_DIR/EFI/BOOT/BOOTAA64.EFI"
cp gatehouse/BOOTAA64.EFI "$ESP_DIR/gatehouse/BOOTAA64.EFI"
if [ "$MACHINE_KIND" = board ]; then
	# Board boot is standalone: stage the service files on the ESP and turn
	# the co-located service on in the boot config (the QEMU harness normally
	# does this at boot time).  A board-specific service.dtb is optional at
	# build time and can be supplied with SERVICE_DTB=...; without it
	# Gatehouse logs the missing DTB and boots XNU alone.
	SVC_KERNEL="$ROOT/build/service/kernel/$MACHINE/Image"
	SVC_INITRD="$ROOT/build/service/out/$MACHINE/initramfs.cpio.gz"
	[ -s "$SVC_KERNEL" ] || die "service kernel missing for $MACHINE"
	[ -s "$SVC_INITRD" ] || die "service initramfs missing for $MACHINE"
	cp "$SVC_KERNEL" "$ESP_DIR/gatehouse/service-kernel"
	cp "$SVC_INITRD" "$ESP_DIR/gatehouse/service-initramfs"
	if [ -n "${SERVICE_DTB:-}" ]; then
		[ -s "$SERVICE_DTB" ] || die "SERVICE_DTB not found: $SERVICE_DTB"
		cp "$SERVICE_DTB" "$ESP_DIR/gatehouse/service.dtb"
	fi
	{
		grep -viE '^[[:space:]]*(service|overcommit)[[:space:]]*=' \
			"$ROOT/gatehouse/config.txt" 2>/dev/null || true
		echo "service=1"
		echo "overcommit=1"
	} > "$ESP_DIR/gatehouse/config.txt"
else
	cp gatehouse/config.txt "$ESP_DIR/gatehouse/config.txt"
fi
cp "$KERNEL_KC" "$ESP_DIR/gatehouse/kernel"
PRISTINE="$KERNEL_KC" STAGED="$ESP_DIR/gatehouse/kernel" \
	python3 tools/patch_kernel.py mrs
# Gatehouse injects kexts from \gatehouse into an in-memory auxiliary kernel
# collection.  Every kext was just rebuilt against this kernel collection
# above, so stage them all; boot_lantern.sh also refreshes them at boot.
for k in "$ROOT"/kexts/*.kext; do
	if [ -s "$k" ]; then
		cp "$k" "$ESP_DIR/gatehouse/"
	fi
done
if [ -s "$WORK/trustcache.done" ]; then
	cp "$WORK/trustcache.done" "$ESP_DIR/gatehouse/trustcache"
elif [ -s "$WORK/trustcache.release.vma2" ]; then
	cp "$WORK/trustcache.release.vma2" "$ESP_DIR/gatehouse/trustcache"
elif [ -s build/trustcache.release.vma2 ]; then
	echo "assemble: $WORK/trustcache.done missing; using build/trustcache.release.vma2" >&2
	cp build/trustcache.release.vma2 "$ESP_DIR/gatehouse/trustcache"
elif [ -s kernel/trustcache.release.vma2 ]; then
	# Never silently fall back to the pristine IPSW cache: it lacks the
	# transplanted libLaunchServicesSupport and the cryptex binaries, so AMFI
	# rejects them and userspace crash-loops.  Say so loudly instead.
	echo "assemble: WARNING: no merged trust cache; the pristine IPSW cache" >&2
	echo "assemble: lacks the cryptex/libLaunchServicesSupport entries" >&2
	cp kernel/trustcache.release.vma2 "$ESP_DIR/gatehouse/trustcache"
else
	die "no trust cache found (expected $WORK/trustcache.done)"
fi

# Room for the macOS kernel *and* the co-located service's kernel+initramfs
# (docs/two-guest.md); boot_lantern.sh copies the service files in at boot.
ESP_IMG="$ROOT/build/esp.img"
PART_ESP="$ESP_IMG.part"
rm -f -- "$PART_ESP"
truncate -s 512M "$PART_ESP"
mkfs.vfat -F 32 "$PART_ESP"
mcopy -s -i "$PART_ESP" "$ESP_DIR/EFI" ::/EFI
mcopy -s -i "$PART_ESP" "$ESP_DIR/gatehouse" ::/gatehouse
mv -f -- "$PART_ESP" "$ESP_IMG"
PART_ESP=""
mkdir -p "$ROOT/build/bnr"
printf '%s\n' "$MACHINE" > "$ROOT/build/bnr/machine.part"
mv -f "$ROOT/build/bnr/machine.part" "$ROOT/build/bnr/machine"
printf '%s\n' "$OUT" > "$ROOT/build/bnr/out.part"
mv -f "$ROOT/build/bnr/out.part" "$ROOT/build/bnr/out"
echo "assemble: done ($OUT, build/esp.img)"
if [ "$MACHINE_KIND" = board ]; then
	echo "assemble: board images ready for $MACHINE; see tools/bnr/pi5-install.sh --check"
fi
