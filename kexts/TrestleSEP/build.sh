#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# Build TrestleSEP.kext for Gatehouse-time injection.
#
# The kext is freestanding and has no imports: the handful of kernel symbols it
# calls are linked as absolute addresses sampled from the kernel collection's
# own symbol table.  That is sound because Gatehouse runs the collection at its
# link addresses; it also keeps the image free of bind fixups, which the
# injector does not implement.
#
# Requirements:
#   clang with the arm64e-apple-macos target (host clang works), and
#   ld64 from cctools-port, normally `aarch64-apple-darwin-ld`.
#
# Environment:
#   KC   kernel collection to sample symbols from
#        (default kernel/kernelcache.release.vma2.kc)
#   CC   C compiler (default clang)
#   LD   cctools ld64 (default aarch64-apple-darwin-ld)
#   OUT  output kext (default kexts/TrestleSEP.kext)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
KC="${KC:-$ROOT/kernel/kernelcache.release.vma2.kc}"
CC="${CC:-clang}"
LD="${LD:-aarch64-apple-darwin-ld}"
OUT="${OUT:-$ROOT/kexts/TrestleSEP.kext}"

if [[ ! -f "$KC" ]]; then
	echo "error: kernel collection not found: $KC" >&2
	exit 1
fi
if ! command -v "$LD" >/dev/null 2>&1; then
	echo "error: $LD not found; build cctools-port and put it on PATH or set LD=" >&2
	exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Sample the kernel symbol the kext calls from the com.apple.kernel fileset
# slice.  This is an address in the target kernel collection, not a link
# placement: the kext materialises it with movz/movk and is relocated freely
# by Gatehouse.  IOLog is the console log path (kprintf is the kdb path at the
# stage kernel external components start).
IOLOG_ADDR="$(python3 - "$KC" <<'PY'
import struct, sys

buf = open(sys.argv[1], 'rb').read()
LC_FS = 0x80000035
LC_SYMTAB = 0x2

def u32(o): return struct.unpack_from('<I', buf, o)[0]
def u64(o): return struct.unpack_from('<Q', buf, o)[0]

p = 32
kfo = None
for _ in range(u32(16)):
    c, s = u32(p), u32(p + 4)
    if c == LC_FS:
        vm, fo, eoff = u64(p + 8), u64(p + 16), u32(p + 24)
        name = buf[p + eoff:buf.find(b'\0', p + eoff)]
        if name == b'com.apple.kernel':
            kfo = fo
    p += s
if kfo is None:
    sys.exit('com.apple.kernel fileset slice not found')

q = kfo + 32
sym = None
for _ in range(u32(kfo + 16)):
    c, s = u32(q), u32(q + 4)
    if c == LC_SYMTAB:
        sym = (u32(q + 8), u32(q + 12), u32(q + 16), u32(q + 20))
    q += s
if sym is None:
    sys.exit('kernel slice has no LC_SYMTAB')

symoff, nsyms, stroff, strsize = sym
for i in range(nsyms):
    strx, typ, sect, desc, val = struct.unpack_from('<IBBHQ', buf, symoff + 16 * i)
    if strx >= strsize:
        continue
    end = buf.find(b'\0', stroff + strx)
    if buf[stroff + strx:end] == b'_IOLog':
        print('0x%x' % val)
        break
else:
    sys.exit('_IOLog not found in the kernel slice')
PY
)"

# Any kernel-space link base works now; the injector slides the kext.  This one
# matches the historical proof kext and stays below the collection end.
SEGADDR="${SEG1ADDR:-0xfffffe000bdac000}"

"$CC" -target arm64e-apple-macos27 -ffreestanding -fno-stack-protector \
	-fno-builtin -fno-common -O2 -DIOLOG_ADDR="$IOLOG_ADDR" \
	-c "$HERE/TrestleSEP.c" -o "$TMP/TrestleSEP.o"
"$LD" -kext -arch arm64e -platform_version macos 27.0 27.0 \
	-seg1addr "$SEGADDR" -o "$OUT" "$TMP/TrestleSEP.o"

echo "built $OUT (IOLog=$IOLOG_ADDR, link base=$SEGADDR)"