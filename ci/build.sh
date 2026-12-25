#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# ci/build.sh - the *compile* gate.
#
# Everything a change must build to leave `experimental` for `testing`
# (docs/branches.md): the Python and shell trees parse, Trestle and Gatehouse
# compile for their freestanding targets, and Lantern's reims-vgpu fork
# cross-builds for the service's aarch64-musl target.  No guest is booted here:
# that is ci/test.sh, which needs the artifacts this leaves behind.
#
# Requirements on the host: clang, lld, llvm-ar/llvm-objcopy, GNU make,
# python3, rsync, the `aarch64-linux-gnu-` cross toolchain, rustup and a C
# compiler for musl.  On Debian/Ubuntu:
#
#   apt-get install clang lld llvm make python3 rsync gcc-aarch64-linux-gnu
#
# Runs the same way locally and in CI; the workflow is a thin wrapper.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

JOBS="${JOBS:-$(nproc)}"

step() { printf '\n\033[1m== %s\033[0m\n' "$*"; }

step "python parses"
python3 -m compileall -q ci gatehouse/dt machines tools

step "python tool tests"
python3 -m unittest discover -s tools/tests -q

step "shell parses"
while IFS= read -r f; do
	bash -n "$f"
done < <(git ls-files '*.sh' buildnrun)

# The machine this build is for.  Gatehouse/Trestle compile one description
# (machines/README.md); CI builds the bring-up machine unless MACHINE says
# otherwise.
MACHINE="${MACHINE:-qemu-virt}"
export MACHINE
step "machine: $MACHINE"

step "Trestle (aarch64-none-elf, and the COFF Gatehouse links)"
make -C trestle -j"$JOBS"
make -C trestle coff -j"$JOBS"

step "machine descriptions load, and both tree builders agree"
python3 - <<'PY'
import sys
sys.path.insert(0, "machines")
import machine
for name in machine.list_machines():
    desc = machine.load(name)
    print("  %-10s gicv%d  %d CPUs%s  %d windows, timebase %d Hz"
          % (desc.id, desc.gic_version, desc.cpus,
             " (%s)" % ", ".join("%s x%d" % (c.name, c.count)
                                 for c in desc.cpu_clusters)
             if desc.cpu_clusters else "",
             len(desc.windows), desc.timebase_hz))
PY
# The generated data is what the build links, so fail if it is stale.
python3 machines/gen_trestle.py --machine "$MACHINE" --check \
	-o trestle/build/machines_gen.inc
make -C trestle adt-diff

step "Raspberry Pi board backends (host tests against register-level simulators)"
make -C gatehouse/tests/board

step "Gatehouse (a freestanding PE32+ UEFI application)"
make -C gatehouse -j"$JOBS"
# gh_machine.h is generated from the selected machine; fail if it is stale.
python3 machines/gen_gh.py --machine "$MACHINE" --check \
	-o gatehouse/build/gh_machine.h

step "Host shadow page-table core test"
make -C gatehouse test-shadow

step "Host LSE decode/emulation core test"
make -C gatehouse test-lse

step "Host core parser tests (config, FDT, Mach-O, ADT, boot_args)"
make -C gatehouse test-core

step "Service display geometry and scaling tests"
make -C service test-scale

step "Lantern's reims-vgpu fork (aarch64-musl, what the service links)"
# The cross-build needs the musl sysroot the service also uses; fetch-deps.sh
# builds it (and the Linux tree the service kernel is built from).
if [ ! -f build/service/musl-aarch64/lib/libc.a ]; then
	echo "  fetching service build inputs (Linux + musl)"
	service/fetch-deps.sh
fi
HDR="$ROOT/third_party/reims-vgpu/crates/reims-vgpu-c/include/reims_vgpu.h" \
	./lantern/build-reims-aarch64.sh

printf '\n\033[1;32mcompile gate: OK\033[0m\n'
