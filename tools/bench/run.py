"""Interleave two xc2_boot configurations on Linux, using private run directories."""

import argparse
import csv
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time


def read(path):
    try:
        return path.read_text().strip()
    except OSError:
        return ""


def gpu_ns(pid):
    # A client can appear under multiple file descriptors.
    clients = {}
    for fd in Path(f"/proc/{pid}/fdinfo").glob("*"):
        info = read(fd)
        client = re.search(r"drm-client-id:\s*(\d+)", info)
        engine = re.search(r"drm-engine-gpu:\s*(\d+)", info)
        if client and engine:
            clients[client[1]] = int(engine[1])
    return sum(clients.values()) if clients else None


def sensors(root=Path("/sys/class")):
    paths = {}
    for device in sorted((root / "devfreq").glob("*")):
        for field in ("cur_freq", "governor"):
            paths[f"{device.name}.{field}"] = device / field
    for zone in sorted((root / "thermal").glob("thermal_zone*")):
        paths[f"{zone.name}.{read(zone / 'type')}.temp"] = zone / "temp"
    return paths


def wait_for_log(child, path, start, deadline):
    # log.cpp sets g_t0 immediately before opening the fresh boot.log. File
    # creation precedes buffered output, which may take many lines to flush.
    lower = start
    while child.poll() is None:
        before = time.monotonic()
        if path.exists():
            upper = time.monotonic()
            return (lower + upper) / 2, upper - lower
        if before >= deadline:
            break
        lower = before
        time.sleep(0.001)
    return None, None


def acquire_lock(lock):
    while True:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return
        except BlockingIOError:
            print("waiting for install lock", flush=True)
            time.sleep(5)


def measure(command, env, out, timeout, sample, lock):
    paths = sensors() if sample else {}
    with (out / "console.log").open("w") as log, (out / "samples.csv").open("w", newline="") as data:
        writer = csv.writer(data)
        writer.writerow(["seconds", "monotonic_s", "drm_ns", *paths])
        start = time.monotonic()
        # Inherit the lock so an interrupted runner cannot leave an unlocked game.
        child = subprocess.Popen(command, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT,
                                 pass_fds=(lock.fileno(),))
        origin = span = None
        reason = "interrupted"
        try:
            origin, span = wait_for_log(child, out / "boot.log", start, start + timeout)
            tick = time.monotonic()
            while child.poll() is None:
                now = time.monotonic()
                if now >= start + timeout:
                    reason = "timeout"
                    break
                writer.writerow([now - start, now, gpu_ns(child.pid), *(read(p) for p in paths.values())])
                data.flush()
                tick += 1
                try:
                    child.wait(timeout=max(0, min(tick, start + timeout) - time.monotonic()))
                except subprocess.TimeoutExpired:
                    continue
            else:
                reason = "exit"
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
            result = dict(rc=child.returncode, stop=reason, mono_start=start,
                          mono_log_origin=origin, log_poll_span_s=span,
                          elapsed=time.monotonic() - start)
            (out / "result.json").write_text(json.dumps(result, indent=2))
        if reason != "exit" or child.returncode:
            raise SystemExit(f"{out}: {result}")


def run(args, out, binary, overrides, lock):
    install = args.install
    out.mkdir()
    for name in ("nxrt.ini", "controls.ini", "shader_order.txt"):
        shutil.copy(install / name, out)
    shutil.copytree(install / "save", out / "save")
    for name in ("keys.bin", "cache.bin"):
        shutil.copy(args.pipeline / name, out)
    cache = out / "host-cache"
    cache.mkdir()
    if args.mesa:
        subprocess.run(["cp", "-a", "--reflink=auto", args.mesa, cache / "mesa_shader_cache"], check=True)
    env = os.environ.copy()
    for line in (install / "launch.env").read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            key, value = line.split("=", 1)
            env[key] = value
    env.update(XDG_RUNTIME_DIR=f"/run/user/{os.getuid()}", DISPLAY=":0", WAYLAND_DISPLAY="gamescope-0",
               SDL_VIDEO_DRIVER="wayland", NXRT_GFX_VALIDATION="0")
    env.update(overrides)
    env.update(XDG_CACHE_HOME=str(cache), MESA_SHADER_CACHE_DIR=str(cache),
               NXRT_NVN_BC7_CACHE=str(out / "bc7_cache"), XC2_NO_INPUT="1",
               NXRT_GFX_LOG_FPS="1", XC2_PRESS=args.events, NXRT_FS_SAVE_DIR=str(out / "save"),
               NXRT_NVN_FRAME_CSV=str(out / "frame.csv"), NXRT_NVN_PIPELINE_CACHE=str(out / "cache.bin"),
               NXRT_NVN_PIPELINE_KEYS=str(out / "keys.bin"), NXRT_DIAG_SOAK_CSV=str(out / "soak.jsonl"),
               NXRT_DIAG_SOAK_INTERVAL_S="2")
    # The runtime resolves some files against the executable directory.
    exe = out / "xc2_boot"
    subprocess.run(["cp", "--reflink=auto", binary, exe], check=True)
    try:
        digest = hashlib.sha256()
        with exe.open("rb") as data:
            for chunk in iter(lambda: data.read(1024 * 1024), b""):
                digest.update(chunk)
        (out / "binary.sha256").write_text(digest.hexdigest() + "\n")
        measure([exe, "--gfx", "window", "--exefs", install / "exefs", "--romfs", install / "romfs",
                 "--log", out / "boot.log"], env, out, args.timeout, args.sample, lock)
    finally:
        exe.unlink()


def main():
    root = Path.home() / "xc2-dev"
    source = root / "build/retail-runs"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--install", type=Path, default=root / "install")
    parser.add_argument("--pipeline", type=Path, default=source / "turnip-cache")
    parser.add_argument("--mesa", type=Path, help="seed mesa_shader_cache directory")
    parser.add_argument("--route", type=Path, default=source / "route-225.txt")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--cooldown", type=int, default=25, help="seconds between runs")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--seconds", type=int, help="QUIT time (default timeout minus 5)")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--sample", action="store_true", help="include sysfs sensors")
    parser.add_argument("--env", action="append", default=[], help="shared KEY=VALUE")
    for side in ("a", "b"):
        parser.add_argument("--" + side, required=True, help="arm label")
        parser.add_argument("--" + side + "-bin", type=Path)
        parser.add_argument("--" + side + "-env", action="append", default=[], help="arm KEY=VALUE")
    args = parser.parse_args()
    args.install = args.install.resolve()
    if args.seconds is None:
        args.seconds = args.timeout - 5
    if args.cooldown < 0:
        parser.error("cooldown must be nonnegative")
    if args.runs < 1 or not 0 < args.seconds < args.timeout or args.a == args.b:
        parser.error("use distinct labels, positive runs and 0 < seconds < timeout")
    arms = {}
    for side, label, binary, settings in (("A", args.a, args.a_bin, args.a_env),
                                          ("B", args.b, args.b_bin, args.b_env)):
        binary = (binary or args.install / "xc2_boot").resolve(strict=True)
        overrides = dict(item.split("=", 1) for item in args.env + settings)
        arms[side] = (label, binary, overrides)
    events = [e.strip() for e in args.route.read_text().strip().split(",") if e.strip()]
    events = [e for e in events if not e.startswith("QUIT") and
              float(e.split("@")[1].split("+")[0]) < args.seconds - 0.5]
    args.events = ",".join(events + [f"QUIT@{args.seconds}"])
    output = args.out.resolve()
    output.mkdir(parents=True)
    args.order = ["BA" if i % 2 else "AB" for i in range(args.runs)]
    (output / "experiment.json").write_text(json.dumps(vars(args), default=str, indent=2))
    for i, order in enumerate(args.order):
        for position, side in enumerate(order):
            label, binary, overrides = arms[side]
            out = output / f"{side}-{i+1:03}"
            if i or position:
                time.sleep(args.cooldown)
            with (args.install / "setup/prepare-cache.lock").open("a") as lock:
                acquire_lock(lock)
                if subprocess.run(["pgrep", "-x", "xc2_boot"], stdout=subprocess.DEVNULL).returncode != 1:
                    raise SystemExit("Cannot confirm xc2_boot is idle")
                print(out, label, flush=True)
                run(args, out, binary, overrides, lock)


if __name__ == "__main__":
    main()
