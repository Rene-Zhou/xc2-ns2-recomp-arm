#!/usr/bin/env python3
"""Tests for the Arm64 Plan B lifter patch pipeline (tools/lifter/apply_patches.cmake and tools/lifter/patches).

No game dump and no nxrecomp download: the patch files are checked as text, and the CMake patch runner is driven against
a synthetic source tree in a temporary directory (skipped when cmake or patch is not installed).
"""
import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ci"))

import check_invariants  # noqa: E402

LIFTER = ROOT / "tools" / "lifter"
RUNNER = LIFTER / "apply_patches.cmake"
PATCHES = LIFTER / "patches"

HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
PERSONAL = re.compile(r"(/Users/[^/\s]+|/home/[^/\s]+|[A-Za-z]:\\Users\\|/var/folders/|/private/(tmp|var)/)")


def unified_diff_errors(text):
    """Problems with `text` as a unified diff: file headers, hunk headers and hunk line counts. Lines before the first
    `--- ` header (git `diff`/`index`/`new file` lines, a mail header) are free text, as patch(1) treats them."""
    errors = []
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    i, files = 0, 0
    while i < len(lines):
        line = lines[i]
        if not line.startswith("--- "):
            if line.startswith(("@@", "+++ ")):
                errors.append("line %d: %r outside a file section" % (i + 1, line[:40]))
            i += 1
            continue
        if i + 1 >= len(lines) or not lines[i + 1].startswith("+++ "):
            errors.append("line %d: '---' header without '+++'" % (i + 1))
            i += 1
            continue
        files += 1
        i += 2
        hunks = 0
        while i < len(lines) and lines[i].startswith("@@"):
            m = HUNK.match(lines[i])
            if not m:
                errors.append("line %d: malformed hunk header %r" % (i + 1, lines[i][:40]))
                break
            old = int(m.group(2)) if m.group(2) is not None else 1
            new = int(m.group(4)) if m.group(4) is not None else 1
            hunks += 1
            i += 1
            while (old > 0 or new > 0) and i < len(lines):
                body = lines[i]
                tag = body[:1]
                if tag in (" ", ""):          # context (an empty line is a context line whose space was stripped)
                    old -= 1
                    new -= 1
                elif tag == "-":
                    old -= 1
                elif tag == "+":
                    new -= 1
                elif tag == "\\":
                    pass                      # "\ No newline at end of file"
                else:
                    break
                i += 1
            while i < len(lines) and lines[i].startswith("\\"):
                i += 1
            if old or new:
                errors.append("hunk ending near line %d: counts off by %d old / %d new lines" % (i, old, new))
        if not hunks:
            errors.append("file section ending near line %d has no hunks" % i)
    if not files:
        errors.append("no '--- / +++' file section")
    return errors


class LifterPatchFilesTests(unittest.TestCase):
    def test_patch_runner_exists_and_is_wired_in(self):
        self.assertTrue(RUNNER.is_file(), RUNNER)
        for consumer in (ROOT / "xc2" / "recomp" / "cmake" / "Xc2Lifter.cmake", ROOT / "tools" / "shader" / "CMakeLists.txt"):
            with self.subTest(consumer=consumer.relative_to(ROOT).as_posix()):
                self.assertIn("tools/lifter/apply_patches.cmake", consumer.read_text(encoding="utf-8"))
        lifter = (ROOT / "xc2" / "recomp" / "cmake" / "Xc2Lifter.cmake").read_text(encoding="utf-8")
        self.assertIn("PATCH_COMMAND", lifter, "a fresh FetchContent population must run the patch runner")
        self.assertIn("-DSOURCE_DIR=", lifter, "an existing population must be re-patched at configure time")

    def test_patches_are_ascii_unified_diffs_without_personal_paths(self):
        patches = sorted(PATCHES.glob("*.patch"))
        self.assertTrue(patches, "no patches in %s" % PATCHES)
        numbers = [p.name.split("-", 1)[0] for p in patches]
        self.assertEqual(len(numbers), len(set(numbers)), "two patches share a sequence number: %s" % numbers)
        for patch in patches:
            with self.subTest(patch=patch.name):
                self.assertRegex(patch.name, r"^\d{4}-[a-z0-9][a-z0-9-]*\.patch$")
                raw = patch.read_bytes()
                bad = [i for i, b in enumerate(raw) if b > 0x7f or (b < 0x20 and b not in (0x09, 0x0a))]
                self.assertFalse(bad, "non-ASCII or control byte at offset %s" % bad[:5])
                self.assertNotIn(b"\r\n", raw, "CRLF line endings")
                text = raw.decode("ascii")
                self.assertEqual(unified_diff_errors(text), [])
                for line in text.splitlines():
                    if line.startswith(("--- ", "+++ ")) and not line.endswith("/dev/null"):
                        self.assertRegex(line, r"^(---|\+\+\+) [ab]/\S", "the runner applies with -p1: a/ and b/ prefixes")
                rel = patch.relative_to(ROOT).as_posix()
                self.assertEqual(check_invariants.find_private_path_leaks(rel, text), [])
                self.assertIsNone(PERSONAL.search(text), "personal path in %s" % rel)

    def test_diff_validator_rejects_broken_diffs(self):
        good = "--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@\n a\n-b\n+c\n"
        self.assertEqual(unified_diff_errors(good), [])
        self.assertTrue(unified_diff_errors("--- a/f\n+++ b/f\n@@ -1,3 +1,2 @@\n a\n-b\n+c\n"))
        self.assertTrue(unified_diff_errors("--- a/f\n@@ -1 +1 @@\n-a\n+b\n"))
        self.assertTrue(unified_diff_errors("just text\n"))


def _diff(path, old, new):
    """A unified diff of `path` (relative, applied with -p1) from the lines `old` to the lines `new` (same length)."""
    out = ["--- a/%s" % path, "+++ b/%s" % path, "@@ -1,%d +1,%d @@" % (len(old), len(new))]
    for o, n in zip(old, new):
        if o == n:
            out.append(" " + o)
        else:
            out += ["-" + o, "+" + n]
    return "\n".join(out) + "\n"


@unittest.skipUnless(shutil.which("cmake") and shutil.which("patch"), "needs cmake and patch on PATH")
class ApplyPatchesRunnerTests(unittest.TestCase):
    """apply_patches.cmake on a synthetic tree: 0003 and 0004 apply in order, a re-run is a no-op, and an edited 0004 is
    reversed (from the copy the runner kept) and applied again. 0001 / 0002 are baked into the pinned archive and must be
    ignored."""

    BASE = ["alpha", "beta", "gamma", "delta", "epsilon"]
    AFTER_0003 = ["alpha", "BETA", "gamma", "delta", "epsilon"]
    AFTER_0004 = ["alpha", "BETA", "gamma", "DELTA", "epsilon"]
    AFTER_0004_V2 = ["alpha", "BETA", "gamma", "delta-v2", "epsilon-v2"]

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.patch_dir = base / "patches"
        self.source = base / "src"
        (self.source / "recomp").mkdir(parents=True)
        self.patch_dir.mkdir()
        self.target = self.source / "recomp" / "synthetic.txt"
        self.target.write_text("\n".join(self.BASE) + "\n", encoding="ascii")
        rel = "recomp/synthetic.txt"
        # Would fail to apply (wrong context): the runner must not touch 0001 / 0002.
        (self.patch_dir / "0002-baked-into-archive.patch").write_text(_diff(rel, ["nope"] * 5, ["NOPE"] * 5), encoding="ascii")
        (self.patch_dir / "0003-native-arm64-build.patch").write_text(_diff(rel, self.BASE, self.AFTER_0003), encoding="ascii")
        (self.patch_dir / "0004-second.patch").write_text(_diff(rel, self.AFTER_0003, self.AFTER_0004), encoding="ascii")
        (self.patch_dir / "README.txt").write_text("not a patch\n", encoding="ascii")

    def tearDown(self):
        self.tmp.cleanup()

    def run_runner(self):
        return subprocess.run(
            ["cmake", "-DPATCH_PROG=%s" % shutil.which("patch"), "-DPATCH_DIR=%s" % self.patch_dir,
             "-DSOURCE_DIR=%s" % self.source, "-P", str(RUNNER)],
            capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)

    def lines(self):
        return self.target.read_text(encoding="ascii").splitlines()

    def stamp(self, name):
        return (self.source / ".nxrecomp_patches" / (name + ".sha256")).read_text(encoding="ascii").strip()

    def test_apply_rerun_and_reapply_updated_patch(self):
        first = self.run_runner()
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        self.assertEqual(self.lines(), self.AFTER_0004)
        for name in ("0003-native-arm64-build.patch", "0004-second.patch"):
            self.assertEqual(self.stamp(name), hashlib.sha256((self.patch_dir / name).read_bytes()).hexdigest())
            self.assertEqual((self.source / ".nxrecomp_patches" / name).read_bytes(), (self.patch_dir / name).read_bytes())
        self.assertFalse((self.source / ".nxrecomp_patches" / "0002-baked-into-archive.patch.sha256").exists())

        before = self.target.read_bytes()
        stamps = sorted(p.name for p in (self.source / ".nxrecomp_patches").iterdir())
        second = self.run_runner()
        self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
        self.assertEqual(self.target.read_bytes(), before, "a second run changed the tree")
        self.assertEqual(sorted(p.name for p in (self.source / ".nxrecomp_patches").iterdir()), stamps)
        self.assertEqual(sorted(p.name for p in self.target.parent.iterdir()), ["synthetic.txt"], "stray .orig / .rej files")

        updated = self.patch_dir / "0004-second.patch"
        updated.write_text(_diff("recomp/synthetic.txt", self.AFTER_0003, self.AFTER_0004_V2), encoding="ascii")
        third = self.run_runner()
        self.assertEqual(third.returncode, 0, third.stdout + third.stderr)
        self.assertEqual(self.lines(), self.AFTER_0004_V2, "the old 0004 was not reversed before the new one applied")
        self.assertEqual(self.stamp("0004-second.patch"), hashlib.sha256(updated.read_bytes()).hexdigest())
        self.assertEqual(self.stamp("0003-native-arm64-build.patch"), hashlib.sha256((self.patch_dir / "0003-native-arm64-build.patch").read_bytes()).hexdigest())
        self.assertEqual(sorted(p.name for p in self.target.parent.iterdir()), ["synthetic.txt"], "stray .orig / .rej files")

        fourth = self.run_runner()
        self.assertEqual(fourth.returncode, 0, fourth.stdout + fourth.stderr)
        self.assertEqual(self.lines(), self.AFTER_0004_V2)

    def test_upgrade_from_unstamped_0003(self):
        name = "0003-native-arm64-build.patch"
        patch = self.patch_dir / name
        subprocess.run(["patch", "-p1", "-i", str(patch)], cwd=self.source, check=True,
                       capture_output=True, stdin=subprocess.DEVNULL)
        for _ in range(2):
            result = self.run_runner()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(self.lines(), self.AFTER_0004)
            self.assertEqual(self.stamp(name), hashlib.sha256(patch.read_bytes()).hexdigest())
            self.assertEqual((self.source / ".nxrecomp_patches" / name).read_bytes(), patch.read_bytes())

    def test_partial_legacy_patch_is_not_adopted_or_modified(self):
        name = "0003-native-arm64-build.patch"
        patch = self.patch_dir / name
        with patch.open("a", encoding="ascii") as stream:
            stream.write(_diff("other", ["original"], ["patched"]))
        (self.source / "other").write_text("patched\n", encoding="ascii")
        self.assertNotEqual(self.run_runner().returncode, 0)
        self.assertEqual(self.lines(), self.BASE)
        self.assertEqual((self.source / "other").read_text(), "patched\n")
        self.assertFalse(list((self.source / ".nxrecomp_patches").iterdir()))
        self.assertFalse(list(self.source.rglob("*.rej")))

    def test_patch_that_does_not_apply_fails_the_configure(self):
        (self.patch_dir / "0005-broken.patch").write_text(
            _diff("recomp/synthetic.txt", ["x", "y", "z"], ["X", "Y", "Z"]), encoding="ascii")
        result = self.run_runner()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("0005-broken.patch", result.stdout + result.stderr)
        self.assertEqual(self.lines(), self.AFTER_0004, "patches before the broken one still apply")

    def test_runner_requires_its_arguments(self):
        result = subprocess.run(["cmake", "-DPATCH_DIR=%s" % self.patch_dir, "-P", str(RUNNER)],
                                capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("PATCH_PROG", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
