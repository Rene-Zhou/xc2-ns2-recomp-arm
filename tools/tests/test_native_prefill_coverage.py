# SPDX-License-Identifier: GPL-3.0-or-later
import importlib.util
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(sys.platform in ("linux", "darwin"), "native prefill")
class NativePrefillTest(unittest.TestCase):
    def setUp(self):
        spec = importlib.util.spec_from_file_location("xc2_setup", ROOT / "tools/setup/xc2_setup.py")
        self.setup = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.setup)
        # Two translatable archive shaders, one rejected slice and one runtime shader in this fixture.
        self.setup.NATIVE_ARCHIVE_BLOCKS = 3
        self.setup.NATIVE_ARCHIVE_PROGRAMS = 2
        self.setup.NATIVE_RUNTIME_PROGRAMS = 1
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.install = Path(temp.name)
        self.cache = self.install / "shader_cache/spirv"
        self.marker = self.install / "build/prefilled"
        self.archive = self.install / "build/shader-cache/blocks/manifest.tsv"
        self.capture = self.install / "build/missing/manifest.tsv"
        self.kit = self.install / "kit"
        (self.kit / "tools/shader/cache").mkdir(parents=True)
        shutil.copy2(ROOT / "tools/shader/cache/build_cache.py", self.kit / "tools/shader/cache")
        self.runner = self.setup.Runner(self.install, False)
        self.cache.mkdir(parents=True)
        (self.install / "romfs").mkdir()
        (self.install / "romfs/bf2.ard").write_bytes(b"archive fixture")
        (self.kit / "tools/spirv_harness").mkdir()
        (self.kit / "tools/spirv_harness/spirv_harness").touch()
        self.archive.parent.mkdir(parents=True)
        self.ids = [format(i, "016x") for i in range(1, 6)]
        self.archive.write_text("code_sha1_16\n" + "\n".join(self.ids[:3]) + "\n")
        installed = [self.ids[i] for i in (0, 1, 3, 4)]
        (self.cache / "results.tsv").write_text("hash\tresources\n" + "".join(h + "\t\n" for h in installed))
        for h in installed:
            (self.cache / (h + ".spv")).write_bytes(bytes.fromhex("03022307") + bytes(16))
        (self.install / "exefs").mkdir()
        for name in ("rtld", "main"):
            (self.install / "exefs" / name).touch()
        self.boot = self.install / "xc2_boot"
        self.boot.write_text(f"#!{sys.executable}\n"
                             "import os\nfrom pathlib import Path\n"
                             "if Path('render').exists(): Path('setup/prefill.log').write_text('first frame with 16+ draws\\n')\n"
                             "if Path('request').exists() and os.environ.get('NXRT_NVN_DUMP_ALL') == '1':\n"
                             "    h = Path('request').read_text()\n"
                             "    Path('build/missing/manifest.tsv').write_text('code_sha1_16\\n' + h + '\\n')\n")
        self.boot.chmod(0o755)

    def run_prefill(self):
        return self.setup.prefill_package(self.runner, self.kit, self.install, sys.executable,
                                          Path("spirv_harness"), self.cache)

    def test_frame_and_unrelated_indexed_entries_are_insufficient(self):
        (self.install / "render").touch()
        self.assertIn("0/1 observed runtime-only", self.run_prefill())
        self.assertFalse(self.marker.exists())
        # A requested archive shader still belongs to the archive.
        (self.install / "request").write_text(self.ids[0])
        self.assertIn("0/1 observed runtime-only", self.run_prefill())
        self.assertFalse(self.marker.exists())

    def test_existing_translations_require_frame_and_can_be_reused(self):
        (self.install / "request").write_text(self.ids[3])
        self.assertIn("did not report a rendered frame", self.run_prefill())
        self.assertFalse(self.marker.exists())
        (self.install / "render").touch()
        (self.kit / "tools/shader/patch_ds_samplers.py").touch()
        with mock.patch.object(self.runner, "run", return_value=5):
            self.assertIn("stencil-plane shader cache failed", self.run_prefill())
            self.assertFalse(self.marker.exists())
        (self.kit / "tools/shader/patch_ds_samplers.py").unlink()
        self.assertEqual(self.run_prefill(), "")
        self.assertEqual(json.loads(self.marker.read_text())["runtime_hashes"], [self.ids[3]])
        # The fixture already supplies the archive extraction and translated outputs.
        (self.cache.parent / "programs.bin").touch()
        with mock.patch.object(self.runner, "run", return_value=0) as build:
            self.assertTrue(self.setup.step_shaders_package(self.runner, self.kit, self.install, sys.executable, 1, native=True))
            self.assertFalse(any("--prepare-shaders" in call.args[0] for call in build.call_args_list))
        self.capture.unlink()
        with mock.patch.object(self.setup, "prefill_package", side_effect=AssertionError("unexpected relaunch")):
            self.assertTrue(self.setup.step_shaders_package(self.runner, self.kit, self.install, sys.executable, 1, native=True))
        # Another indexed shader cannot replace the specific runtime translation that was previously observed.
        (self.cache / (self.ids[3] + ".spv")).unlink()
        with mock.patch.object(self.setup, "prefill_package", return_value="missing translation") as retry:
            self.assertFalse(self.setup.step_shaders_package(self.runner, self.kit, self.install, sys.executable, 1, native=True))
            retry.assert_called_once()
        self.assertFalse(self.marker.exists())
