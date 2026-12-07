# SPDX-License-Identifier: GPL-3.0-or-later
import contextlib
import hashlib
import io
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from tools.analysis import nup_extract

try:
    from compression.zstd import compress
except ImportError:
    try:
        from zstandard import ZstdCompressor
    except ImportError:
        compress = None
    else:
        compress = ZstdCompressor().compress


def record(name, data, codec=0, *, encoded=None, size=None, digest=None):
    if encoded is None:
        encoded = compress(data) if codec == 1 else data
    if size is None:
        size = len(data)
    if digest is None:
        digest = hashlib.sha256(data).digest()
    return name, size, digest, codec, encoded


def write_nup(path, *records):
    """Write one package with a root directory and a romfs containing the records."""
    file_at = 0x30 + 0x40 + 2 * 0x18
    child_at = file_at + 0x50 * len(records)
    pool_at = child_at + 4 * (1 + len(records))
    names = [entry[0].encode() for entry in records]
    pool = b"romfs" + b"".join(names)
    toc = bytearray(pool_at + len(pool))
    struct.pack_into("<4sIQQQQ", toc, 0, b"TOC\x01", 1, 2, len(records), pool_at, len(pool))
    struct.pack_into("<6I", toc, 0x30, 1, 0, 0, 0xFFFFFFFF, 1, 7)
    struct.pack_into("<4I", toc, 0x70, 0, 0, 0, 1)
    struct.pack_into("<4I", toc, 0x88, 0, 5, 1, len(records))
    struct.pack_into("<I", toc, child_at, 1)
    toc[pool_at:] = pool

    payload = bytearray()
    name_off = len(b"romfs")
    for i, ((_, size, digest, codec, encoded), name) in enumerate(zip(records, names)):
        struct.pack_into("<I", toc, child_at + 4 * (1 + i), 2 + i)
        struct.pack_into("<IIQQQ32sB", toc, file_at + 0x50 * i, name_off, len(name), size,
                         0x80 + len(toc) + len(payload), len(encoded), digest, codec)
        name_off += len(name)
        payload.extend(encoded)
    header = bytearray(0x80)
    struct.pack_into("<4s4xQQ", header, 0, b"NUP\x01", 0x80, len(toc))
    path.write_bytes(header + toc + payload)


class NupExtractTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.archive = Path(temp.name) / "example.nup"
        self.out = Path(temp.name) / "out"

    def cli(self, *args):
        argv = ["nup_extract.py", "--nup", str(self.archive), *args]
        log = io.StringIO()
        with mock.patch.object(sys, "argv", argv), contextlib.redirect_stdout(log):
            try:
                code = nup_extract.main()
            except SystemExit as e:
                print(e.code)
                code = e.code if isinstance(e.code, int) else 1
        return code, log.getvalue()

    def extract(self):
        return self.cli("--pkg", "0", "--out", str(self.out))

    def assert_rejected(self, message):
        for run in (lambda: self.cli("--verify"), self.extract):
            code, log = run()
            self.assertNotEqual(code, 0, log)
            self.assertIn(message, log)
        self.assertEqual(list(self.out.iterdir()), [])

    def test_listing_and_missing_backend(self):
        write_nup(self.archive, record("compressed", b"", 1, encoded=b"unused"))
        with mock.patch.dict(sys.modules, {"compression": None, "zstandard": None}):
            for args, expected in [(("--list",), "romfs"), (("--files", "0"), "compressed")]:
                code, log = self.cli(*args)
                self.assertEqual(code, 0, log)
                self.assertIn(expected, log)
            self.assert_rejected("pip install zstandard")

    def test_stored_files_and_resume(self):
        write_nup(self.archive, record("one", b"abc"), record("empty", b""))
        self.assertEqual(self.cli("--verify")[0], 0)
        self.assertEqual(self.extract()[0], 0)
        dst = self.out / "one"
        self.assertEqual(dst.read_bytes(), b"abc")
        self.assertEqual((self.out / "empty").read_bytes(), b"")
        with mock.patch.object(nup_extract, "verify_file", side_effect=AssertionError("resume read")):
            self.assertEqual(self.extract()[0], 0)
        dst.write_bytes(b"partial")
        self.assertEqual(self.extract()[0], 0)
        self.assertEqual(dst.read_bytes(), b"abc")

    def test_stored_errors_and_existing_destination(self):
        write_nup(self.archive, record("bad", b"bytes", size=3))
        self.assert_rejected("stored 5 != size 3")
        write_nup(self.archive, record("bad", b"bytes", digest=bytes(32)))
        self.assert_rejected("sha256")
        dst = self.out / "bad"
        dst.write_bytes(b"original")
        self.assertNotEqual(self.extract()[0], 0)
        self.assertEqual(list(self.out.iterdir()), [dst])
        self.assertEqual(dst.read_bytes(), b"original")

    def test_interrupted_write(self):
        write_nup(self.archive, record("file", b"bytes"))

        def interrupt(*args):
            args[-1].write(b"partial")
            raise KeyboardInterrupt

        with mock.patch.object(nup_extract, "verify_file", side_effect=interrupt):
            with self.assertRaises(KeyboardInterrupt):
                self.extract()
        self.assertEqual(list(self.out.iterdir()), [])

    @unittest.skipUnless(compress, "requires a zstd backend")
    def test_multichunk_verify_and_extract(self):
        data = bytes(range(256)) * 1024
        encoded = compress(data)
        chunk = 64
        self.assertGreater(len(encoded), chunk)
        write_nup(self.archive, record("big", data, 1, encoded=encoded), record("empty", b"", 1),
                  record("stored", b"stored"))
        with mock.patch.object(nup_extract, "CHUNK", chunk):
            code, log = self.cli("--verify")
            self.assertEqual(code, 0, log)
            self.assertIn("3/3 ok", log)
            code, log = self.extract()
            self.assertEqual(code, 0, log)

            with tempfile.TemporaryFile() as f:
                f.write(encoded + b"next extent")
                f.flush()
                source = mock.Mock(wraps=f)
                sink = mock.Mock()
                ok, note = nup_extract.verify_file(
                    source, len(data), 0, 1, len(encoded), hashlib.sha256(data).digest(), sink)
                self.assertTrue(ok, note)
                reads = [call.args[0] for call in source.read.call_args_list]
                self.assertEqual(sum(reads), len(encoded))
                self.assertLessEqual(max(reads), chunk)
                self.assertLessEqual(max(len(call.args[0]) for call in sink.write.call_args_list), chunk)
        self.assertEqual((self.out / "big").read_bytes(), data)
        self.assertEqual((self.out / "empty").read_bytes(), b"")
        self.assertEqual((self.out / "stored").read_bytes(), b"stored")

    @unittest.skipUnless(compress, "requires a zstd backend")
    def test_reject_bad_zstd_records(self):
        data = b"payload"
        frame = compress(data)
        cases = [
            (record("bad", data, 1, encoded=b"invalid frame"), "zstd"),
            (record("bad", data, 1, encoded=frame[:-1]), "truncated"),
            (record("bad", b"", 1, encoded=b""), "truncated"),
            (record("bad", data, 1, encoded=frame + b"x"), "trailing"),
            (record("bad", data, 1, encoded=frame + compress(b"")), "trailing"),
            (record("bad", data, 1, digest=bytes(32)), "sha256"),
            (record("bad", data, 1, size=0), "size 0"),
            (record("bad", data, 1, size=len(data) + 1), "size 8"),
        ]
        for entry, message in cases:
            with self.subTest(entry=entry):
                write_nup(self.archive, entry)
                self.assert_rejected(message)
        with mock.patch.object(nup_extract, "CHUNK", len(frame)):
            write_nup(self.archive, record("bad", data, 1, encoded=frame + b"x"))
            self.assert_rejected("trailing")
        write_nup(self.archive, record("bad", data, 1))
        self.archive.write_bytes(self.archive.read_bytes()[:-1])
        self.assert_rejected("extent runs past the end")

    @unittest.skipUnless(compress, "requires a zstd backend")
    def test_direct_script_without_safe_path(self):
        write_nup(self.archive, record("compressed", b"test data", 1))
        env = os.environ.copy()
        env.pop("PYTHONPATH", None)
        env.pop("PYTHONSAFEPATH", None)
        result = subprocess.run(
            [sys.executable, "tools/analysis/nup_extract.py", "--nup", str(self.archive), "--verify"],
            cwd=Path(__file__).resolve().parents[2], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("1/1 ok", result.stdout)
