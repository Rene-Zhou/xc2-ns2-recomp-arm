"""Summarize present intervals, DRM GPU time and soak counters by arm."""

import argparse
from bisect import bisect_right
import csv
import json
import math
from pathlib import Path
import re
from statistics import mean, median


def percentile(ordered, p):
    """Nearest rank on a sorted, nonempty sequence, matching Batch 5."""
    return ordered[math.ceil(len(ordered) * p / 100) - 1]


def correlation(pairs):
    if len(pairs) < 2:
        return None
    xs, ys = zip(*pairs)
    x0, y0 = mean(xs), mean(ys)
    xx = sum((x - x0) ** 2 for x in xs)
    yy = sum((y - y0) ** 2 for y in ys)
    if xx and yy:
        return sum((x - x0) * (y - y0) for x, y in pairs) / math.sqrt(xx * yy)
    return None


def read_run(path):
    with (path / "boot.log").open(errors="replace") as log:
        for line in log:
            match = re.search(r"\[\s*([0-9.]+).*?frame csv .*?its time 0", line)
            if match:
                offset = float(match[1])
                break
        else:
            raise ValueError(f"{path}: no frame CSV time origin")
    result_path = path / "result.json"
    result = json.loads(result_path.read_text()) if result_path.exists() else {}
    origin = result.get("mono_log_origin")
    with (path / "frame.csv").open() as data:
        ends = [float(row["end_ms"]) / 1000 for row in csv.DictReader(data)]
    # The marker is emitted after the first present returns. Legacy captures
    # lack the log clock anchor, so preserve their original window convention.
    if origin is not None and ends:
        offset -= ends[0]
    times = [offset + end for end in ends]
    draws = []
    if (path / "soak.jsonl").exists():
        with (path / "soak.jsonl").open() as data:
            for line in data:
                row = json.loads(line)
                if 0 < row["frame"] <= len(times) and "nvn.cnt.draws" in row:
                    draws.append((row["frame"], row["nvn.cnt.draws"]))
    samples = []
    if (path / "samples.csv").exists():
        with (path / "samples.csv").open() as data:
            for row in csv.DictReader(data):
                if row["drm_ns"]:
                    values = {k: float(v) for k, v in row.items()
                              if k.endswith((".cur_freq", ".temp")) and v}
                    if "monotonic_s" in row:
                        if origin is None:
                            raise ValueError(f"{path}: missing monotonic log origin")
                        seconds = float(row["monotonic_s"]) - origin
                    else:
                        seconds = float(row["seconds"])
                    samples.append((seconds, int(row["drm_ns"]), values))
    elif (path / "render-hw.jsonl").exists():
        start = origin if origin is not None else result["mono_start"]
        with (path / "render-hw.jsonl").open() as data:
            for line in data:
                row = json.loads(line)
                if "drm_ns" in row:
                    samples.append((row["mono"] - start, row["drm_ns"], {}))
    return times, draws, samples


def analyze(runs, window=None, refresh=118.7, target=60, extra=1):
    """Pool intervals, but give every run one vote in the FPS median."""
    intervals, rates, gpu, draws = [], [], [], []
    pairs = {}
    for times, counters, samples in runs:
        if len(times) < 2 or any(y < x for x, y in zip(times, times[1:])):
            raise ValueError("missing or unordered presents")
        lo, hi = window or (times[0], times[-1])
        if window and (times[0] > lo or times[-1] < hi):
            raise ValueError(f"window {lo}–{hi} outside capture {times[0]:.3f}–{times[-1]:.3f}")
        selected = [t for t in times if lo <= t <= hi]
        if len(selected) < 2 or selected[-1] == selected[0]:
            raise ValueError("insufficient presents")
        rates.append((len(selected) - 1) / (selected[-1] - selected[0]))
        intervals.extend((b - a) * 1000 for a, b in zip(selected, selected[1:]))
        counts = [(n, d) for n, d in counters if lo <= times[n - 1] <= hi]
        if len(counts) >= 2:
            n, d = counts[0]
            m, e = counts[-1]
            if m > n and e >= d:
                draws.append((e - d) / (m - n))
        points = [(bisect_right(times, t), ns, sensors) for t, ns, sensors in samples if lo <= t <= hi]
        total_ms = frames = 0
        for (i, a, _), (j, b, sensors) in zip(points, points[1:]):
            if j <= i or b < a:
                continue
            ms = (b - a) / 1e6
            total_ms += ms
            frames += j - i
            for name, value in sensors.items():
                pairs.setdefault(name, []).append((value, ms / (j - i)))
        if frames:
            gpu.append(total_ms / frames)
    intervals.sort()
    tick = 1000 / refresh
    goal = 1000 / target
    threshold = goal + extra * tick
    gpu_ms = mean(gpu) if len(gpu) == len(runs) else None
    draw_count = mean(draws) if len(draws) == len(runs) else None
    summary = dict(runs=len(rates), intervals=len(intervals), median_fps=median(rates),
                   min_fps=min(rates), max_fps=max(rates),
                   p50_ms=percentile(intervals, 50), p95_ms=percentile(intervals, 95),
                   p99_ms=percentile(intervals, 99), gpu_ms=gpu_ms, draws_per_frame=draw_count,
                   gpu_us_per_draw=gpu_ms * 1000 / draw_count if draw_count and gpu_ms is not None else None,
                   target_ms=goal, refresh_hz=refresh, threshold_ms=threshold,
                   stutters=sum(x > threshold + 1e-8 for x in intervals),
                   hit_pct=100 * sum(abs(x - goal) <= tick / 2 + 1e-8 for x in intervals) / len(intervals))
    return summary, {name: (len(values), correlation(values)) for name, values in pairs.items()}


def table(out, name, rows):
    def fmt(value):
        if value is None:
            return ""
        if isinstance(value, float):
            return f"{value:.3f}"
        return str(value)

    header = list(rows[0])
    with (out / f"{name}.csv").open("w", newline="") as data:
        writer = csv.writer(data)
        writer.writerow(header)
        writer.writerows(row.values() for row in rows)
    with (out / f"{name}.md").open("w") as data:
        for fields in [header, ["---"] * len(header), *(row.values() for row in rows)]:
            line = "| " + " | ".join(fmt(v).replace("|", "\\|") for v in fields) + " |"
            print(line, file=data)
            if name == "summary":
                print(line)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("experiment", nargs="?", type=Path, help="runner output directory")
    parser.add_argument("--arm", nargs="+", action="append", help="LABEL RUN_DIR [RUN_DIR ...]")
    parser.add_argument("--window", action="append", help="NAME:START:END in seconds, or whole")
    parser.add_argument("--refresh", type=float, default=118.7)
    parser.add_argument("--target", type=float, default=60, help="target FPS")
    parser.add_argument("--extra", type=float, default=1, help="extra refresh periods before stutter")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if bool(args.arm) == bool(args.experiment) or not (args.out or args.experiment):
        parser.error("provide an experiment or explicit --arm groups with --out")
    if not all(math.isfinite(x) and x > 0 for x in (args.refresh, args.target, args.extra)):
        parser.error("refresh, target and extra must be positive")
    if args.experiment:
        meta = json.loads((args.experiment / "experiment.json").read_text())
        args.arm = []
        for side in "AB":
            paths = [args.experiment / f"{side}-{i+1:03}" for i in range(meta["runs"])]
            for path in paths:
                result = json.loads((path / "result.json").read_text())
                if result["rc"] or result["stop"] != "exit":
                    parser.error(f"unsuccessful run: {path}")
            args.arm.append([meta[side.lower()], *paths])
    windows = {}
    for spec in args.window or ["whole"]:
        if spec == "whole":
            windows[spec] = None
        else:
            name, start, end = spec.split(":")
            windows[name] = (float(start), float(end))
    summaries, correlations = [], []
    for label, *paths in args.arm:
        if not paths:
            parser.error("each --arm needs at least one directory")
        runs = [read_run(Path(path)) for path in paths]
        for name, window in windows.items():
            summary, sensors = analyze(runs, window, args.refresh, args.target, args.extra)
            summaries.append(dict(arm=label, window=name, **summary))
            for sensor, (n, r) in sensors.items():
                correlations.append(dict(arm=label, window=name, sensor=sensor, samples=n, gpu_ms_pearson_r=r))
    out = args.out or args.experiment
    out.mkdir(parents=True, exist_ok=True)
    table(out, "summary", summaries)
    if correlations:
        table(out, "correlations", correlations)


if __name__ == "__main__":
    main()
