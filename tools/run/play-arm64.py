#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Start the locally linked Arm64 player using its installation's game data and cache."""
import argparse
import fcntl
import os
from pathlib import Path
import sys


def main():
    cli = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    cli.add_argument("--fps", choices=("30", "60"))
    cli.add_argument("--dlc", type=Path)
    args, options = cli.parse_known_args()
    install = Path(__file__).resolve().parent
    defaults = install / "launch.env"
    if not defaults.is_file():
        sys.exit(f"Missing {defaults}. Run the Arm64 installer to prepare this installation.")
    state_dir = install / "setup"
    state_dir.mkdir(exist_ok=True)
    with (state_dir / "prepare-cache.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            sys.exit("This installation is in use by another player or setup process.")
        env = os.environ.copy()
        for line in defaults.read_text(encoding="utf-8").splitlines():
            if line and not line.startswith("#"):
                name, value = line.split("=", 1)
                env.setdefault(name, value)
        if args.fps:
            env["NXRT_XC2_FPS"] = "0" if args.fps == "30" else "60"
            env["NXRT_NVN_PRESENT_INTERVAL_HZ"] = args.fps
        if args.dlc:
            if not args.dlc.is_dir():
                cli.error(f"no such DLC directory: {args.dlc}")
            env["NXRT_AOC_DIR"] = str(args.dlc.resolve())
        env.setdefault("NXRT_NVN_SHADER_CACHE", str(install / "shader_cache/spirv"))
        env.setdefault("NXRT_FS_SAVE_DIR", str(install / "save"))
        (install / "logs").mkdir(exist_ok=True)
        boot = install / "xc2_boot"
        if "--gfx" not in options:
            options = ["--gfx", "window", *options]
        args = [str(boot), "--exefs", str(install / "exefs"), "--romfs", str(install / "romfs"),
                "--log", str(install / "logs/player.log"), *options]
        os.chdir(install)
        os.set_inheritable(lock.fileno(), True)
        os.execve(boot, args, env)


if __name__ == "__main__":
    main()
