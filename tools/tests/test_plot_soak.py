"""Tests for tools/plot_soak.py. Run: make tooltest
(or python3 -m unittest discover -s tools/tests). Skipped without matplotlib."""

import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

HAVE_MPL = importlib.util.find_spec("matplotlib") is not None
if HAVE_MPL:
    import plot_soak as ps
    import soak_metrics as sm

S = 1_000_000_000  # ns per second

HB = ("{ts} INFO supervisor[10] HEARTBEAT uptime_s=3600 "
      "hub.alive=1 hub.pid=11 hub.rss_kb={hub} hub.restarts=0 "
      "light_proc.alive=1 light_proc.pid=12 light_proc.rss_kb=1504 light_proc.restarts=0 "
      "soil_proc.alive=0 soil_proc.pid=0 soil_proc.rss_kb=-1 soil_proc.restarts=1 "
      "readings=1 seq_gaps=0 seq_missed=0\n")


@unittest.skipUnless(HAVE_MPL, "matplotlib not installed")
class PairJitter(unittest.TestCase):
    def test_on_time_late_drop_restart(self):
        rows = [(1, 1 * S), (2, 2 * S + 3_000_000),  # 3 ms late
                (4, 4 * S),                           # one dropped tick, 3 ms early
                (0, 1 * S)]                           # restart: skipped
        got = ps.pair_jitter((0, 0), rows, 1000)
        self.assertEqual(len(got), 3)
        for want, x in zip([0.0, 3.0, 3.0], got):
            self.assertAlmostEqual(x, want)

    def test_matches_soak_metrics(self):
        rows = [(i, i * S + (i % 3) * 250_000) for i in range(1, 50)]
        got = ps.pair_jitter((0, 0), rows, 1000)
        m = sm.sensor_metrics(rows, (0, 0), 1000)
        self.assertEqual(f"{max(got):.3f}", m["jitter_max_ms"])


@unittest.skipUnless(HAVE_MPL, "matplotlib not installed")
class Rss(unittest.TestCase):
    def test_in_span_and_dead_child(self):
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "plant.log"
            log.write_text(HB.format(ts="2026-12-08T09:00:00.000Z", hub=1)
                           + "2026-12-08T10:30:00.000Z INFO hub[11] OTHER x=1\n"
                           + HB.format(ts="2026-12-08T11:00:00.000Z", hub=1552))
            got = ps.load_rss(log, sm.parse_ts("2026-12-08T10:00:00.000Z"),
                              sm.parse_ts("2026-12-08T12:00:00.000Z"))
        self.assertEqual(len(got), 1)
        self.assertEqual(got[0][1], {"hub": 1552, "light_proc": 1504})


@unittest.skipUnless(HAVE_MPL, "matplotlib not installed")
class Smoke(unittest.TestCase):
    def test_writes_all_graphs(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "readings").mkdir()
            lines = ["wall_time,mono_ns,sensor,seq,value,flags"]
            for i in range(1200):
                lines.append(f"2026-12-08T10:{i // 60:02d}:{i % 60:02d}.000Z,"
                             f"{i * S + (i % 7) * 10_000},light,{i},1.00,")
                if i % 10 == 0:
                    lines.append(f"2026-12-08T10:{i // 60:02d}:{i % 60:02d}.000Z,"
                                 f"{i * S + 5_000},soil,{i // 10},50.00,")
            (d / "readings/2026-12-08.csv").write_text("\n".join(lines) + "\n")
            header = ",".join(sm.HEADER)
            row = lambda a, b: ",".join(  # noqa: E731
                ["x", "loop", a, b] + ["1", "0", "0", "0", "0.1", "0.2", "0.3"] * 2
                + ["1", "0.02", "interval"] * 4)
            (d / "metrics.csv").write_text(
                header + "\n" + row("2026-12-08T10:00:00.000Z", "2026-12-08T10:10:00.000Z")
                + "\n" + row("2026-12-08T10:10:00.000Z", "2026-12-08T10:19:59.000Z") + "\n")
            (d / "plant.log").write_text(HB.format(ts="2026-12-08T10:05:00.000Z", hub=1552))
            out = d / "graphs"
            with contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()):
                rc = ps.main([f"--metrics={d / 'metrics.csv'}", f"--log={d / 'plant.log'}",
                              f"--csv-dir={d / 'readings'}", f"--out-dir={out}"])
            self.assertEqual(rc, 0)
            self.assertEqual(sorted(p.name for p in out.iterdir()),
                             ["cpu_per_process.png", "jitter_over_time.png",
                              "latency_cdf.png", "latency_distribution.png",
                              "rss_per_process.png"])

    def test_missing_input(self):
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(ps.main(["--metrics=/nonexistent.csv"]), 1)


if __name__ == "__main__":
    unittest.main()
