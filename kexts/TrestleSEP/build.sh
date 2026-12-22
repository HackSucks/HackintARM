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
#   LD   cctools ld64 (default: build/cctools/bin/aarch64-apple-darwin-ld
#        when built, else aarch64-apple-darwin-ld on PATH)
#   OUT  output kext (default kexts/TrestleSEP.kext)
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
OUT="${OUT:-$ROOT/kexts/TrestleSEP.kext}"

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

# Sample the symbols the probe uses.  These are addresses in the target kernel
# collection, not a link placement: the kext materialises them with movz/movk
# and is relocated freely by Gatehouse.
#
#   _IOLog is the console log path (kprintf is the kdb path at the stage
#   kernel external components start).
#
#   _safe_xart_is_supported.{called,answer} is AppleKeyStore's cached XART
#   decision.  Seeding it false makes the virtual-platform keystore use its
#   software-seed path instead of a SEP/XART backend this machine lacks.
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

def find(kfo, names):
    st = symtab(kfo)
    out = {}
    if st is None:
        return out
    so, ns, sto, ss = st
    for i in range(ns):
        strx, typ, sec, desc, val = struct.unpack_from('<IBBHQ', buf, so + 16 * i)
        if strx >= ss:
            continue
        e = buf.find(b'\0', sto + strx)
        nm = buf[sto + strx:e]
        if nm in names:
            out[nm] = val
    return out

kfo = slices.get(b'com.apple.kernel')
if kfo is None:
    sys.exit('com.apple.kernel fileset slice not found')
iolog = find(kfo, {b'_IOLog'}).get(b'_IOLog')
if iolog is None:
    sys.exit('_IOLog not found in the kernel slice')

akfo = slices.get(b'com.apple.driver.AppleVPKeyStore')
x = find(akfo, {b'_safe_xart_is_supported.called',
                b'_safe_xart_is_supported.answer'}) if akfo else {}

print('IOLOG_ADDR=0x%x' % iolog)
print('XART_CALLED=0x%x' % x.get(b'_safe_xart_is_supported.called', 0))
print('XART_ANSWER=0x%x' % x.get(b'_safe_xart_is_supported.answer', 0))
PY
)"
eval "$SYMS"

DEFS=(-DIOLOG_ADDR="$IOLOG_ADDR")
XART_NOTE="off"
if [[ "$XART_CALLED" != "0x0" && "$XART_ANSWER" != "0x0" ]]; then
	DEFS+=(-DXART_CALLED="$XART_CALLED" -DXART_ANSWER="$XART_ANSWER")
	XART_NOTE="$XART_CALLED/$XART_ANSWER"
fi

# Any kernel-space link base works now; the injector slides the kext.  This one
# matches the historical proof kext and stays below the collection end.
SEGADDR="${SEG1ADDR:-0xfffffe000bdac000}"

"$CC" -target arm64e-apple-macos27 -ffreestanding -fno-stack-protector \
	-fno-builtin -fno-common -O2 "${DEFS[@]}" \
	-c "$HERE/TrestleSEP.c" -o "$TMP/TrestleSEP.o"
mkdir -p "$(dirname "$OUT")"
"$LD" -kext -arch arm64e -platform_version macos 27.0 27.0 \
	-seg1addr "$SEGADDR" -o "$TMP/TrestleSEP.kext" "$TMP/TrestleSEP.o"
mv -f "$TMP/TrestleSEP.kext" "$OUT"

echo "built $OUT (IOLog=$IOLOG_ADDR, xart=$XART_NOTE, link base=$SEGADDR)"