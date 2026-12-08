"""Tests for tools/soak_metrics.py. Run: make tooltest
(or python3 -m unittest discover -s tools/tests)."""

import csv
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import soak_metrics as sm  # noqa: E402

HEADER = "wall_time,mono_ns,sensor,seq,value,flags\n"
T0 = datetime(2026, 12, 8, 6, 0, 0, tzinfo=timezone.utc)
MONO0 = 1_000_000_000_000
TCK = sm.CLK_TCK


def reading(sensor, seq, t_s, jitter_ms=0, flags=""):
    """A CSV row sampled t_s seconds after T0, jitter_ms off schedule."""
    wall = sm.fmt_ts(T0 + timedelta(seconds=t_s, milliseconds=jitter_ms))
    mono = MONO0 + t_s * 1_000_000_000 + jitter_ms * 1_000_000
    return f"{wall},{mono},{sensor},{seq},1.00,{flags}\n"


def stat_line(pid, comm, ppid, ticks, start):
    fields = ["S", str(ppid)] + ["0"] * 9 + [str(ticks), "0"] + ["0"] * 6 + [str(start)] + ["0"] * 5
    return f"{pid} ({comm}) " + " ".join(fields) + "\n"


class Synthetic(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.csv_dir = self.dir / "readings"
        self.csv_dir.mkdir()
        self.proc = self.dir / "proc"
        self.out = self.dir / "soak" / "metrics.csv"

        # Light, P = 1000 ms. seq 0 is the reading before the window.
        light = [
            reading("light", 0, 0),
            reading("light", 1, 1, 5),           # jitter 5
            reading("light", 2, 2, -3),          # jitter 8 (992 ms after seq 1)
            reading("light", 4, 4),              # seq 3 lost: dropped 1, jitter 3
            reading("light", 5, 6, 20),          # overrun, tick skipped: dropped 1, jitter 20
            reading("light", 0, 20, flags="ERROR"),  # restart: no jitter, no drops
            reading("light", 1, 21, 1),          # jitter 1
            reading("light", 20, 40),            # in the second window only
        ]
        soil = [reading("soil", i, 10 * i) for i in range(5)]  # 0..40 s, on time
        rows = [r for pair in zip(light, soil) for r in pair] + light[len(soil):]
        (self.csv_dir / "2026-12-08.csv").write_text(HEADER + "".join(rows))
        # The previous day's file holds nothing in the window.
        (self.csv_dir / "2026-12-07.csv").write_text(
            HEADER + "2026-12-07T23:59:59.000Z,1,light,99,1.00,\n")
        # Too old to be read at all; it would break the parse if it were.
        (self.csv_dir / "2026-12-06.csv").write_text("not,a,reading\nfile\n")

        self.write_proc(uptime=1000.0, light_pid=102, light_ticks=20 * TCK)

    def tearDown(self):
        self.tmp.cleanup()

    def write_proc(self, uptime, light_pid, light_ticks):
        if self.proc.exists():
            for d in sorted(self.proc.rglob("*"), reverse=True):
                d.unlink() if d.is_file() else d.rmdir()
        procs = [
            (100, "supervisor", 1, 1 * TCK, 100 * TCK),
            (101, "hub", 100, 5 * TCK, 500 * TCK),
            (light_pid, "light_proc", 100, light_ticks, 600 * TCK if light_pid == 102 else 900 * TCK),
            (103, "soil_proc", 100, 0, 600 * TCK),
            (200, "hub", 1, 999 * TCK, 10 * TCK),  # an unrelated "hub": ignored
            (300, "bash", 1, 50 * TCK, 10 * TCK),
        ]
        for pid, comm, ppid, ticks, start in procs:
            d = self.proc / str(pid)
            d.mkdir(parents=True)
            (d / "comm").write_text(comm + "\n")
            (d / "stat").write_text(stat_line(pid, comm, ppid, ticks, start))
        (self.proc / "self").mkdir()
        (self.proc / "uptime").write_text(f"{uptime:.2f} 4000.00\n")

    def args(self, *extra):
        return sm.parse_args(["--csv-dir", str(self.csv_dir), "--out", str(self.out),
                              "--proc", str(self.proc), "--lag", "0", "--interval", "30",
                              "--once", *extra])

    def rows(self):
        with open(self.out, newline="") as f:
            return list(csv.DictReader(f))

    def test_sensor_metrics(self):
        before = {p: p.read_bytes() for p in self.csv_dir.iterdir()}
        _, ok, _ = sm.run_cycle(self.args(), None, now=T0 + timedelta(seconds=30))
        self.assertTrue(ok)
        (row,) = self.rows()
        self.assertEqual(row["window_start"], "2026-12-08T06:00:00.000Z")
        self.assertEqual(row["window_end"], "2026-12-08T06:00:30.000Z")
        self.assertEqual(row["mode"], "once")
        self.assertEqual(row["light_samples"], "6")
        self.assertEqual(row["light_dropped"], "2")
        self.assertEqual(row["light_seq_gaps"], "1")
        self.assertEqual(row["light_restarts"], "1")
        # jitter [5, 8, 3, 20, 1]: inclusive p99 = 8 + 0.96 * 12
        self.assertEqual(row["light_jitter_mean_ms"], "7.400")
        self.assertEqual(row["light_jitter_p99_ms"], "19.520")
        self.assertEqual(row["light_jitter_max_ms"], "20.000")
        # Soil readings at 10, 20, 30 s, paired with the one at 0 s.
        self.assertEqual(row["soil_samples"], "3")
        self.assertEqual(row["soil_dropped"], "0")
        self.assertEqual(row["soil_restarts"], "0")
        self.assertEqual(row["soil_jitter_max_ms"], "0.000")
        self.assertEqual(before, {p: p.read_bytes() for p in self.csv_dir.iterdir()})

    def test_windows_chain(self):
        sm.run_cycle(self.args(), None, now=T0 + timedelta(seconds=30))
        sm.run_cycle(self.args(), None, now=T0 + timedelta(seconds=50))
        # A run before the last window_end records nothing.
        _, ok, row = sm.run_cycle(self.args(), None, now=T0 + timedelta(seconds=45))
        self.assertTrue(ok)
        self.assertIsNone(row)
        first, second = self.rows()
        self.assertEqual(second["window_start"], first["window_end"])
        self.assertEqual(second["window_end"], "2026-12-08T06:00:50.000Z")
        # Only the 40 s light reading is new; it pairs with seq 1 at 21 s.
        self.assertEqual(second["light_samples"], "1")
        self.assertEqual(second["light_seq_gaps"], "18")
        self.assertEqual(second["light_dropped"], "18")
        self.assertEqual(second["soil_samples"], "1")
        self.assertEqual(int(first["light_samples"]) + int(second["light_samples"]), 7)
        self.assertEqual(self.out.read_text().count("run_time,"), 1)

    def test_cpu(self):
        cpu, ok, _ = sm.run_cycle(self.args(), None, now=T0 + timedelta(seconds=30))
        self.assertTrue(ok)
        (row,) = self.rows()
        self.assertEqual(row["hub_pid"], "101")  # the supervisor's child, not pid 200
        self.assertEqual(row["hub_cpu_basis"], "lifetime")
        self.assertEqual(row["hub_cpu_pct"], "1.000")           # 5 s over 500 s
        self.assertEqual(row["supervisor_cpu_pct"], "0.111")    # 1 s over 900 s
        self.assertEqual(row["light_proc_cpu_pct"], "5.000")    # 20 s over 400 s

        # 100 s later: light_proc used 2 s more; soil_proc restarted as pid 104.
        self.write_proc(uptime=1100.0, light_pid=102, light_ticks=22 * TCK)
        os.rename(self.proc / "103", self.proc / "104")
        args = self.args()
        args.mode = "loop"
        sm.run_cycle(args, cpu, now=T0 + timedelta(seconds=50))
        second = self.rows()[1]
        self.assertEqual(second["light_proc_cpu_basis"], "interval")
        self.assertEqual(second["light_proc_cpu_pct"], "2.000")
        self.assertEqual(second["hub_cpu_basis"], "interval")
        self.assertEqual(second["hub_cpu_pct"], "0.000")
        self.assertEqual(second["soil_proc_pid"], "104")
        self.assertEqual(second["soil_proc_cpu_basis"], "lifetime")

    def test_missing_inputs(self):
        (self.proc / "101" / "comm").write_text("other\n")
        (self.proc / "200" / "comm").write_text("other\n")
        args = sm.parse_args(["--csv-dir", str(self.dir / "nope"), "--out", str(self.out),
                              "--proc", str(self.proc), "--lag", "0", "--once"])
        _, ok, _ = sm.run_cycle(args, None, now=T0)
        self.assertFalse(ok)
        (row,) = self.rows()  # still recorded
        self.assertEqual(row["hub_pid"], "")
        self.assertEqual(row["light_samples"], "0")
        self.assertEqual(row["light_jitter_max_ms"], "")
        self.assertEqual(row["supervisor_pid"], "100")

    def test_usage(self):
        bad = [["--out", str(self.csv_dir / "m.csv"), "--csv-dir", str(self.csv_dir)],
               ["--period", "water=5"], ["--period", "light=0"], ["--interval", "0"]]
        for argv in bad:
            with self.subTest(argv=argv), open(os.devnull, "w") as null:
                stderr, sys.stderr = sys.stderr, null
                try:
                    with self.assertRaises(SystemExit) as e:
                        sm.parse_args(argv)
                finally:
                    sys.stderr = stderr
                self.assertEqual(e.exception.code, 2)
        args = sm.parse_args(["--period", "soil=500"])
        self.assertEqual(args.period, {"light": 1000, "soil": 500})
        self.assertEqual(args.mode, "loop")
        self.assertEqual(Path(args.out), ROOT / "soak/metrics.csv")
        self.assertEqual(args.proc, "/proc")


SUPERVISOR = ROOT / "build/bin/supervisor"


@unittest.skipUnless(SUPERVISOR.exists(), "build/bin/supervisor not built (run make)")
class FakeBackend(unittest.TestCase):
    """The whole system on the fake backend, measured from outside."""

    def test_fake_soak(self):
        if "supervisor" in sm.cpu_snapshot()["procs"]:
            self.skipTest("a supervisor is already running")
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "docs/evidence/readings").mkdir(parents=True)  # the hub's default
            start = datetime.now(timezone.utc)
            with open(tmp / "plant.log", "w") as log:
                sup = subprocess.Popen([str(SUPERVISOR), "--backend=fake"], cwd=tmp,
                                       stdout=subprocess.DEVNULL, stderr=log)
            try:
                time.sleep(6)
                snap1 = sm.cpu_snapshot()
                time.sleep(6)
                snap2 = sm.cpu_snapshot()
            finally:
                sup.send_signal(signal.SIGTERM)
                self.assertEqual(sup.wait(timeout=20), 0)
            end = datetime.now(timezone.utc)

            self.assertEqual(snap2["procs"]["supervisor"]["pid"], sup.pid)
            for name in sm.PROCS:
                pid, pct, basis = sm.cpu_pct(snap1, snap2, name)
                with self.subTest(proc=name):
                    if name != "supervisor":
                        self.assertEqual(snap2["procs"][name]["ppid"], sup.pid)
                    self.assertEqual(basis, "interval")
                    self.assertGreaterEqual(float(pct), 0.0)
                    self.assertLess(float(pct), 5.0)

            out = tmp / "soak/metrics.csv"
            args = sm.parse_args(["--csv-dir", str(tmp / "docs/evidence/readings"),
                                  "--out", str(out), "--lag", "0", "--once",
                                  "--interval", str((end - start).total_seconds() + 1)])
            sm.run_cycle(args, None, now=end + timedelta(seconds=1))
            with open(out, newline="") as f:
                (row,) = list(csv.DictReader(f))
            self.assertTrue(10 <= int(row["light_samples"]) <= 14, row["light_samples"])
            self.assertGreaterEqual(int(row["soil_samples"]), 1)
            for s in sm.SENSORS:
                with self.subTest(sensor=s):
                    self.assertEqual(row[f"{s}_dropped"], "0")
                    self.assertEqual(row[f"{s}_seq_gaps"], "0")
                    self.assertEqual(row[f"{s}_restarts"], "0")
            self.assertLess(float(row["light_jitter_max_ms"]), 50.0)


if __name__ == "__main__":
    unittest.main()
