# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise both cache passes with the programs from a clean tools installation."""
import hashlib
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path


def make_archive(path):
    # Self-authored SM86 compute shader with one unpredicated EXIT instruction.
    code = ((7 << 87) | (7 << 12) | 0x94D).to_bytes(16, "little")
    record = bytearray(0x1000)
    struct.pack_into("<II", record, 0, 0x98761234, 201)
    struct.pack_into("<I", record, 0x38, len(code))
    struct.pack_into("<I", record, 0x44, len(code))
    struct.pack_into("<H", record, 0x56, 5)
    record.extend(code)
    compressed = zlib.compress(record)
    header = bytearray(0x30)
    struct.pack_into("<4sIIII", header, 0, b"xbc1", 1, len(record), len(compressed), zlib.crc32(record))
    header[0x14:0x18] = b"test"
    path.write_bytes(header + compressed)
    return hashlib.sha1(code).hexdigest()[:16]


def check(prefix, root):
    archive = root / "fixture.ard"
    digest = make_archive(archive)
    cache = root / "cache"
    builder = prefix / "tools/shader/cache/build_cache.py"
    harness = prefix / "tools/spirv_harness/spirv_harness"
    cmd = [sys.executable, str(builder), "--ard", str(archive), "--harness", str(harness),
           "--cache", str(cache), "--jobs", "1", "--no-val"]
    subprocess.run(cmd, check=True, cwd=root)
    shader = cache / (digest + ".spv")
    rows = cache / "results.tsv"
    if shader.read_bytes()[:4] != bytes.fromhex("03022307") or digest not in rows.read_text():
        raise ValueError("installed translator did not produce SPIR-V and its descriptor row")
    snapshot = [(p.read_bytes(), p.stat().st_mtime_ns) for p in (shader, rows)]
    subprocess.run(cmd, check=True, cwd=root)
    if snapshot != [(p.read_bytes(), p.stat().st_mtime_ns) for p in (shader, rows)]:
        raise ValueError("second scan rewrote the installed shader or its descriptor row")

    # Interrupted between publishing the shader and publishing its descriptor row.
    rows.write_text(rows.read_text().splitlines()[0] + "\n")
    subprocess.run(cmd, check=True, cwd=root)
    if digest not in rows.read_text() or shader.read_bytes() != snapshot[0][0]:
        raise ValueError("retry did not recover the shader descriptor")

    install = root / "install"
    (install / "romfs").mkdir(parents=True)
    (install / "romfs/bf2.ard").write_bytes(archive.read_bytes())
    setup = prefix / "tools/setup/xc2_setup.py"
    result = subprocess.run([sys.executable, str(setup), "--prepare-cache", "--install",
                             str(install), "--jobs", "1"], cwd=root, capture_output=True, text=True)
    log = (install / "setup/setup.log").read_text()
    if (result.returncode == 0 or "locally linked executable" not in log
            or (install / "build/prefilled").exists()
            or not (install / "shader_cache/spirv" / shader.name).is_file()):
        raise ValueError("setup did not preserve archive progress at the missing runtime: " + log[-2000:])


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root:
        check(Path(sys.argv[1]).resolve(), Path(root))
