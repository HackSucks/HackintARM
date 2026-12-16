#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# ci/test.sh - the *works* gate.
#
# What must pass for `testing` to be promoted to `main` (docs/branches.md):
# the service's mini Linux, /init and initramfs build, and the on-disk size
# gates hold for the shipping shape (without the dev-only software ICD).
# ci/build.sh must have run first (the initramfs links the reims archive it
# stages); run `ci/build.sh && ci/test.sh` to check both locally.
#
# A guest boot is the last word on "works", but it needs the Apple root image,
# which is not distributable.  The GitHub workflow therefore runs this gate on
# hosted runners and an optional self-hosted job (ci/boot-check.sh) boots the
# result where the image lives.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

JOBS="${JOBS:-$(nproc)}"
TARGET="${TARGET:-qemu-virt}"
OUT="build/service/out/$TARGET"
# The size budget is the shipping service: no lavapipe (the dev-only ICD is
# ~90 MiB).  Build it into its own tree so the bootable image keeps its ICD.
# The path is absolute because `make -C service` runs with `service/` as its
# working directory.
SHIP_OUT="$ROOT/build/service/out/$TARGET-ship"

step() { printf '\n\033[1m== %s\033[0m\n' "$*"; }

step "service mini Linux, /init and bootable initramfs"
# fetch-deps is idempotent (it checks the Linux tree and the musl sysroot
# separately), and the compile job caches only the musl sysroot, so call it
# here rather than keying off libc.a: the Linux tree may still be missing.
service/fetch-deps.sh
# The test job runs on its own runner and can miss the compile job's cache;
# build the reims archive here rather than silently linking a stale one.
if [ ! -f build/service/reims-aarch64/lib/libreims_vgpu_c.a ]; then
	echo "  reims archive missing; running the compile gate"
	ci/build.sh
fi
make -C service -j"$JOBS" kernel
make -C service -j"$JOBS"

step "service on-disk size gates (shipping shape, LAVAPIPE=0)"
make -C service -j"$JOBS" OUT="$SHIP_OUT" LAVAPIPE=0 check-sizes

step "initramfs carries what the boot needs"
test -s "$OUT/service.img"
gzip -t "$OUT/initramfs.cpio.gz"
listing=$(gzip -dc "$OUT/initramfs.cpio.gz" | cpio -it 2>/dev/null)
for want in init lib/ld-musl-aarch64.so.1; do
	if ! printf '%s\n' "$listing" | grep -qx "$want"; then
		echo "initramfs is missing $want" >&2
		exit 1
	fi
done

printf '\n\033[1;32mworks gate: OK\033[0m\n'