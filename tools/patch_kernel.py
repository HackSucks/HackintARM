#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Patch a staged VMApple kernel collection for the QEMU bring-up.

The source collection is never modified in place.  By default it reads
kernel/kernelcache.release.vma2.kc and writes build/esp/gatehouse/kernel, but
both paths can be overridden with --in/--out or PRISTINE/STAGED so the same
tool works for any macOS version (the BNR assembly path passes the freshly
decrypted kernel collection).

Sets:
  mrs    Six consecutive reads of Apple implementation-defined system registers
         in the AMX/impl-state save path the GPU driver reaches.  QEMU's
         `-cpu max` does not implement them, so the access traps and the kernel
         panics.  Each is replaced with `mov xN, xzr`; the registers are only
         used to save state the guest never restores on this machine.
  none   Copy the source unchanged.

The AMX sequence is located by its system-register encodings rather than by a
build-specific virtual address, so a new kernel collection is patched without
editing offsets.
"""
import argparse
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_IN = os.path.join(ROOT, "kernel", "kernelcache.release.vma2.kc")
DEFAULT_OUT = os.path.join(ROOT, "build", "esp", "gatehouse", "kernel")

# The six system-register encodings of the AMX/impl-state save sequence, with
# the destination register field (bits 4:0) cleared.  The sequence itself is
# stable across VMApple kernel collections; its address is not.
MRS_SYSREGS = [
    0xD53EF000,
    0xD53BF800,
    0xD53BF900,
    0xD53BFA00,
    0xD53BF000,
    0xD53CF000,
]


def find_mrs_run(data):
    """Return the file offset of the six-instruction AMX save sequence."""
    n = len(data) // 4
    words = struct.unpack_from("<%dI" % n, data)
    want = MRS_SYSREGS
    for i in range(n - len(want) + 1):
        if all((words[i + j] & ~0x1f) == want[j]
               for j in range(len(want))):
            return i * 4
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("set", nargs="?", default="mrs",
                    choices=["mrs", "none"], help="patch set (default: mrs)")
    ap.add_argument("--in", dest="src", default=os.environ.get("PRISTINE",
                                                              DEFAULT_IN))
    ap.add_argument("--out", dest="dst", default=os.environ.get("STAGED",
                                                               DEFAULT_OUT))
    args = ap.parse_args()

    try:
        with open(args.src, "rb") as f:
            data = f.read()
    except OSError as e:
        print(f"patch_kernel: cannot read {args.src}: {e}", file=sys.stderr)
        return 1

    before = len(data)
    patched = bytearray(data)
    if args.set == "mrs":
        off = find_mrs_run(data)
        if off is not None:
            for j in range(len(MRS_SYSREGS)):
                at = off + j * 4
                word = struct.unpack_from("<I", data, at)[0]
                rt = word & 0x1f
                replacement = 0xAA1F03E0 | rt
                print(f"  mrs x{rt:<2d} {at:#x} -> {replacement:#010x}")
                struct.pack_into("<I", patched, at, replacement)
        else:
            print("  SKIP mrs: AMX MRS sequence not found (already absent or "
                  "a new layout)", file=sys.stderr)

    os.makedirs(os.path.dirname(args.dst) or ".", exist_ok=True)
    with open(args.dst, "wb") as f:
        f.write(patched)
    print(f"wrote {args.dst} ({len(patched)} bytes, set {args.set}; "
          f"source {before} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
