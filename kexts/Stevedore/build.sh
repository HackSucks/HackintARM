#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# Build Stevedore.kext for Gatehouse-time injection.  The kext is freestanding
# and has no imports: the kernel symbols it calls (kernel_thread_start,
# assert_wait_deadline, thread_block, mach_absolute_time, IOLog) are linked as
# absolute addresses sampled from the kernel collection's own symbol table
# (see kexts/README.md).
#
# Environment:
#   KC   kernel collection to sample symbols from
#        (default kernel/kernelcache.release.vma2.kc)
#   CC   C compiler (default clang)
#   LD   Mach-O linker (default: build/cctools/bin/aarch64-apple-darwin-ld
#        when built, else aarch64-apple-darwin-ld on PATH)
#   OUT  output kext (default kexts/Stevedore.kext)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
KC="${KC:-$ROOT/kernel/kernelcache.release.vma2.kc}"
CC="${CC:-clang}"
if [[ -z "${LD:-}" ]]; then
	if [[ -x "$ROOT/build/cctools/bin/aarch64-apple-darwin-ld" ]]; then
		LD="$ROOT/build/cctools/bin/aarch64-apple-darwin-ld"
	else
		LD=aarch64-apple-darwin-ld
	fi
fi
OUT="${OUT:-$ROOT/kexts/Stevedore.kext}"

if [[ ! -f "$KC" ]]; then
	echo "error: kernel collection not found: $KC" >&2
	exit 1
fi
if ! command -v "$CC" >/dev/null 2>&1; then
	echo "error: $CC not found; install clang or set CC=" >&2
	exit 1
fi
if ! command -v "$LD" >/dev/null 2>&1; then
	echo "error: $LD not found; run tools/bnr/build-cctools.sh (or ./buildnrun run deps), or set LD=" >&2
	exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Sample the kernel symbols the kext calls from the com.apple.kernel fileset
# slice.  These are addresses in the target collection, not link placements:
# the kext materialises them with movz/movk.
SYMS="$(python3 - "$KC" <<'PY'
import struct, sys
buf = open(sys.argv[1], 'rb').read()
LC_FS = 0x80000035
LC_SYMTAB = 0x2
def u32(o): return struct.unpack_from('<I', buf, o)[0]
def u64(o): return struct.unpack_from('<Q', buf, o)[0]
slices = {}
p = 32
for _ in range(u32(16)):
    c, s = u32(p), u32(p + 4)
    if c == LC_FS:
        fo, eoff = u64(p + 16), u32(p + 24)
        name = buf[p + eoff:buf.find(b'\0', p + eoff)]
        slices[name] = fo
    p += s
def symtab(kfo):
    q = kfo + 32
    for _ in range(u32(kfo + 16)):
        c, s = u32(q), u32(q + 4)
        if c == LC_SYMTAB:
            return (u32(q + 8), u32(q + 12), u32(q + 16), u32(q + 20))
        q += s
    return None
kfo = slices.get(b'com.apple.kernel')
if kfo is None:
    sys.exit('com.apple.kernel fileset slice not found')
st = symtab(kfo)
if st is None:
    sys.exit('no symtab in the kernel slice')
so, ns, sto, ss = st
want = {b'_kernel_thread_start': 'KTS_ADDR',
        b'_assert_wait_deadline': 'AWD_ADDR',
        b'_thread_block': 'TB_ADDR',
        b'_mach_absolute_time': 'MAT_ADDR',
        b'_IOLog': 'IOLOG_ADDR'}
found = {}
for i in range(ns):
    strx, typ, sec, desc, val = struct.unpack_from('<IBBHQ', buf, so + 16 * i)
    if strx >= ss:
        continue
    e = buf.find(b'\0', sto + strx)
    nm = buf[sto + strx:e]
    if nm in want and want[nm] not in found:
        found[want[nm]] = val
missing = [v for v in want.values() if v not in found]
if missing:
    sys.exit('missing kernel symbols: ' + ', '.join(missing))
for name, val in sorted(found.items()):
    print('%s=0x%x' % (name, val))
PY
)"
eval "$SYMS"

DEFS=(-DKTS_ADDR="$KTS_ADDR" -DAWD_ADDR="$AWD_ADDR" -DTB_ADDR="$TB_ADDR"
      -DMAT_ADDR="$MAT_ADDR" -DIOLOG_ADDR="$IOLOG_ADDR")
SEGADDR="${SEG1ADDR:-0xfffffe000bdac000}"

"$CC" -target arm64e-apple-macos27 -ffreestanding -fno-stack-protector \
	-fno-builtin -fno-common -O2 "${DEFS[@]}" \
	-c "$HERE/Stevedore.c" -o "$TMP/Stevedore.o"
mkdir -p "$(dirname "$OUT")"
"$LD" -kext -arch arm64e -platform_version macos 27.0 27.0 \
	-seg1addr "$SEGADDR" -o "$TMP/Stevedore.kext" "$TMP/Stevedore.o"
mv -f "$TMP/Stevedore.kext" "$OUT"

echo "built $OUT (kts=$KTS_ADDR awd=$AWD_ADDR tb=$TB_ADDR mat=$MAT_ADDR log=$IOLOG_ADDR, link base=$SEGADDR)"
