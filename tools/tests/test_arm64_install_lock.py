# SPDX-License-Identifier: GPL-3.0-or-later
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SETUP = ROOT / "tools/setup/xc2_setup.py"


@unittest.skipUnless(sys.platform in ("linux", "darwin"), "POSIX installation")
class InstallationLockTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.install = Path(temp.name)
        self.player = self.install / "xc2-play"
        shutil.copy2(ROOT / "tools/run/play-arm64.py", self.player)
        (self.install / "setup").mkdir()
        (self.install / "logs").mkdir()
        (self.install / "launch.env").write_text("")

    def write_boot(self, code):
        boot = self.install / "xc2_boot"
        boot.write_text(f"#!{sys.executable}\n" + code)
        boot.chmod(0o755)

    def assert_busy(self, argv):
        result = subprocess.run(argv, capture_output=True, text=True, input="", timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("installation is in use", result.stderr)

    def test_player_excludes_player_and_setup_through_exec(self):
        self.write_boot(
            "import sys\nfrom pathlib import Path\n"
            "with Path('starts').open('a') as starts: starts.write('started\\n')\n"
            "print('ready', flush=True)\nsys.stdin.readline()\n"
        )
        launch = [sys.executable, self.player]
        log_paths = [self.install / path for path in ("setup/setup.log", "setup/status.json",
                                                       "setup/prefill.log", "logs/player.log")]
        for path in log_paths:
            path.write_bytes(b"active session")
        with subprocess.Popen(launch, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as first:
            try:
                self.assertEqual(first.stdout.readline().strip(), "ready")
                self.assert_busy(launch)
                for mode in ("--prepare-cache", "--install-arm64"):
                    self.assert_busy([sys.executable, SETUP, mode, "--install", self.install])
                for path in log_paths:
                    self.assertEqual(path.read_bytes(), b"active session")
            finally:
                first.communicate("\n", timeout=5)
        self.assertEqual((self.install / "starts").read_text(), "started\n")
        subprocess.run(launch, input="\n", text=True, capture_output=True, check=True, timeout=5)
        self.assertEqual((self.install / "starts").read_text(), "started\nstarted\n")

    def test_window_default_and_explicit_headless(self):
        self.write_boot("import sys\nprint(' '.join(sys.argv[1:]))\n")
        for options, expected in (([], "window"), (["--gfx", "headless"], "headless")):
            with self.subTest(options=options):
                result = subprocess.run([sys.executable, self.player, *options], capture_output=True,
                                        text=True, check=True)
                args = result.stdout.split()
                self.assertEqual(args.count("--gfx"), 1)
                self.assertEqual(args[args.index("--gfx") + 1], expected)

    def test_native_frame_rate_survives_prefill_and_player_override(self):
        spec = importlib.util.spec_from_file_location("xc2_setup", SETUP)
        setup = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(setup)
        self.write_boot(
            "import os, sys\nassert '--fps' not in sys.argv and '--gfx' in sys.argv\n"
            "print(os.environ['NXRT_XC2_FPS'], os.environ['NXRT_NVN_PRESENT_INTERVAL_HZ'])\n"
        )

        def play(*args):
            return subprocess.check_output([sys.executable, self.player, *args], env={}, text=True).strip()

        def prefill(runner, kit, install, *args, **kwargs):
            setup.launch_env(install)
            return True

        for mode, options, expected in (("--install-arm64", [], "60 60"),
                                        ("--install-arm64", ["--fps", "30"], "0 30"),
                                        ("--prepare-cache", [], "0 30"),
                                        ("--prepare-cache", ["--fps", "60"], "60 60")):
            args = [str(SETUP), mode, "--install", str(self.install), *options]
            with self.subTest(args=args), mock.patch.object(sys, "argv", args), \
                 mock.patch.object(sys, "platform", "linux"), \
                 mock.patch.object(setup, "native_build", return_value=True), \
                 mock.patch.object(setup, "step_shaders_package", prefill):
                self.assertEqual(setup.native_setup(), 0)
                self.assertEqual(play("--fps", "30"), "0 30")
                self.assertEqual(play("--fps", "60"), "60 60")
                self.assertEqual(play(), expected)

    def test_metal_preparation_after_completed_shader_setup(self):
        spec = importlib.util.spec_from_file_location("xc2_setup", SETUP)
        setup = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(setup)
        args = [str(SETUP), "--prepare-cache", "--install", str(self.install)]
        for platform, rc in (("darwin", 0), ("darwin", 2), ("linux", 0)):
            with self.subTest(platform=platform, rc=rc), mock.patch.object(sys, "argv", args), \
                 mock.patch.object(sys, "platform", platform), \
                 mock.patch.object(setup, "step_shaders_package", return_value=True), \
                 mock.patch.object(setup.Runner, "run", return_value=rc) as run:
                self.assertEqual(setup.native_setup(), 0)
                if platform == "linux":
                    run.assert_not_called()
                    continue
                self.assertEqual(run.call_args.args[0][:2], [self.install.resolve() / "xc2_boot", "--warm-pipeline-cache"])
                self.assertEqual(run.call_args.kwargs["cwd"], self.install.resolve())
                status = json.loads((self.install / "setup/status.json").read_text())
                self.assertEqual(status["state"], "done")
                self.assertEqual("at launch" in status["note"], rc != 0)

    def test_installer_and_prefill_share_the_open_lock(self):
        spec = importlib.util.spec_from_file_location("xc2_setup", SETUP)
        setup = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(setup)
        (self.install / "exefs").mkdir()
        for name in ("rtld", "main"):
            (self.install / "exefs" / name).touch()
        self.write_boot(
            "import fcntl, os\nfrom pathlib import Path\n"
            "fd = int(os.environ['TEST_INSTALL_LOCK_FD'])\n"
            "import sys\nassert sys.argv[sys.argv.index('--gfx') + 1] == 'headless'\n"
            "assert os.path.samestat(os.fstat(fd), Path('setup/prepare-cache.lock').stat())\n"
            "fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
            "Path('setup/prefill.log').write_text('first frame with 16+ draws\\n')\n"
        )

        def run_prefill(runner, kit, install, py, jobs, native):
            self.assert_busy([sys.executable, self.player])
            with mock.patch.dict(os.environ, TEST_INSTALL_LOCK_FD=str(runner.pass_fds[0])):
                note = setup.prefill_package(runner, kit, install, py, Path("spirv_harness"), install / "spirv")
            self.assertIn("archive manifest covers 0/", note)
            self.assertIn("first frame", (install / "setup/prefill.log").read_text())
            return False

        args = [str(SETUP), "--prepare-cache", "--install", str(self.install), "--repo", str(self.install)]
        with mock.patch.object(sys, "argv", args), mock.patch.object(setup, "step_shaders_package", run_prefill):
            self.assertEqual(setup.native_setup(), 1)


if __name__ == "__main__":
    unittest.main()
