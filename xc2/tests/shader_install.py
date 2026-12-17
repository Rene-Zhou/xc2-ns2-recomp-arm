# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise both cache passes with the programs from a clean tools installation."""
import argparse
import filecmp
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path


def check_package_inputs(prefix, build):
    """Match files from the unpacked CPack archive to the commit or the locked .NET publish."""
    # The blob comparison below only sees files that made it into the archive.
    # Catch missing F1 build inputs before starting the seven-module build.
    runtime = Path("third_party/fefw-recomp/runtime")
    for required in (runtime / "cmake/menu_fonts.cmake", runtime / "assets/fonts/SkyMenu.ttf",
                     runtime / "assets/fonts/SkyMenuItalic.ttf", runtime / "assets/fonts/SkyMenuHan.otf",
                     Path("licenses/OFL-1.1.txt")):
        if not (prefix / required).is_file():
            raise ValueError(f"missing menu font input or licence in player archive: {required}")

    repo = Path(__file__).resolve().parents[2]
    tree = subprocess.check_output(["git", "-C", repo, "ls-tree", "-rz", "HEAD"])
    blobs = {}
    for entry in tree.split(b"\0"):
        if entry:
            metadata, name = entry.split(b"\t", 1)
            blobs[Path(name.decode())] = metadata.split()[2].decode()

    harness = Path("tools/spirv_harness")
    dotnet = Path(shutil.which("dotnet")).resolve().parent
    external = {Path("licenses/dotnet") / name: dotnet / name for name in ("LICENSE.txt", "ThirdPartyNotices.txt")}
    for name in (build / "published-files.txt").read_text(encoding="utf-8-sig").splitlines():
        external[harness / name] = build / "publish" / name

    count = 0
    for path in prefix.rglob("*"):
        if path.is_symlink():
            raise ValueError(f"unexpected link in player archive: {path.relative_to(prefix)}")
        if path.is_dir():
            continue
        name = path.relative_to(prefix)
        if name in external:
            if not filecmp.cmp(path, external.pop(name), shallow=False):
                raise ValueError(f"published component differs from build output: {name}")
        else:
            source = name
            if name.is_relative_to("licenses/shaders"):
                source = Path("third_party/fefw-recomp/tools/shaders/licenses") / name.relative_to("licenses/shaders")
            oid = blobs.get(source)
            if not oid:
                raise ValueError(f"file has no declared package source: {name}")
            data = path.read_bytes()
            header = f"blob {len(data)}\0".encode()
            if hashlib.new("sha1" if len(oid) == 40 else "sha256", header + data).hexdigest() != oid:
                raise ValueError(f"source in player archive differs from release commit: {name}")
        count += 1
    if external:
        raise ValueError(f"missing published files: {', '.join(map(str, external))}")
    print(f"Verified all {count} files in the unpacked tools archive.", flush=True)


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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--package-build", type=Path, help="verify unpacked files against Git and the .NET publish manifest")
    args = parser.parse_args()
    prefix = args.prefix.resolve()
    if args.package_build:
        check_package_inputs(prefix, args.package_build.resolve())
    with tempfile.TemporaryDirectory() as root:
        check(prefix, Path(root))
