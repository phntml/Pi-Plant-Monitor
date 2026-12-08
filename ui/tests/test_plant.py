"""Tests for ui/plant.py. Run: make uitest (or python3 -m unittest discover -s ui/tests)."""

import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "ui"))

import plant  # noqa: E402

HEADER = "wall_time,mono_ns,sensor,seq,value,flags\n"
NOW = "2026-12-08T06:00:00Z"


def log(ts, name, event, msg="", level="INFO", pid=100):
    line = f"{ts} {level} {name}[{pid}] {event}"
    return line + (f" {msg}" if msg else "") + "\n"


class Fixture(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.csv_dir = self.dir / "readings"
        self.csv_dir.mkdir()
        self.log = self.dir / "plant.log"
        self.log.write_text("")

    def tearDown(self):
        self.tmp.cleanup()

    def write_csv(self, name, rows):
        (self.csv_dir / name).write_text(HEADER + "".join(r + "\n" for r in rows))

    def write_log(self, *lines):
        self.log.write_text("".join(lines))

    def status(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = plant.main(["--csv-dir", str(self.csv_dir), "--log", str(self.log),
                             "--now", NOW, "status"])
        self.assertEqual(rc, 0)
        return out.getvalue()

    def block(self, text, sensor):
        """A sensor's lines in the status, joined."""
        lines = text.splitlines()
        start = lines.index(f"  {sensor}")
        end = start + 1
        while end < len(lines) and lines[end].startswith("    "):
            end += 1
        return "\n".join(lines[start:end])

    def line(self, text, prefix):
        for ln in text.splitlines():
            if ln.strip().startswith(prefix):
                return ln
        self.fail(f"no line starting {prefix!r} in:\n{text}")


class Readings(Fixture):
    def test_last_row_per_sensor(self):
        self.write_csv("2026-12-08.csv", [
            "2026-12-08T05:59:00.000Z,1,light,7,10.00,",
            "2026-12-08T05:59:00.000Z,2,soil,3,50.00,",
            "2026-12-08T05:59:50.000Z,3,light,8,12.50,SYNTHETIC",
            "2026-12-08T05:59:30.000Z,4,soil,4,51.25,ERROR",
        ])
        out = self.status()
        light = self.block(out, "light")
        self.assertIn("12.50 lux", light)
        self.assertIn("seq 8 ", light)
        self.assertIn("flags SYNTHETIC", light)
        self.assertIn("age 10s", light)
        soil = self.block(out, "soil")
        self.assertIn("read failed", soil)
        self.assertIn("last good 50.00 %, age 1m 00s, seq 3", soil)
        self.assertIn("flags ERROR", soil)
        self.assertIn("age 30s", soil)

    def test_falls_back_to_older_daily_file(self):
        self.write_csv("2026-12-07.csv", [
            "2026-12-07T23:59:00.000Z,1,soil,9,40.00,",
            "2026-12-07T23:59:59.000Z,2,light,99,1.00,",
        ])
        self.write_csv("2026-12-08.csv", ["2026-12-08T05:59:59.000Z,3,light,100,2.00,"])
        out = self.status()
        self.assertIn("2.00 lux", self.block(out, "light"))
        soil = self.block(out, "soil")
        self.assertIn("40.00 %", soil)
        self.assertIn("flags -", soil)

    def test_empty_today_file_and_missing_sensor(self):
        self.write_csv("2026-12-07.csv", ["2026-12-07T23:00:00.000Z,1,light,1,3.00,"])
        self.write_csv("2026-12-08.csv", [])
        out = self.status()
        self.assertIn("3.00 lux", self.block(out, "light"))
        self.assertIn("no reading", self.block(out, "soil"))

    def test_error_reading_with_no_good_one(self):
        self.write_csv("2026-12-08.csv", ["2026-12-08T05:59:59.000Z,1,light,0,0.00,ERROR"])
        light = self.block(self.status(), "light")
        self.assertIn("read failed", light)
        self.assertIn("last good none in the CSV", light)
        self.assertNotIn("0.00 lux", light)

    def test_last_good_from_older_file(self):
        self.write_csv("2026-12-07.csv", ["2026-12-07T23:00:00.000Z,1,light,5,80.00,"])
        self.write_csv("2026-12-08.csv", ["2026-12-08T05:59:59.000Z,2,light,6,0.00,ERROR"])
        self.assertIn("last good 80.00 lux", self.block(self.status(), "light"))

    def test_matches_pi_evidence_csv(self):
        csv_path = ROOT / "docs/evidence/readings/2026-12-08.csv"
        rows = [r.split(",") for r in csv_path.read_text().splitlines()[1:]]
        latest, good = plant.latest_readings([csv_path])
        for sensor in plant.SENSORS:
            mine = [r for r in rows if r[2] == sensor]
            self.assertEqual(latest[sensor]["seq"], mine[-1][3])
            self.assertEqual(good[sensor]["seq"], [r for r in mine if "ERROR" not in r[5]][-1][3])

    def test_missing_csv_dir_exits_1(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = plant.main(["--csv-dir", str(self.dir / "nope"), "--log", str(self.log),
                             "status"])
        self.assertEqual(rc, 1)

    def test_matches_evidence_csv(self):
        csv_path = ROOT / "docs/evidence/readings/soak10/readings.csv"
        rows = csv_path.read_text().splitlines()[1:]
        got, _ = plant.latest_readings([csv_path])
        for sensor in plant.SENSORS:
            last = [r for r in rows if r.split(",")[2] == sensor][-1].split(",")
            row = got[sensor]
            self.assertEqual([row["wall_time"], row["mono_ns"], row["sensor"], row["seq"],
                              row["value"], row["flags"]], last)


class Diagnoses(Fixture):
    def test_no_lines_is_off(self):
        self.write_log(log("2026-12-08T05:00:00.000Z", "hub", "START"))
        out = self.status()
        self.assertIn("OFF", self.line(out, "too_dry"))
        self.assertIn("no change since hub start", self.line(out, "over_watered"))

    def test_on_off_unknown_recovered(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START"),
            log("2026-12-08T05:10:00.000Z", "hub", "DIAG_ON",
                "diag=too_dry soil_mean_30m=20.0 soil_rate_30m=-0.50"),
            log("2026-12-08T05:11:00.000Z", "hub", "DIAG_ON",
                "diag=over_watered soil_mean_3h=85.0 soil_rate_3h=0.10 light_mean_3h=300"),
            log("2026-12-08T05:20:00.000Z", "hub", "DIAG_OFF",
                "diag=over_watered soil_mean_3h=60.0 soil_rate_3h=-2.00 on_for_s=540"),
        )
        out = self.status()
        dry = self.line(out, "too_dry")
        self.assertIn(" ON ", dry)
        self.assertIn("soil_mean_30m=20.0", dry)
        self.assertIn("DIAG_OFF", self.line(out, "over_watered"))

        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START"),
            log("2026-12-08T05:10:00.000Z", "hub", "DIAG_ON",
                "diag=too_dry soil_mean_30m=20.0 soil_rate_30m=-0.50"),
            log("2026-12-08T05:30:00.000Z", "hub", "DIAG_UNKNOWN",
                "diag=too_dry reason=soil_offline", level="WARN"),
            log("2026-12-08T05:30:00.000Z", "hub", "DIAG_UNKNOWN",
                "diag=over_watered reason=light_offline", level="WARN"),
            log("2026-12-08T05:40:00.000Z", "hub", "DIAG_UNKNOWN", "diag=too_dry recovered=1"),
        )
        out = self.status()
        dry = self.line(out, "too_dry")
        self.assertIn(" OFF ", dry)
        self.assertIn("recovered=1", dry)
        self.assertIn("UNKNOWN (light offline)", self.line(out, "over_watered"))

    def test_hub_restart_resets_to_off(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START", pid=1),
            log("2026-12-08T05:10:00.000Z", "hub", "DIAG_ON",
                "diag=too_dry soil_mean_30m=20.0 soil_rate_30m=-0.50", pid=1),
            log("2026-12-08T05:50:00.000Z", "hub", "START", pid=2),
        )
        out = self.status()
        self.assertIn("no change since hub start", self.line(out, "too_dry"))
        self.assertIn("hub up 10m 00s", out)


class SensorsAndUptime(Fixture):
    def test_states(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START"),
            log("2026-12-08T05:01:00.000Z", "hub", "SENSOR_STALE",
                "sensor=soil reason=silent timeout_ms=30000 reading_age_ms=30000"
                " heartbeat_age_ms=1", level="WARN"),
            log("2026-12-08T05:02:00.000Z", "hub", "SENSOR_RECOVERED", "sensor=soil down_ms=60000"),
            log("2026-12-08T05:03:00.000Z", "hub", "SENSOR_STALE",
                "sensor=light reason=error timeout_ms=3000 reading_age_ms=3000"
                " heartbeat_age_ms=1", level="WARN"),
        )
        out = self.status()
        light = self.block(out, "light")
        self.assertIn("state     OFFLINE", light)
        self.assertIn("reason=error", light)
        self.assertIn("state     online", self.block(out, "soil"))
        self.assertIn("Offline: light -> affects over_watered", out)
        self.assertNotIn("Offline: soil", out)

    def test_soil_offline_lists_both(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START"),
            log("2026-12-08T05:03:00.000Z", "hub", "SENSOR_STALE", "sensor=soil reason=silent"),
        )
        self.assertIn("Offline: soil -> affects too_dry, over_watered", self.status())

    def test_unknown_without_lines(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "hub", "START", pid=1),
            log("2026-12-08T05:03:00.000Z", "hub", "SENSOR_STALE", "sensor=soil reason=silent",
                pid=1),
            log("2026-12-08T05:04:00.000Z", "hub", "START", pid=2),
        )
        out = self.status()
        self.assertIn("state     unknown", self.block(out, "soil"))
        self.assertIn("state     unknown", self.block(out, "light"))
        self.assertNotIn("Offline:", out)

    def test_uptime_and_stopped(self):
        self.write_log(log("2026-12-08T04:47:57.000Z", "supervisor", "START"))
        self.assertIn("System   up 1h 12m 03s", self.status())
        self.write_log(
            log("2026-12-08T04:00:00.000Z", "supervisor", "START"),
            log("2026-12-08T05:00:00.000Z", "supervisor", "SYSTEM_STOPPED", "sig=TERM code=0"),
            log("2026-12-08T05:00:00.000Z", "supervisor", "STOP"),
        )
        self.assertIn("stopped at 2026-12-08T05:00:00Z (ran 1h 00m 00s", self.status())

    def test_backend_and_synthetic_warning(self):
        self.write_csv("2026-12-08.csv", ["2026-12-08T05:59:59.000Z,1,soil,0,50.00,"])
        self.write_log(log("2026-12-08T05:00:00.000Z", "supervisor", "START",
                           "children=3 backend=real bindir=/x status_ms=3600000"))
        out = self.status()
        self.assertIn("backend=real", out)
        self.assertNotIn("WARNING", out)
        self.write_csv("2026-12-08.csv", ["2026-12-08T05:59:59.000Z,1,soil,0,50.00,SYNTHETIC"])
        self.write_log(log("2026-12-08T05:00:00.000Z", "supervisor", "START",
                           "children=3 backend=fake bindir=/x status_ms=3600000"))
        self.assertIn("WARNING  not real hardware", self.status())

    def test_hardware_states(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "supervisor", "START", "backend=real"),
            log("2026-12-08T05:00:01.000Z", "light_proc", "SENSOR_ERROR",
                "op=init backend=real err=No such file or directory", level="ERROR", pid=7),
            log("2026-12-08T05:00:01.000Z", "soil_proc", "START",
                "backend=real sensor=soil period_ms=10000 heartbeat_ms=2000", pid=8),
            log("2026-12-08T05:00:20.000Z", "soil_proc", "SENSOR_FAULT",
                "sensor=soil err=Remote I/O error seq=2", level="WARN", pid=8),
        )
        out = self.status()
        self.assertIn("INIT FAILED err=No such file or directory", self.block(out, "light"))
        self.assertIn("FAULT err=Remote I/O error since", self.block(out, "soil"))
        self.write_log(
            log("2026-12-08T05:00:20.000Z", "soil_proc", "SENSOR_FAULT",
                "sensor=soil err=Remote I/O error seq=2", level="WARN", pid=8),
            log("2026-12-08T05:01:00.000Z", "soil_proc", "SENSOR_OK",
                "sensor=soil down_ms=40000 failed=4 seq=6", pid=8),
            log("2026-12-08T05:02:00.000Z", "light_proc", "START", "backend=real sensor=light",
                pid=9),
        )
        out = self.status()
        self.assertIn("ok (SENSOR_OK after 4 failed reads", self.block(out, "soil"))
        self.assertIn("ok (START backend=real", self.block(out, "light"))

    def test_process_states(self):
        self.write_log(
            log("2026-12-08T05:00:00.000Z", "supervisor", "START", "backend=real"),
            log("2026-12-08T05:00:01.000Z", "supervisor", "CHILD_STARTED", "name=light_proc pid=7"),
            log("2026-12-08T05:00:01.000Z", "supervisor", "CHILD_STARTED", "name=soil_proc pid=8"),
            log("2026-12-08T05:00:02.000Z", "supervisor", "CHILD_EXITED",
                "name=light_proc pid=7 code=1", level="WARN"),
            log("2026-12-08T05:00:02.000Z", "supervisor", "CHILD_RESTART",
                "name=light_proc attempt=3 delay_ms=4000", level="WARN"),
        )
        out = self.status()
        self.assertIn("RESTARTING attempt 3 delay 4000 ms", self.block(out, "light"))
        self.assertIn("running pid 8", self.block(out, "soil"))

    def test_parse_multiword_value(self):
        ev = plant.parse_log_line(
            "2026-12-08T05:00:00.000Z WARN soil_proc[8] SENSOR_FAULT "
            "sensor=soil err=No such device or address seq=2")
        self.assertEqual(ev["kv"], {"sensor": "soil", "err": "No such device or address",
                                    "seq": "2"})

    def test_default_paths_from_repo(self):
        self.assertEqual(plant.CSV_DIR_DEFAULT, ROOT / "docs/evidence/readings")
        self.assertEqual(plant.LOG_DEFAULT, ROOT / "plant.log")

    def test_cli_runs_as_script(self):
        proc = subprocess.run(
            [sys.executable, str(ROOT / "ui/plant.py"), "--csv-dir", str(self.csv_dir),
             "--log", str(self.log), "--now", NOW, "status"],
            capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("Diagnoses", proc.stdout)


if __name__ == "__main__":
    unittest.main()
