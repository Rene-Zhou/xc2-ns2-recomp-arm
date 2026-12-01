import contextlib
import hashlib
import importlib.util
import io
import pathlib
import struct
import sys
import tempfile
import unittest
from unittest import mock


SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "shader/cache/build_cache.py"
spec = importlib.util.spec_from_file_location("build_cache", SCRIPT)
cache_tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cache_tool)

ARCHIVE = "aa00112233445566"
RUNTIME = "bb00112233445566"
# A zstd frame holding an authored, five-word SPIR-V header.
FRAME = bytes.fromhex("28b52ffd2014a100000302230700000100000000000100000000000000")
SPV = struct.pack("<5I", 0x07230203, 0x10000, 0, 1, 0)


def make_pack(lines):
    index = 32 + len(lines) * len(FRAME)
    entries = bytearray()
    for i, line in enumerate(lines):
        digest = 0xcbf29ce484222325
        for byte in line:
            digest = ((digest ^ byte) * 0x100000001b3) & 0xffffffffffffffff
        key = line.split(b"\t", 1)[0]
        entries += struct.pack("<16sQQII", key, digest, 32 + i * len(FRAME), len(FRAME), len(SPV))
    return struct.pack("<8sIIQQ", b"NXSPACK1", 1, len(lines), index, 0) + FRAME * len(lines) + entries


class PreservePackTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = pathlib.Path(tmp.name)
        self.cache = root / "spirv"
        self.cache.mkdir()
        self.blocks = root / "blocks"
        self.blocks.mkdir()
        self.row_a = (ARCHIVE + "\told message\tx").encode()
        self.row_r = (RUNTIME + '\tquotes "remain"\ty').encode()
        self.results = self.cache / "results.tsv"
        self.results.write_bytes(b"hash\tmessage\tresources\r\n" + self.row_a + b"\r\n" + self.row_r + b"\r\n")
        self.pack = root / "spirv.preload.pack"
        self.pack.write_bytes(make_pack([self.row_a, self.row_r]))
        self.pending = root / "spirv.preload.pack.new"
        self.pending.write_bytes(b"in progress")
        (self.blocks / "manifest.tsv").write_text(
            "code_sha1_16\tcode_file\tctrl_file\n" + ARCHIVE + "\ta.code\ta.ctrl\n", encoding="ascii")
        (self.blocks / "a.code").write_bytes(b"code")
        (self.blocks / "a.ctrl").write_bytes(b"control")
        self.new_spv = SPV
        self.calls = []

    def translate(self, cmd, rep):
        self.calls.append(cmd)
        stage = pathlib.Path(cmd[cmd.index("--out") + 1])
        (stage / (ARCHIVE + ".spv")).write_bytes(self.new_spv)
        # Column order differs from the installed harness and reflection is identical.
        (stage / "results.tsv").write_text("hash\tresources\tmessage\n" + ARCHIVE + "\tx\told message\n")
        return 0, ""

    def build(self, *args):
        with mock.patch.object(cache_tool, "run_stream", side_effect=self.translate), contextlib.redirect_stdout(io.StringIO()):
            return cache_tool.main(["--cache", str(self.cache), "--blocks", str(self.blocks),
                                    "--harness", sys.executable, "--preserve-pack", "--no-val", *args])

    def test_incremental_pack_hits_and_control_only_changes(self):
        original = self.pack.read_bytes()
        initial_rows = self.results.read_bytes()
        self.assertEqual(self.build(), 0)
        self.assertFalse(self.calls)
        self.assertEqual(self.results.read_bytes(), initial_rows)
        self.assertEqual(self.build("--refresh"), 0)
        self.assertEqual(len(self.calls), 1)
        fields, rows = cache_tool.read_results(str(self.results))
        self.assertEqual(fields[:3], ["hash", "message", "resources"])
        self.assertEqual(rows[ARCHIVE]["spv_sha256"], hashlib.sha256(SPV).hexdigest())
        self.assertIn(self.row_r + b"\r\n", self.results.read_bytes())
        self.assertEqual(cache_tool.packed_rows(self.cache, self.results), {RUNTIME})
        self.assertEqual(self.build(), 0)
        self.assertEqual(len(self.calls), 1)
        (self.blocks / "a.ctrl").write_bytes(b"new ctrl, same code hash")
        self.assertEqual(self.build(), 0)
        self.assertEqual(len(self.calls), 2)
        self.assertEqual(self.pack.read_bytes(), original)
        self.assertEqual(self.pending.read_bytes(), b"in progress")

    def test_archive_scan_compares_controls_from_previous_extraction(self):
        archive = self.cache.parent / "fixture.ard"
        archive.write_bytes(b"")
        prior = self.blocks / ("ctrl_" + ARCHIVE + ".bin")
        prior.write_bytes(b"old archive control")
        def run_stage(cmd, rep):
            tool = pathlib.Path(cmd[1]).name
            if tool == "ard_index.py":
                return 0, ""
            if tool == "extract_embedded.py":
                prior.write_bytes(b"new archive control")
                (self.blocks / "a.ctrl").write_bytes(prior.read_bytes())
                return 0, ""
            return self.translate(cmd, rep)

        with mock.patch.object(cache_tool, "run_stream", side_effect=run_stage), contextlib.redirect_stdout(io.StringIO()):
            rc = cache_tool.main(["--cache", str(self.cache), "--ard", str(archive), "--work", str(self.cache.parent),
                                  "--harness", sys.executable, "--preserve-pack", "--no-val"])
        self.assertEqual(rc, 0)
        self.assertEqual(len(self.calls), 1)
        _, rows = cache_tool.read_results(str(self.results))
        self.assertEqual(rows[ARCHIVE]["ctrl_sha256"], hashlib.sha256(prior.read_bytes()).hexdigest())

    def test_failed_refresh_keeps_old_shader_and_fails(self):
        self.assertEqual(self.build("--refresh"), 0)
        original = self.results.read_bytes()
        (self.blocks / "a.ctrl").write_bytes(b"new control")
        with mock.patch.object(self, "translate", return_value=(0, "")), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self.build(), cache_tool.EXIT_STEP)
        self.assertEqual(self.results.read_bytes(), original)
        self.assertEqual((self.cache / (ARCHIVE + ".spv")).read_bytes(), SPV)

    def test_invalid_index_or_changed_resource_row_is_a_miss(self):
        self.results.write_bytes(self.results.read_bytes().replace(b"old message", b"changed message"))
        self.assertEqual(cache_tool.cached(self.cache, preserve_pack=True), {RUNTIME})
        self.pending.write_bytes(self.pack.read_bytes())
        self.pack.write_bytes(self.pack.read_bytes()[:-1])
        self.assertEqual(cache_tool.cached(self.cache, preserve_pack=True), set())

    def test_patched_loose_digest_keeps_unmodified_rows_and_control(self):
        self.assertEqual(self.build("--refresh"), 0)
        _, rows = cache_tool.read_results(str(self.results))
        old = rows[ARCHIVE]["ctrl_sha256"]
        spv = self.cache / (ARCHIVE + ".spv")
        spv.write_bytes(SPV + b"edit")
        self.assertEqual(cache_tool.update_loose_digests(self.cache, [ARCHIVE]), 1)
        self.assertEqual(cache_tool.update_loose_digests(self.cache, [ARCHIVE]), 0)
        _, rows = cache_tool.read_results(str(self.results))
        self.assertEqual(rows[ARCHIVE]["ctrl_sha256"], old)
        self.assertEqual(rows[ARCHIVE]["spv_sha256"], hashlib.sha256(spv.read_bytes()).hexdigest())
        self.assertEqual(cache_tool.packed_rows(self.cache, self.results), {RUNTIME})


if __name__ == "__main__":
    unittest.main()
