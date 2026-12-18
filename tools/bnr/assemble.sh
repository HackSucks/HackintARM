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
#   CPUS       vCPU count for the generated ADT (default 6)
#   BUILD_ESP  1 (default) or 0

set -euo pipefail

WORK=${1:?usage: assemble.sh WORK}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
export GOTMPDIR=${GOTMPDIR:-$WORK/.gotmp}
export GOCACHE=${GOCACHE:-$WORK/.gocache}
mkdir -p "$GOTMPDIR" "$GOCACHE"

if [ ! -f "$WORK/members.env" ]; then
	echo "assemble: $WORK/members.env missing (run prepare first)" >&2
	exit 1
fi
# shellcheck disable=SC1090
. "$WORK/members.env"

OUT=${OUT:-build/bnr/combined.img}
SIZE=${SIZE:-42949672960}
DATA_SRC=${DATA_SRC:-}
QUIET_OOBE=${QUIET_OOBE:-1}
MACHINE=${MACHINE:-qemu-virt}
CPUS=${CPUS:-6}
BUILD_ESP=${BUILD_ESP:-1}

SYSTEMOS=${SYSTEMOS_IMG:-$WORK/systemos.dmg}
APPOS=${APPOS_IMG:-$WORK/appos.dmg}
DYLD=${DYLD:-$WORK/dyld}
LSS=${LSS:-$WORK/lss.dylib}

[ -s "$WORK/root.dmg" ] || { echo "assemble: $WORK/root.dmg missing" >&2; exit 1; }
[ -s "$WORK/isc.img" ] || { echo "assemble: $WORK/isc.img missing" >&2; exit 1; }

# Check the ESP inputs before the expensive disk-image write.
if [ "$BUILD_ESP" = 1 ]; then
	KERNEL_KC=${KERNEL_KC:-$WORK/kernel.kc}
	[ -s "$KERNEL_KC" ] || KERNEL_KC=kernel/kernelcache.release.vma2.kc
	if [ ! -s "$KERNEL_KC" ]; then
		echo "assemble: no kernel collection found (checked $WORK/kernel.kc and kernel/)" >&2
		echo "assemble: the IPSW step must produce $WORK/kernel.kc before the ESP can be built" >&2
		exit 1
	fi
	LD=${LD:-aarch64-apple-darwin-ld}
	if ! command -v "$LD" >/dev/null 2>&1; then
		echo "assemble: '$LD' not found; the injected kexts need cctools-port's ld64" >&2
		echo "assemble: install cctools-port and put aarch64-apple-darwin-ld on PATH, or set LD=" >&2
		exit 1
	fi
fi

echo "== build mkcombined =="
(cd tools/mkcombined && go build -o mkcombined .)

echo "== write $OUT =="
SRC="$WORK/root.dmg" \
ISC="$WORK/isc.img" \
OUT="$OUT" SIZE="$SIZE" DATA_SRC="$DATA_SRC" QUIET_OOBE="$QUIET_OOBE" \
SYSTEMOS="$SYSTEMOS" APPOS="$APPOS" DYLD="$DYLD" LSS="$LSS" \
./mkimage.sh

if [ "$BUILD_ESP" != 1 ]; then
	echo "assemble: image done (ESP skipped)"
	exit 0
fi

echo "== build injected kexts =="
for b in "$ROOT"/kexts/*/build.sh; do
	[ -x "$b" ] || continue
	KC="$KERNEL_KC" "$b"
done

echo "== build Gatehouse and the ESP for $MACHINE =="
make -C gatehouse MACHINE="$MACHINE"
mkdir -p build/esp/EFI/BOOT build/esp/gatehouse
python3 gatehouse/dt/build_adt.py -o build/esp/gatehouse/gatehouse.adt \
	--machine "$MACHINE" --cpus "$CPUS" --gsrp syscfg --root "$OUT"
cp gatehouse/BOOTAA64.EFI build/esp/EFI/BOOT/BOOTAA64.EFI
cp gatehouse/BOOTAA64.EFI build/esp/gatehouse/BOOTAA64.EFI
cp gatehouse/config.txt build/esp/gatehouse/config.txt
cp "$KERNEL_KC" build/esp/gatehouse/kernel
PRISTINE="$KERNEL_KC" STAGED=build/esp/gatehouse/kernel \
	python3 tools/patch_kernel.py mrs
# Gatehouse injects kexts from \gatehouse into an in-memory auxiliary kernel
# collection.  Every kext was just rebuilt against this kernel collection
# above, so stage them all; boot_lantern.sh also refreshes them at boot.
for k in kexts/*.kext; do
	[ -s "$k" ] && cp "$k" build/esp/gatehouse/
done
if [ -s "$WORK/trustcache.done" ]; then
	cp "$WORK/trustcache.done" build/esp/gatehouse/trustcache
elif [ -s "$WORK/trustcache.release.vma2" ]; then
	cp "$WORK/trustcache.release.vma2" build/esp/gatehouse/trustcache
elif [ -s build/trustcache.release.vma2 ]; then
	echo "assemble: $WORK/trustcache.done missing; using build/trustcache.release.vma2" >&2
	cp build/trustcache.release.vma2 build/esp/gatehouse/trustcache
else
	# Never silently fall back to the pristine IPSW cache: it lacks the
	# transplanted libLaunchServicesSupport and the cryptex binaries, so AMFI
	# rejects them and userspace crash-loops.  Say so loudly instead.
	echo "assemble: WARNING: no merged trust cache; the pristine IPSW cache" >&2
	echo "assemble: lacks the cryptex/libLaunchServicesSupport entries" >&2
	cp kernel/trustcache.release.vma2 build/esp/gatehouse/trustcache
fi

rm -f build/esp.img
# Room for the macOS kernel *and* the co-located service's kernel+initramfs
# (docs/two-guest.md); boot_lantern.sh copies the service files in at boot.
truncate -s 512M build/esp.img
mkfs.vfat -F 32 build/esp.img
mcopy -s -i build/esp.img build/esp/EFI ::/EFI
mcopy -s -i build/esp.img build/esp/gatehouse ::/gatehouse
echo "assemble: done ($OUT, build/esp.img)"