# SPDX-License-Identifier: GPL-3.0-or-later
"""Native setup and player tests with synthetic dumps and a stand-in executable."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/setup"))
import xc2_setup as setup  # noqa: E402


@unittest.skipUnless(sys.platform in ("linux", "darwin"), "POSIX installation")
class NativeDlcTest(unittest.TestCase):
    def setUp(self):
        env = mock.patch.dict(os.environ)
        env.start()
        self.addCleanup(env.stop)
        for key in ("NXRT_AOC_DIR", "NXRT_AOC_LIST", "NXRT_PROCESS_PROGRAM_ID", "NXRT_TITLE_PROGRAM_ID", "NXRT_INI"):
            os.environ.pop(key, None)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.install = self.root / "install"
        self.dump = self.root / "base dump"
        self.dlc = self.install / "dlc"
        for name in ("romfs", "exefs"):
            (self.dump / name).mkdir(parents=True)
        for module in setup.MODULES:
            (self.dump / "exefs" / module).touch()
        (self.dump / "romfs/bf2.ard").touch()

    def build(self, *options, platform="linux"):
        argv = ["xc2_setup.py", "--install-arm64", "--install", str(self.install),
                "--exefs", str(self.dump / "exefs"), "--romfs", str(self.dump / "romfs"), *map(str, options)]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "platform", platform), \
             mock.patch.object(setup.shutil, "which", return_value="cmake"), \
             mock.patch.object(setup.Runner, "run", return_value=0), \
             mock.patch.object(setup, "step_shaders_package", return_value=True):
            return setup.native_setup()

    def test_optional_absence_then_adjacent_flat_and_nested_update(self):
        self.assertEqual(self.build(), 0)
        self.assertFalse(self.dlc.exists())
        source = self.dump / "dlc"
        flat = source / "0100E95004039001/romfs"
        nested = source / "0100E95004039063/0/updates/65536/data/0/RomFS"
        for folder in (flat, nested, source / "0100E95004039063/0/data/0/romfs",
                       source / "0100E95004039062/romfs", source / "0100e95004038000/romfs",
                       source / "0100e95004038063/romfs", source / "ffffffffffffffff/romfs"):
            folder.mkdir(parents=True)
        (source / "indices.txt").write_text("1\n99\n")
        (flat / "payload").write_bytes(b"synthetic")
        self.assertEqual(self.build(platform="darwin"), 0)
        self.assertEqual(sorted(p.name for p in self.dlc.iterdir()),
                         ["0100e95004039001", "0100e95004039063", "indices.txt"])
        link = self.dlc / "0100e95004039001/romfs"
        self.assertTrue(link.is_symlink())
        self.assertTrue((link / "payload").samefile(flat / "payload"))
        self.assertTrue((self.dlc / "0100e95004039063/romfs").samefile(nested))
        self.assertTrue((self.dlc / "indices.txt").samefile(source / "indices.txt"))
        before = link.lstat().st_ino
        (source / "0100e95004039005/romfs").mkdir(parents=True)
        setup.native_dlc(mock.Mock(), self.install, None)
        self.assertEqual(link.lstat().st_ino, before)
        self.assertTrue((self.dlc / "0100e95004039005/romfs").is_symlink())

    def test_explicit_install_prefers_standard_data_id_on_repeat(self):
        source = self.root / "packs"
        standard = source / "0100E95004039001/romfs"
        alternate = source / "0100E95004038002/romfs"
        for directory in (standard, alternate):
            directory.mkdir(parents=True)
        self.assertEqual(self.build("--dlc", source), 0)
        self.assertEqual(self.build("--dlc", source), 0)
        self.assertEqual(list(self.dlc.iterdir()), [self.dlc / "0100e95004039001"])
        self.assertTrue((self.dlc / "0100e95004039001/romfs").samefile(standard))

    def test_invalid_flat_image_falls_back_to_valid_nested_image(self):
        title = self.dump / "dlc/0100E95004039001"
        nested = title / "0/romfs"
        nested.mkdir(parents=True)
        (nested / "payload").write_bytes(b"valid")
        (title / "romfs").mkdir()
        (title / "romfs/link").symlink_to(nested / "payload")
        self.assertEqual(self.build(), 0)
        self.assertTrue((self.dlc / "0100e95004039001/romfs").samefile(nested))

    def test_newer_nested_update_beats_larger_archive(self):
        title = self.dump / "dlc/0100E95004039063"
        older = title / "0/updates/65536/data/0/romfs"
        newer = title / "0/updates/131072/data/0/RomFS"
        for folder, content in ((older, b"larger old archive"), (newer, b"new")):
            folder.mkdir(parents=True)
            (folder / "bf2.ard").write_bytes(content)
        self.assertEqual(self.build(), 0)
        self.assertTrue((self.dlc / "0100e95004039063/romfs").samefile(newer))
        self.assertEqual(setup.find_addon_romfs(title), older)  # legacy upgrade lookup

    def test_adjacent_filter_does_not_hide_unrelated_or_expose_excluded_packs(self):
        source = self.dump / "dlc"
        for tid in ("0100e95004039063", "0100e95004039002", "0100e95004038004"):
            (source / tid / "romfs").mkdir(parents=True)
        (source / "indices.txt").write_text("99\n3\n")
        operator = self.root / "operator"
        operator.mkdir()
        original = self.dlc / "0100e95004039001/romfs"
        original.parent.mkdir(parents=True)
        original.symlink_to(operator)
        inode = original.lstat().st_ino
        for _ in range(2):
            self.assertEqual(self.build(), 0)
            self.assertEqual(original.lstat().st_ino, inode)
            self.assertFalse(os.path.lexists(self.dlc / "indices.txt"))
            self.assertEqual(sorted(p.name for p in self.dlc.iterdir()),
                             ["0100e95004038004", "0100e95004039001", "0100e95004039063"])
        self.assertEqual(list(operator.iterdir()), [])
        self.assertEqual((source / "indices.txt").read_text(), "99\n3\n")

    def test_existing_filter_and_conflicting_source_filter(self):
        source = self.dump / "dlc"
        for index in (1, 2, 3):
            (source / f"0100e9500403900{index}/romfs").mkdir(parents=True)
        self.dlc.mkdir(parents=True)
        user_filter = self.root / "user-filter"
        user_filter.write_text("1\n3\n")
        installed = self.dlc / "indices.txt"
        installed.symlink_to(user_filter)
        inode = installed.lstat().st_ino
        (source / "indices.txt").write_text("2\n3\n")
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(list(self.dlc.iterdir()), [installed])
        self.assertEqual(self.build(), 0)
        self.assertEqual(sorted(p.name for p in self.dlc.iterdir()), ["0100e95004039003", "indices.txt"])
        (source / "indices.txt").unlink()
        self.assertEqual(self.build(), 0)
        self.assertTrue((self.dlc / "0100e95004039001/romfs").is_symlink())
        self.assertFalse((self.dlc / "0100e95004039002").exists())
        self.assertEqual(installed.lstat().st_ino, inode)
        self.assertEqual(user_filter.read_text(), "1\n3\n")

    def test_non_directory_and_dangling_filter_are_preserved(self):
        source = self.dump / "dlc"
        (source / "0100e95004039001/romfs").mkdir(parents=True)
        self.install.mkdir()
        self.dlc.write_text("operator")
        self.assertEqual(self.build(), 0)
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(self.dlc.read_text(), "operator")
        self.dlc.unlink()
        self.dlc.mkdir()
        blocked = self.dlc / "indices.txt"
        blocked.symlink_to(self.root / "missing")
        self.assertEqual(self.build(), 0)
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(list(self.dlc.iterdir()), [blocked])
        self.assertTrue(blocked.is_symlink())

    def test_conflicting_title_does_not_install_filter_or_replace_existing_link(self):
        source = self.dump / "dlc"
        for index in (1, 2):
            (source / f"0100e9500403900{index}/romfs").mkdir(parents=True)
        (source / "indices.txt").write_text("1\n2\n")
        original = self.dlc / "0100e95004039002/romfs"
        original.parent.mkdir(parents=True)
        original.symlink_to(self.root / "missing")
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(list(self.dlc.iterdir()), [original.parent])
        self.assertEqual(self.build(), 0)
        self.assertTrue(original.is_symlink())
        self.assertFalse(original.exists())
        self.assertTrue((self.dlc / "0100e95004039001/romfs").is_symlink())
        self.assertFalse((self.dlc / "indices.txt").exists())

    def test_raw_dump_root_and_explicit_override(self):
        raw = self.dump / "0100e95004039001/0/data/0/romfs"
        raw.mkdir(parents=True)
        source = self.root / "selected"
        chosen = source / "0100e95004039063/romfs"
        chosen.mkdir(parents=True)
        self.assertEqual(self.build("--dlc", source), 0)
        self.assertFalse((self.dlc / "0100e95004039001").exists())
        self.assertTrue((self.dlc / "0100e95004039063/romfs").samefile(chosen))
        self.assertEqual(self.build(), 0)
        self.assertTrue((self.dlc / "0100e95004039001/romfs").samefile(raw))
        self.assertTrue((self.dlc / "0100e95004039063/romfs").samefile(chosen))

    def test_explicit_errors_and_existing_content_are_non_destructive(self):
        source = self.dump / "dlc"
        (source / "0100e95004039062/romfs").mkdir(parents=True)
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(self.build("--dlc", self.root / "missing"), 1)
        self.assertFalse(self.dlc.exists())
        target = self.root / "operator"
        target.mkdir()
        (source / "0100e95004039001/romfs").mkdir(parents=True)
        self.dlc.mkdir()
        (self.dlc / "0100e95004039001").symlink_to(target)
        self.assertEqual(self.build("--dlc", source), 1)
        self.assertEqual(self.build(), 0)
        self.assertEqual(list(target.iterdir()), [])
        self.assertTrue((self.dlc / "0100e95004039001").samefile(target))

    def test_existing_nested_title_and_root_link_are_preserved(self):
        source = self.dump / "dlc"
        (source / "0100e95004039001/romfs").mkdir(parents=True)
        original = self.dlc / "0100E95004039001"
        (original / "0/romfs").mkdir(parents=True)
        self.assertEqual(self.build(), 0)
        self.assertEqual(list(self.dlc.iterdir()), [original])
        self.assertFalse((original / "romfs").exists())
        self.dlc.rename(self.root / "operator")
        self.dlc.symlink_to(self.root / "operator")
        (source / "0100e95004039005/romfs").mkdir(parents=True)
        self.assertEqual(self.build(), 0)
        self.assertTrue(self.dlc.is_symlink())
        self.assertFalse((self.dlc / "0100e95004039005").exists())

    def test_saved_settings_and_one_launch_override(self):
        self.install.mkdir()
        ini = self.install / "nxrt.ini"
        ini.write_text("[aoc]\ndir=from-ini\n")
        (self.install / "launch.env").write_text(
            "NXRT_AOC_DIR=saved root\nNXRT_AOC_LIST=0\nNXRT_INI=nxrt.ini\nMY_SETTING=a=b\n"
            "NXRT_MEMORY_LIMIT_GB=16\n")
        self.assertEqual(self.build("--fps", "30"), 0)
        env = setup.launch_env(self.install)
        self.assertEqual(env["NXRT_AOC_LIST"], "0")
        self.assertEqual(env["MY_SETTING"], "a=b")
        self.assertEqual(env["NXRT_MEMORY_LIMIT_GB"], "16")
        self.assertEqual(ini.read_text(), "[aoc]\ndir=from-ini\n")
        player = self.install / "xc2-play"
        shutil.copy2(ROOT / "tools/run/play-arm64.py", player)
        boot = self.install / "xc2_boot"
        boot.write_text(f"#!{sys.executable}\nimport os, sys\nassert '--dlc' not in sys.argv\n"
                        "print(os.environ['NXRT_AOC_DIR'])\n")
        boot.chmod(0o755)

        def play(*args, **settings):
            return subprocess.check_output([sys.executable, player, *args], text=True, cwd=self.root,
                                           env=settings, timeout=5).strip()

        self.assertEqual(play(), "saved root")
        self.assertEqual(play(NXRT_AOC_DIR="from-env"), "from-env")
        self.assertEqual(play("--dlc", self.dump.name, NXRT_AOC_DIR="from-env"), str(self.dump))
        self.assertEqual(play(), "saved root")
        boot.write_text(f"#!{sys.executable}\nimport os\nfrom pathlib import Path\n"
                        "Path('setup/prefill.log').write_text(os.environ['NXRT_AOC_DIR'])\n")
        with mock.patch.dict(os.environ, NXRT_AOC_DIR="from-env"):
            setup.prefill_package(setup.Runner(self.install, False), ROOT, self.install, sys.executable,
                                  Path("spirv_harness"), self.install / "spirv")
        self.assertEqual((self.install / "setup/prefill.log").read_text(), "from-env")
        self.assertEqual(setup.launch_env(self.install)["NXRT_AOC_DIR"], "saved root")


if __name__ == "__main__":
    unittest.main()
