# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate seven self-authored NSOs to exercise the player-facing build and boot."""
import hashlib
import json
import struct
import subprocess
import sys
from pathlib import Path

import lz4.block
from shader_install import make_archive


def make_module(name, sites):
    bases = {"main": 0x7100000000, "sdk": 0x7500000000, "rtld": 0x7700000000}
    hooks = []
    table = sites / ("sites-" + name + ".txt")
    if table.is_file():
        for line in table.read_text().splitlines():
            fields = line.partition("#")[0].split()
            if fields:
                address = int(fields[1], 16)
                if bases[name] <= address < bases[name] + 0x40000000:
                    hooks.append(address - bases[name])
    # End every hook-rooted function straight away. Align segments to 16 KiB
    # so the guest protections are representable on both native hosts.
    ret = 0xD65F03C0
    code = bytearray(max([0x100, *hooks]) + 4)
    for pos in hooks:
        struct.pack_into("<I", code, pos, ret)
    if name == "rtld":
        # svc GetSystemTick; cmp x0,#0; cset x0,ne; movz x8,#0x71,lsl #32;
        # add x8,x8,#8; br x8 (tail call to the lifted main module).
        words = (0xD40003C1, 0xF100001F, 0x9A9F07E0, 0xD2C00E28, 0x91002108, 0xD61F0100)
    elif name == "main":
        words = (0x91005800, ret)  # add x0,x0,#22; ret
    else:
        words = (ret,)
    struct.pack_into("<II", code, 0, 0x14000002, 0x60)  # b +8; MOD0 offset
    struct.pack_into("<" + "I" * len(words), code, 8, *words)
    ro_addr = (len(code) + 0x3fff) & ~0x3fff
    data_addr = ro_addr + 0x4000
    struct.pack_into("<4siiii", code, 0x60, b"MOD0", data_addr - 0x60,
                     data_addr + 0x100 - 0x60, data_addr + 0x100 - 0x60, -0x60)
    ro = bytearray(0x100)
    struct.pack_into("<IBBHQQ", ro, 24, 1, 0x12, 0, 1, 8, 4 * len(words))
    ro[48:54] = b"\0test\0"
    data = bytearray(0x100)
    struct.pack_into("<QQQQQQ", data, 0, 6, ro_addr, 5, ro_addr + 48, 10, 6)
    header = bytearray(0x100)
    header[:4] = b"NSO0"
    struct.pack_into("<I", header, 12, 1)
    payload = bytearray()
    for i, (segment, address) in enumerate(((code, 0), (ro, ro_addr), (data, data_addr))):
        packed = lz4.block.compress(bytes(segment), store_size=False) if i == 0 else segment
        struct.pack_into("<III", header, 0x10 + 16 * i, len(header) + len(payload), address, len(segment))
        struct.pack_into("<I", header, 0x60 + i * 4, len(packed))
        header[0xa0 + i * 32:0xc0 + i * 32] = hashlib.sha256(segment).digest()
        payload += packed
    return header + payload


if __name__ == "__main__":
    kit, root = map(Path, sys.argv[1:3])
    window = sys.argv[3:] == ["--window"]
    out = root / "dump/exefs"
    romfs = root / "dump/romfs"
    dest = root / "player"
    out.mkdir(parents=True)
    romfs.mkdir()
    for name in ("rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "sdk"):
        (out / name).write_bytes(make_module(name, kit / "xc2/sites"))
    digest = make_archive(romfs / "bf2.ard")
    setup = [sys.executable, str(kit / "tools/setup/xc2_setup.py"), "--install-arm64",
             "--install", str(dest), "--exefs", str(out), "--romfs", str(romfs)]
    result = subprocess.run(setup, cwd=root)
    status = json.loads((dest / "setup/status.json").read_text())
    if result.returncode != 1 or status["state"] != "failed" or status["step"] != "shaders":
        raise ValueError("expected the headless test program to stop at prefill: " + str(status))
    if [s["state"] for s in status["steps"]] != ["done", "done", "failed"]:
        raise ValueError("expected successful ingest and local executable build: " + str(status))
    if not (dest / "shader_cache/spirv" / (digest + ".spv")).is_file() or (dest / "build/prefilled").exists():
        raise ValueError("incorrect archive or prefill state")
    boot_log = (dest / "setup/prefill.log").read_text()
    if "shader cache " not in boot_log or ": 1 records" not in boot_log:
        raise ValueError("the installed runtime did not open the translated shader index: " + boot_log[-1000:])
    if "rtld returned 23; svc: 1 calls, 1 distinct, 0 unknown" not in boot_log:
        raise ValueError("guest syscall or cross-module call failed: " + boot_log[-1000:])

    # Run the installed player from outside its own directory. It must reopen
    # the translated archive shader without changing it or rerunning setup.
    shader = dest / "shader_cache/spirv" / (digest + ".spv")
    before = (shader.stat().st_mtime_ns, shader.read_bytes())
    result = subprocess.run([dest / "xc2-play", *([] if window else ["--gfx", "headless"])], cwd=root)
    log = (dest / "logs/player.log").read_text()
    if result.returncode != 23 or ": 1 records" not in log or "rtld returned 23;" not in log:
        raise ValueError("second launch did not reuse the installed cache: " + log[-1000:])
    if window and "swapchain " not in log:
        raise ValueError("the windowed player did not create its swapchain: " + log[-1000:])
    if before != (shader.stat().st_mtime_ns, shader.read_bytes()):
        raise ValueError("second launch modified the translated shader")
