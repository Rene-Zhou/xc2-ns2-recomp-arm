#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Start the locally linked Arm64 player using its installation's game data and cache."""
import os
from pathlib import Path
import sys


def main():
    install = Path(__file__).resolve().parent
    defaults = install / "launch.env"
    if not defaults.is_file():
        sys.exit(f"Missing {defaults}. Run the Arm64 installer to prepare this installation.")
    env = os.environ.copy()
    for line in defaults.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith("#"):
            name, value = line.split("=", 1)
            env.setdefault(name, value)
    env.setdefault("NXRT_NVN_SHADER_CACHE", str(install / "shader_cache/spirv"))
    env.setdefault("NXRT_FS_SAVE_DIR", str(install / "save"))
    (install / "logs").mkdir(exist_ok=True)
    boot = install / "xc2_boot"
    args = [str(boot), "--exefs", str(install / "exefs"), "--romfs", str(install / "romfs"),
            "--log", str(install / "logs/player.log"), *sys.argv[1:]]
    os.chdir(install)
    os.execve(boot, args, env)


if __name__ == "__main__":
    main()
