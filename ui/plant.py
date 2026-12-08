#!/usr/bin/env python3
"""Pi Plant Monitor terminal interface: show what the daemons recorded.

Usage: plant.py [--csv-dir=DIR | --csv=FILE] [--log=FILE] [--now=ISO] status

  status   latest reading per sensor (value, age, flags), each sensor's
           online state, its hardware and process state, current diagnoses,
           and how long the system and the hub have been up. For an offline
           sensor, the diagnoses that depend on it are listed.

Meant to be run on the Pi while the system runs on real hardware
(supervisor's default --backend=real). Read-only, and only displays: every
decision (staleness, statistics, diagnoses) is made by the C daemons and
taken from what they wrote.

  readings   the hub's daily CSVs, DIR/YYYY-MM-DD.csv (default
             <repo>/docs/evidence/readings, the hub's default when the system
             is started from the repo root), or one --csv FILE; format in
             src/store/store.h
  events     the system log (default <repo>/plant.log): the daemons log to
             stderr, so start the system from the repo root with
                 ./build/bin/supervisor 2>>plant.log
             format in src/common/log.h

The defaults are found from this script's location, so the command works
from any directory; relative --csv-dir/--csv/--log paths are taken from the
current directory.

Readings reach the CSV in batches (STORE_FLUSH_ROWS / STORE_FLUSH_MS in
store.h), so a reading's age includes up to the flush delay. A reading
flagged ERROR has no meaningful value; the last good one is shown with it.

Sensor state is the last SENSOR_STALE / SENSOR_RECOVERED line since the hub
last started (the hub tracks sensors from its own start); "unknown" if there
is none. Hardware is the sensor process's last START, SENSOR_FAULT,
SENSOR_OK or failed init (SENSOR_ERROR op=init). Process is the
supervisor's last CHILD_STARTED / CHILD_EXITED / CHILD_RESTART for it.
Diagnoses are the last DIAG_ON / DIAG_OFF / DIAG_UNKNOWN line per diagnosis
since the hub last started; the analysis runs inside the hub and starts
every diagnosis OFF (src/analysis/analysis.h).

Exit codes: 0 ok, 1 missing or unreadable input, 2 usage error.
"""

import argparse
import csv
import sys
from datetime import datetime, timezone
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SENSORS = ("light", "soil")
UNITS = {"light": "lux", "soil": "%"}  # src/common/msg.h
PROCS = {"light": "light_proc", "soil": "soil_proc"}  # supervisor.c child table
DIAGS = ("too_dry", "over_watered")
# Sensors each diagnosis needs; mirrors the "Diagnoses" comment in
# src/analysis/analysis.h. Display only: which diagnoses to list under an
# offline sensor.
DIAG_NEEDS = {"too_dry": ("soil",), "over_watered": ("soil", "light")}

CSV_DIR_DEFAULT = REPO / "docs/evidence/readings"  # hub.c HUB_CSV_DIR_DEFAULT
LOG_DEFAULT = REPO / "plant.log"
TS_FORMAT = "%Y-%m-%dT%H:%M:%S.%fZ"


class InputError(Exception):
    """A file the command needs is missing or unreadable."""


def parse_ts(text):
    """Parse a daemon timestamp (UTC, ISO 8601, ms) or a --now value."""
    text = text.strip()
    for fmt in (TS_FORMAT, "%Y-%m-%dT%H:%M:%SZ", "%Y-%m-%dT%H:%M:%S"):
        try:
            return datetime.strptime(text, fmt).replace(tzinfo=timezone.utc)
        except ValueError:
            pass
    raise ValueError(f"bad timestamp {text!r}")


def parse_log_line(line):
    """Split '<ts> <LEVEL> <name>[<pid>] <EVENT> k=v ...' (src/common/log.h).

    Returns a dict with ts, level, name, pid, event, kv and line, or None
    for a line that is not a log event. A word without '=' belongs to the
    value before it, as in err=No such file or directory (strerror)."""
    line = line.rstrip("\n")
    fields = line.split(" ")
    if len(fields) < 4:
        return None
    proc = fields[2]
    if not proc.endswith("]") or "[" not in proc:
        return None
    name, _, pid = proc[:-1].partition("[")
    try:
        ts = parse_ts(fields[0])
    except ValueError:
        return None
    kv = {}
    key = None
    for word in fields[4:]:
        k, sep, val = word.partition("=")
        if sep and k:
            key = k
            kv[key] = val
        elif key is not None:
            kv[key] += " " + word
    return {"ts": ts, "level": fields[1], "name": name, "pid": pid,
            "event": fields[3], "kv": kv, "line": line}


def csv_files(csv_dir=None, csv_file=None):
    """The CSVs to search, newest first."""
    if csv_file is not None:
        path = Path(csv_file)
        if not path.is_file():
            raise InputError(f"{path}: no such file")
        return [path]
    path = Path(csv_dir)
    if not path.is_dir():
        raise InputError(f"{path}: no such directory (is the system running from the "
                         f"repo root? use --csv-dir)")
    # Daily names (YYYY-MM-DD.csv) sort by date.
    return sorted(path.glob("????-??-??.csv"), reverse=True)


def is_error(row):
    return "ERROR" in (row.get("flags") or "").split("|")


def latest_readings(paths):
    """({sensor: last row}, {sensor: last row not flagged ERROR}), searching
    files newest first."""
    found, good = {}, {}
    for path in paths:
        last, last_good = {}, {}
        try:
            with open(path, newline="") as f:
                for row in csv.DictReader(f):
                    sensor = row.get("sensor")
                    if sensor in SENSORS:
                        last[sensor] = row
                        if not is_error(row):
                            last_good[sensor] = row
        except OSError as e:
            raise InputError(f"{path}: {e.strerror}") from e
        for sensor, row in last.items():
            found.setdefault(sensor, row)
        for sensor, row in last_good.items():
            good.setdefault(sensor, row)
        if all(s in found and s in good for s in SENSORS):
            break
    return found, good


def scan_log(path):
    """Collect, from one pass over the log, the latest of each record the
    status needs. Sensor states and diagnoses are reset at each hub START,
    process states at each supervisor START."""
    st = {"sup_start": None, "sup_stop": None, "hub_start": None,
          "sensor": {}, "diag": {}, "hw": {}, "proc": {}}
    try:
        f = open(path, errors="replace")
    except OSError as e:
        raise InputError(f"{path}: {e.strerror} (start the system with "
                         f"2>>plant.log, or use --log)") from e
    procs = set(PROCS.values())
    with f:
        for line in f:
            ev = parse_log_line(line)
            if ev is None:
                continue
            name, event, kv = ev["name"], ev["event"], ev["kv"]
            if name == "supervisor":
                if event == "START":
                    st["sup_start"], st["sup_stop"] = ev, None
                    st["proc"] = {}
                elif event in ("SYSTEM_STOPPED", "STOP") and st["sup_stop"] is None:
                    st["sup_stop"] = ev
                elif event in ("CHILD_STARTED", "CHILD_EXITED", "CHILD_RESTART") \
                        and kv.get("name") in procs:
                    st["proc"][kv["name"]] = ev
            elif name == "hub":
                if event == "START":
                    st["hub_start"] = ev
                    st["sensor"] = {}
                    st["diag"] = {}
                elif event in ("SENSOR_STALE", "SENSOR_RECOVERED") and "sensor" in kv:
                    st["sensor"][kv["sensor"]] = ev
                elif event in ("DIAG_ON", "DIAG_OFF", "DIAG_UNKNOWN") and "diag" in kv:
                    st["diag"][kv["diag"]] = ev
            elif name in procs:
                if event in ("START", "SENSOR_FAULT", "SENSOR_OK") or \
                        (event == "SENSOR_ERROR" and kv.get("op") == "init"):
                    st["hw"][name] = ev
    return st


def fmt_duration(seconds):
    seconds = int(max(seconds, 0))
    d, rem = divmod(seconds, 86400)
    h, rem = divmod(rem, 3600)
    m, s = divmod(rem, 60)
    if d:
        return f"{d}d {h}h {m:02d}m"
    if h:
        return f"{h}h {m:02d}m {s:02d}s"
    if m:
        return f"{m}m {s:02d}s"
    return f"{s}s"


def fmt_ts(ts):
    return ts.strftime("%Y-%m-%dT%H:%M:%SZ")


def row_age(row, now):
    try:
        return fmt_duration((now - parse_ts(row["wall_time"])).total_seconds())
    except ValueError:
        return "?"


def sensor_state(ev):
    """(state, detail) from a sensor's last STALE/RECOVERED line or None."""
    if ev is None:
        return "unknown", "no SENSOR_STALE/SENSOR_RECOVERED since hub start"
    if ev["event"] == "SENSOR_STALE":
        reason = ev["kv"].get("reason", "?")
        return "OFFLINE", f"SENSOR_STALE reason={reason} {fmt_ts(ev['ts'])}"
    return "online", f"SENSOR_RECOVERED {fmt_ts(ev['ts'])}"


def hw_state(ev):
    """Text for the sensor process's last hardware-related line or None."""
    if ev is None:
        return "unknown (no sensor process lines)"
    kv, when = ev["kv"], fmt_ts(ev["ts"])
    if ev["event"] == "SENSOR_ERROR":
        return f"INIT FAILED err={kv.get('err', '?')} ({when})"
    if ev["event"] == "SENSOR_FAULT":
        return f"FAULT err={kv.get('err', '?')} since {when}"
    if ev["event"] == "SENSOR_OK":
        return f"ok (SENSOR_OK after {kv.get('failed', '?')} failed reads, {when})"
    return f"ok (START backend={kv.get('backend', '?')} {when})"


def proc_state(ev):
    """Text for the supervisor's last CHILD_* line for a sensor process."""
    if ev is None:
        return "unknown (no CHILD_* lines since supervisor start)"
    kv, when = ev["kv"], fmt_ts(ev["ts"])
    if ev["event"] == "CHILD_STARTED":
        return f"running pid {kv.get('pid', '?')} (since {when})"
    if ev["event"] == "CHILD_EXITED":
        how = f"sig={kv['sig']}" if "sig" in kv else f"code={kv.get('code', '?')}"
        return f"EXITED {how} ({when})"
    return (f"RESTARTING attempt {kv.get('attempt', '?')} "
            f"delay {kv.get('delay_ms', '?')} ms ({when})")


def diag_state(ev):
    """(state, detail) from a diagnosis' last DIAG_* line or None."""
    if ev is None:
        return "OFF", "no change since hub start"
    kv, when = ev["kv"], fmt_ts(ev["ts"])
    stats = " ".join(f"{k}={v}" for k, v in kv.items() if k != "diag")
    if ev["event"] == "DIAG_ON":
        return "ON", f"DIAG_ON {when} {stats}".rstrip()
    if ev["event"] == "DIAG_OFF":
        return "OFF", f"DIAG_OFF {when} {stats}".rstrip()
    if kv.get("recovered") == "1":
        return "OFF", f"DIAG_UNKNOWN recovered=1 {when}"
    reason = kv.get("reason", "?")
    offline = reason[:-len("_offline")] if reason.endswith("_offline") else reason
    return f"UNKNOWN ({offline} offline)", f"DIAG_UNKNOWN {when}"


def render_status(readings, st, now):
    latest, good = readings
    out = [f"Pi Plant Monitor - status at {fmt_ts(now)}", ""]

    sup, stop, hub = st["sup_start"], st["sup_stop"], st["hub_start"]
    if sup is None:
        out.append("System   no supervisor START in the log")
    else:
        backend = sup["kv"].get("backend", "?")
        if stop is not None:
            out.append(f"System   stopped at {fmt_ts(stop['ts'])} "
                       f"(ran {fmt_duration((stop['ts'] - sup['ts']).total_seconds())}, "
                       f"backend={backend})")
        else:
            out.append(f"System   up {fmt_duration((now - sup['ts']).total_seconds())} "
                       f"(supervisor START {fmt_ts(sup['ts'])}, backend={backend})")
    if hub is None:
        out.append("         no hub START in the log")
    else:
        out.append(f"         hub up {fmt_duration((now - hub['ts']).total_seconds())} "
                   f"(hub START {fmt_ts(hub['ts'])})")
    synthetic = [s for s in SENSORS
                 if "SYNTHETIC" in (latest.get(s, {}).get("flags") or "").split("|")]
    if (sup is not None and sup["kv"].get("backend", "real") != "real") or synthetic:
        out.append("WARNING  not real hardware: fake backend / SYNTHETIC readings"
                   + (f" ({', '.join(synthetic)})" if synthetic else ""))

    out += ["", "Sensors  (the CSV is written in batches: age includes the flush delay)"]
    states = {}
    for sensor in SENSORS:
        state, detail = sensor_state(st["sensor"].get(sensor))
        states[sensor] = state
        row = latest.get(sensor)
        if row is None:
            reading = "no reading in the CSV"
        else:
            value = "read failed" if is_error(row) else f"{row['value']} {UNITS[sensor]}"
            reading = (f"{value:<12} age {row_age(row, now):<10} seq {row['seq']:<8} "
                       f"flags {row['flags'] or '-'}")
        out.append(f"  {sensor}")
        out.append(f"    reading   {reading}")
        if row is not None and is_error(row):
            g = good.get(sensor)
            out.append("    last good " + (
                f"{g['value']} {UNITS[sensor]}, age {row_age(g, now)}, seq {g['seq']}"
                if g is not None else "none in the CSV"))
        out.append(f"    state     {state} ({detail})")
        out.append(f"    hardware  {hw_state(st['hw'].get(PROCS[sensor]))}")
        out.append(f"    process   {proc_state(st['proc'].get(PROCS[sensor]))}")

    out += ["", "Diagnoses"]
    for diag in DIAGS:
        state, detail = diag_state(st["diag"].get(diag))
        out.append(f"  {diag:<13} {state:<24} ({detail})")

    offline = [s for s in SENSORS if states[s] == "OFFLINE"]
    if offline:
        out.append("")
        for sensor in offline:
            deps = [d for d in DIAGS if sensor in DIAG_NEEDS[d]]
            out.append(f"Offline: {sensor} -> affects {', '.join(deps) or 'none'}")
    return "\n".join(out) + "\n"


def cmd_status(args, now):
    readings = latest_readings(csv_files(args.csv_dir, args.csv))
    st = scan_log(args.log)
    sys.stdout.write(render_status(readings, st, now))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--csv-dir", default=CSV_DIR_DEFAULT,
                     help=f"daily CSV directory (default {CSV_DIR_DEFAULT})")
    src.add_argument("--csv", help="one CSV file instead of the daily files")
    ap.add_argument("--log", default=LOG_DEFAULT,
                    help=f"system log, the supervisor's stderr (default {LOG_DEFAULT})")
    ap.add_argument("--now", help="current time, UTC ISO 8601 (default: the clock)")
    sub = ap.add_subparsers(dest="command", required=True)
    sub.add_parser("status", help="latest readings, sensor states, diagnoses, uptime")
    args = ap.parse_args(argv)

    if args.now is None:
        now = datetime.now(timezone.utc)
    else:
        try:
            now = parse_ts(args.now)
        except ValueError as e:
            ap.error(str(e))

    try:
        if args.command == "status":
            return cmd_status(args, now)
    except InputError as e:
        print(f"plant.py: {e}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    sys.exit(main())
