#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""
im4p_extract.py -- unwrap Apple `.im4p` / IMG4 payloads.

Apple ships almost every boot artifact DER-wrapped:

    SEQUENCE {
        IA5String "IM4P"
        IA5String <type>          e.g. "krnl", "dtre", "ibot", "rkrn"
        IA5String <description>   e.g. "KernelManagement_host-514.0.2"
        OCTET STRING <payload>    may itself begin with "bvx2" (LZFSE)
        ...
    }

The kernelcollection, the device tree and iBoot are all stored this way inside
a restore image.  This tool reports the metadata and writes the payload out;
if the payload is LZFSE-compressed it decompresses it with the `lzfse` binary
(build it from https://github.com/lzfse/lzfse -- BSD-3-Clause).

Usage:
    im4p_extract.py FILE [--payload OUT] [--decompress OUT]
"""

import argparse
import os
import subprocess
import sys


def read_tlv(buf, off):
    if off < 0 or off + 2 > len(buf):
        raise SystemExit("truncated DER element")
    tag = buf[off]
    if tag & 0x1F == 0x1F:
        raise SystemExit("multi-byte tags not supported (tag=%#x)" % tag)
    off += 1
    n = buf[off]
    off += 1
    if n & 0x80:
        k = n & 0x7F
        if k == 0 or k > 4:
            raise SystemExit("bad DER length")
        if off + k > len(buf):
            raise SystemExit("truncated DER length")
        n = int.from_bytes(buf[off:off + k], "big")
        off += k
    if n > len(buf) - off:
        raise SystemExit("DER value overruns input")
    return tag, buf[off:off + n], off + n


def parse(buf):
    tag, body, end = read_tlv(buf, 0)
    if tag != 0x30:
        raise SystemExit("not a DER SEQUENCE (tag=%#x)" % tag)
    if end != len(buf):
        raise SystemExit("trailing data after DER SEQUENCE")
    out = []
    off = 0
    while off < len(body):
        tag, val, off = read_tlv(body, off)
        out.append((tag, val))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--payload")
    ap.add_argument("--decompress")
    args = ap.parse_args()

    with open(args.file, "rb") as f:
        buf = f.read()
    fields = parse(buf)
    strings = [v.decode("latin1") for t, v in fields if t == 0x16]
    payloads = [v for t, v in fields if t == 0x04]

    print("file        : %s (%d bytes)" % (args.file, len(buf)))
    print("strings     : %s" % ", ".join(strings))
    print("payloads    : %s" % ", ".join("%d bytes" % len(p) for p in payloads))
    if not payloads:
        raise SystemExit("no OCTET STRING payload found")

    payload = payloads[0]
    lzfse = payload[:4] == b"bvx2"
    print("payload kind: %s" % ("LZFSE (bvx2)" if lzfse else "raw"))

    if args.payload:
        with open(args.payload, "wb") as f:
            f.write(payload)
        print("wrote       : %s" % args.payload)

    if args.decompress:
        tmp_out = args.decompress + ".tmp"
        if not lzfse:
            # Raw payload: copy (do not move args.payload away if both outputs
            # were requested).
            with open(tmp_out, "wb") as f:
                f.write(payload)
            os.replace(tmp_out, args.decompress)
        else:
            # Prefer the Python module (no external binary), then the
            # command-line lzfse tool.  The BNR prepare step runs in whatever
            # Python environment the user has; this keeps it version-agnostic.
            try:
                import lzfse as _lzfse
            except ImportError:
                _lzfse = None
            try:
                if _lzfse is not None:
                    with open(tmp_out, "wb") as f:
                        f.write(_lzfse.decompress(payload))
                else:
                    payload_path = args.payload or (args.decompress + ".payload.tmp")
                    if not args.payload:
                        with open(payload_path, "wb") as f:
                            f.write(payload)
                    try:
                        subprocess.run(["lzfse", "-decode", "-i", payload_path,
                                        "-o", tmp_out], check=True)
                    except FileNotFoundError:
                        sys.exit("lzfse decompression needs the Python `lzfse` "
                                 "module or the `lzfse` command-line tool")
                    finally:
                        if not args.payload:
                            try:
                                os.unlink(payload_path)
                            except OSError:
                                pass
                os.replace(tmp_out, args.decompress)
            except Exception:
                try:
                    os.unlink(tmp_out)
                except OSError:
                    pass
                raise
        print("wrote       : %s (%d bytes)" % (args.decompress, os.path.getsize(args.decompress)))


if __name__ == "__main__":
    main()
