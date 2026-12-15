import csv
import fcntl
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

from tools.bench.analyze import analyze, correlation, read_run
from tools.bench.run import acquire_lock, main, measure, sensors, wait_for_log


class BenchTests(unittest.TestCase):
    def test_percentiles_and_spread(self):
        times = [0]
        for ms in range(1, 101):
            times.append(times[-1] + ms / 1000)
        row, _ = analyze([(times, [], [])])
        for p in (50, 95, 99):
            self.assertAlmostEqual(row[f"p{p}_ms"], p)
        row, _ = analyze([([0, 0.1], [], []), ([0, 0.05], [], []), ([0, 0.01], [], [])])
        self.assertEqual((row["min_fps"], row["median_fps"], row["max_fps"]), (10, 20, 100))
        self.assertIsNone(row["gpu_us_per_draw"])

    def test_refresh_boundaries(self):
        # 15, 25, 30 and 31 ms. At 100 Hz the first two hit, only the last stutters.
        runs = [([0, .015, .040, .070, .101], [], [])]
        row, _ = analyze(runs, refresh=100, target=50)
        self.assertEqual((row["hit_pct"], row["stutters"]), (50, 1))
        row, _ = analyze(runs, refresh=200, target=50)
        self.assertEqual((row["hit_pct"], row["stutters"]), (0, 2))
        row, _ = analyze(runs, refresh=200, target=50, extra=2)
        self.assertEqual(row["stutters"], 1)

    def test_log_offset_window_and_gpu(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            (path / "boot.log").write_text("[  2.000 I t1 nvn-render] nvn: frame csv f: its time 0 is here\n")
            (path / "frame.csv").write_text("present,end_ms\n1,0\n2,500\n3,1000\n4,1500\n5,2000\n")
            (path / "soak.jsonl").write_text("".join(json.dumps({"frame": n, "nvn.cnt.draws": n*10})
                                                    + "\n" for n in (1, 3, 5)))
            (path / "samples.csv").write_text("seconds,drm_ns,gpu.cur_freq,zone.temp,gpu.governor\n"
                                              "2,0,100,2000,auto\n3,4000000,100,3000,auto\n"
                                              "4,12000000,200,2000,auto\n")
            run = read_run(path)
            row, pairs = analyze([run], (2, 4))
            self.assertEqual(row["gpu_ms"], 3)
            self.assertEqual(row["gpu_us_per_draw"], 300)
            self.assertEqual(pairs, {"gpu.cur_freq": (2, 1), "zone.temp": (2, -1)})
            row, _ = analyze([run], (3, 4))
            self.assertEqual((row["intervals"], row["median_fps"], row["gpu_ms"]), (2, 2, 4))
            with self.assertRaises(ValueError):
                analyze([run], (3, 5))

    def test_monotonic_alignment(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            (path / "boot.log").write_text("[  2.000 I t1 nvn] nvn: frame csv f: its time 0 is here\n")
            (path / "frame.csv").write_text("present,end_ms\n1,250\n2,750\n3,1250\n4,1750\n")
            (path / "result.json").write_text(json.dumps({"mono_start": 100, "mono_log_origin": 100.75}))
            (path / "samples.csv").write_text("seconds,monotonic_s,drm_ns\n"
                                              "2.25,102.25,0\n2.75,102.75,1000000\n3.75,103.75,7000000\n")
            run = read_run(path)
            self.assertEqual(run[0], [2, 2.5, 3, 3.5])
            self.assertEqual([t for t, _, _ in run[2]], [1.5, 2, 3])
            row, _ = analyze([run], (2, 3))
            self.assertEqual(row["gpu_ms"], 3)

    def test_sample_clock_recording(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            (out / "boot.log").touch()
            child = Mock(returncode=0)
            child.poll.side_effect = [None, None, 0, 0]
            with patch("tools.bench.run.subprocess.Popen", return_value=child), patch(
                    "tools.bench.run.time.monotonic", side_effect=[100, 100.5, 101, 101, 101.25, 101.5, 102]), patch(
                    "tools.bench.run.gpu_ns", return_value=200):
                measure(["mock"], {}, out, 5, False, Mock())
            result = json.loads((out / "result.json").read_text())
            self.assertEqual((result["mono_log_origin"], result["log_poll_span_s"]), (100.5, 1))
            with (out / "samples.csv").open() as data:
                self.assertEqual(list(csv.DictReader(data)), [
                    {"seconds": "1.25", "monotonic_s": "101.25", "drm_ns": "200"}])

    def test_log_poll_interval(self):
        child, path = Mock(), Mock()
        child.poll.return_value = None
        path.exists.side_effect = [False, True]
        with patch("tools.bench.run.time.monotonic", side_effect=[100.5, 100.6, 100.75]), patch(
                "tools.bench.run.time.sleep"):
            self.assertEqual(wait_for_log(child, path, 100, 110), (100.625, .25))

    def test_lock_wait(self):
        with patch("tools.bench.run.fcntl.flock", side_effect=[BlockingIOError(), None]) as flock, patch(
                "tools.bench.run.time.sleep") as sleep, patch("builtins.print") as output:
            acquire_lock(3)
            self.assertEqual(flock.call_count, 2)
            flock.assert_called_with(3, fcntl.LOCK_EX | fcntl.LOCK_NB)
            output.assert_called_once_with("waiting for install lock", flush=True)
            sleep.assert_called_once_with(5)

    def test_constant_and_missing(self):
        self.assertIsNone(correlation([(1, 1)]))
        self.assertIsNone(correlation([(1, 1), (1, 2)]))
        self.assertAlmostEqual(correlation([(1, 2), (2, 1), (3, 2)]), 0)

    def test_sensor_discovery(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            zone = root / "thermal/thermal_zone7"
            zone.mkdir(parents=True)
            (zone / "type").write_text("ddr-thermal\n")
            for device in ("gpu", "bus"):
                (root / "devfreq" / device).mkdir(parents=True)
            self.assertEqual(set(sensors(root)), {"thermal_zone7.ddr-thermal.temp", "bus.cur_freq",
                                                 "bus.governor", "gpu.cur_freq", "gpu.governor"})

    def test_interleaved_locked_runs(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "setup").mkdir()
            (root / "xc2_boot").touch()
            (root / "route").write_text("A@1+0.1,B@119,QUIT@225")
            seen = []

            def record(args, out, binary, overrides, lock):
                with open(lock.name, "a") as other:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)
                seen.append((out.name, overrides["MODE"]))
                self.assertEqual(args.events, "A@1+0.1,QUIT@115")

            argv = ["run", "--install", str(root), "--out", str(root / "out"), "--runs", "2",
                    "--route", str(root / "route"), "--cooldown", "0", "--a", "old", "--b", "new",
                    "--env", "MODE=default", "--b-env", "MODE=changed"]
            with patch("sys.argv", argv), patch("tools.bench.run.run", record), patch(
                    "tools.bench.run.subprocess.run") as check:
                check.return_value.returncode = 1
                main()
            self.assertEqual(seen, [("A-001", "default"), ("B-001", "changed"),
                                    ("B-002", "changed"), ("A-002", "default")])
            self.assertEqual(json.loads((root / "out/experiment.json").read_text())["order"], ["AB", "BA"])
