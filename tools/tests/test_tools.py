# SPDX-License-Identifier: GPL-2.0-or-later
"""Host unit tests for the standalone tools/ helpers (stdlib only)."""
import contextlib
import io
import lzma
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)

import im4p_extract  # noqa: E402
import ipsw_extract  # noqa: E402
import parse_stackshot  # noqa: E402
import pbzx  # noqa: E402
import trustcache_add  # noqa: E402


class PbzxTests(unittest.TestCase):
    def test_two_streams_and_cli(self):
        a, b = b"hello pbzx\n" * 10, b"second stream" * 7
        xa, xb = lzma.compress(a), lzma.compress(b)
        payload = (b"pbzx" + struct.pack(">Q", 0x1000000) +
                   struct.pack(">QQ", len(a), len(xa)) + xa +
                   struct.pack(">QQ", len(b), len(xb)) + xb +
                   b"\x00" * 16)
        self.assertEqual(list(pbzx.iter_streams(payload))[0], xa)
        with tempfile.TemporaryDirectory() as td:
            inp = os.path.join(td, "in.pbzx")
            out = os.path.join(td, "out.bin")
            with open(inp, "wb") as f:
                f.write(payload)
            subprocess.run([sys.executable, os.path.join(TOOLS, "pbzx.py"),
                            inp, "-o", out, "-q"], check=True)
            with open(out, "rb") as f:
                self.assertEqual(f.read(), a + b)

    def test_bad_magic(self):
        with self.assertRaises(ValueError):
            list(pbzx.iter_streams(b"not-pbzx-data"))


class TrustCacheTests(unittest.TestCase):
    def test_module_parse(self):
        uuid = b"u" * 16
        entry1 = bytes(range(22))
        mod1 = struct.pack("<I16sI", 1, uuid, 1) + entry1
        ver, got_uuid, entries = trustcache_add.parse_module(mod1)
        self.assertEqual((ver, got_uuid, entries), (1, uuid, [entry1]))
        entry2 = bytes(range(24))
        mod2 = struct.pack("<I16sI", 2, uuid, 1) + entry2
        self.assertEqual(trustcache_add.parse_module(mod2)[0], 2)
        with self.assertRaises(ValueError):
            trustcache_add.parse_module(mod2[:-1])
        with self.assertRaises(ValueError):
            trustcache_add.parse_module(struct.pack("<I16sI", 3, uuid, 0))

    def test_der_and_bad_macho(self):
        with self.assertRaises(ValueError):
            trustcache_add.der_next(b"\x30\x80\x00", 0)
        with self.assertRaises(ValueError):
            trustcache_add.der_next(b"\x30\x05abc", 0)
        # A short Mach-O must fail cleanly rather than index past the slice.
        with self.assertRaises(ValueError):
            trustcache_add._cdhash_one(b"\xcf\xfa\xed\xfe" + b"\0" * 28)
        # A bad load command size must be rejected.
        hdr = bytearray(32)
        struct.pack_into("<I", hdr, 0, 0xFEEDFACF)
        struct.pack_into("<I", hdr, 16, 1)
        bad = bytes(hdr) + struct.pack("<II", 0x19, 4)
        with self.assertRaises(ValueError):
            trustcache_add._cdhash_one(bad)


class IpswTests(unittest.TestCase):
    @staticmethod
    def cd_entry(name, data, method=0, crc=None, extra=b"",
                 csize=None, usize=None, lho=0):
        if crc is None:
            crc = zlib.crc32(data)
        if csize is None:
            csize = len(data)
        if usize is None:
            usize = len(data)
        head = struct.pack(
            "<4s6H3I5H2I", b"PK\x01\x02", 0, 0, 0, method, 0, 0,
            crc, csize, usize, len(name), len(extra), 0, 0, 0, 0, lho)
        return head + name + extra

    def test_central_directory(self):
        cd = self.cd_entry(b"hello.bin", b"hello")
        m, = list(ipsw_extract.parse_central_directory(cd))
        self.assertEqual((m["name"], m["crc"], m["usize"], m["method"]),
                         ("hello.bin", zlib.crc32(b"hello"), 5, 0))

    def test_zip64_extra(self):
        extra = struct.pack("<HHQQQ", 0x0001, 24, 123, 456, 789)
        cd = self.cd_entry(b"big.bin", b"", csize=0xffffffff,
                           usize=0xffffffff, lho=0xffffffff, extra=extra)
        m, = list(ipsw_extract.parse_central_directory(cd))
        self.assertEqual((m["usize"], m["csize"], m["lho"]), (123, 456, 789))

    def test_bad_directory(self):
        with self.assertRaises(ValueError):
            list(ipsw_extract.parse_central_directory(b"PK\x01\x02" + b"\0" * 10))
        cd = self.cd_entry(b"big.bin", b"", csize=0xffffffff,
                           usize=0xffffffff, lho=0xffffffff, extra=b"")
        with self.assertRaises(ValueError):
            list(ipsw_extract.parse_central_directory(cd))


class Im4pTests(unittest.TestCase):
    def test_der(self):
        payload = b"payload"
        seq = (b"\x16\x04IM4P" + b"\x16\x04krnl" +
               b"\x16\x03ver" + b"\x04" + bytes([len(payload)]) + payload)
        blob = b"\x30" + bytes([len(seq)]) + seq
        fields = im4p_extract.parse(blob)
        self.assertEqual(fields[0], (0x16, b"IM4P"))
        self.assertEqual(fields[3], (0x04, payload))
        with self.assertRaises(SystemExit):
            im4p_extract.parse(b"\x30\x05abc")
        with self.assertRaises(SystemExit):
            im4p_extract.parse(blob + b"\x00")


class StackshotTests(unittest.TestCase):
    def test_truncated_and_orphan_items(self):
        # Header + a thread snapshot before any task snapshot, then a short
        # WAITINFO record: these used to raise KeyError/struct.error.
        item = struct.pack("<IIQ", 0x906, 8, 0) + struct.pack("<Q", 7)
        wait = struct.pack("<IIQ", 0x91d, 16, 0) + b"\0" * 16
        blob = b"\0" * 16 + item + wait
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "stackshot")
            with open(path, "wb") as f:
                f.write(blob)
            with contextlib.redirect_stdout(io.StringIO()):
                tasks = parse_stackshot.parse(path)
        self.assertEqual(tasks, {})

    def test_empty_file_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, "empty")
            open(path, "wb").close()
            with self.assertRaises(SystemExit):
                parse_stackshot.parse(path)


if __name__ == "__main__":
    unittest.main()
