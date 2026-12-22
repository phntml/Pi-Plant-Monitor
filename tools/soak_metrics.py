#!/usr/bin/env python3
"""Record soak metrics: sample jitter, dropped readings and CPU usage.

Usage: soak_metrics.py [--once] [--interval=S] [--lag=S] [--csv-dir=DIR]
                       [--out=FILE] [--period=SENSOR=MS ...]
       (defaults: loop, 600 s, 30 s, docs/evidence/readings,
        soak/metrics.csv, light=1000 soil=10000)

Runs beside a soak of the real system (supervisor --backend=real, started
from the repo root) and appends one row per cycle to --out. By default it
loops, one cycle every --interval seconds; --once records one snapshot and
exits. SIGINT/SIGTERM stop the loop after the current cycle.

Each cycle covers the readings with wall_time in (window_start, window_end]:
window_end is now - --lag (longer than the store's 15 s flush, so every row
is on disk), and window_start is the previous row's window_end in --out, or
window_end - --interval when there is none. Windows chain across runs, so
every sample is counted exactly once.

Per sensor, over consecutive readings a, b (in file order, which is sample
order) with P the sensor's period, Δ = b.mono_ns - a.mono_ns:
  samples       readings in the window
  dropped       Σ max(0, round(Δ/P) - 1): every scheduled tick with no
                reading (seq gaps, skipped overrun ticks, restart downtime)
  seq_gaps      seq numbers missing while seq still increases
  restarts      pairs where seq or mono_ns goes back (process restart, reboot)
  jitter_*_ms   |Δ - round(Δ/P)·P| over pairs that are not restarts:
                mean, p99 and max (deviation from the drift-free schedule)
The reading just before the window pairs with the window's first reading.

Per process (hub, light_proc, soil_proc, supervisor), from /proc/<pid>/stat:
  cpu_pct       utime+stime as % of one CPU: since the previous cycle when
                the process is the same (basis "interval"), otherwise over
                its whole life (basis "lifetime": first cycle, --once, restart)

Read-only toward the soak: runs at nice 19, only reads the reading CSVs and
/proc, never signals or connects to a daemon, and writes only --out (which
may not be inside --csv-dir). Exits 0, or 1 if an input was missing (the
CSV directory or a process; the row is still written), 2 on a usage error.
"""

import argparse
import csv
import os
import signal
import statistics
import sys
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "ui"))

from plant import CSV_DIR_DEFAULT, SENSORS, TS_FORMAT  # noqa: E402

OUT_DEFAULT = REPO / "docs/evidence/soak/metrics.csv"
PERIODS_MS = {"light": 1000, "soil": 10000}  # src/common/msg.h PERIOD_MS_*
PROCS = ("hub", "light_proc", "soil_proc", "supervisor")
SENSOR_COLS = ("samples", "dropped", "seq_gaps", "restarts",
               "jitter_mean_ms", "jitter_p99_ms", "jitter_max_ms")
PROC_COLS = ("pid", "cpu_pct", "cpu_basis")
HEADER = (["run_time", "mode", "window_start", "window_end"]
          + [f"{s}_{c}" for s in SENSORS for c in SENSOR_COLS]
          + [f"{p}_{c}" for p in PROCS for c in PROC_COLS])
CLK_TCK = os.sysconf("SC_CLK_TCK")


def fmt_ts(dt):
    """Format as the CSVs' wall_time (UTC, ms). Fixed width, so these
    strings compare in time order."""
    return dt.strftime(TS_FORMAT)[:-4] + "Z"


def parse_ts(text):
    return datetime.strptime(text, TS_FORMAT).replace(tzinfo=timezone.utc)


# --- readings -----------------------------------------------------------------

def read_rows(csv_dir, start, end):
    """Read the daily CSVs that can hold readings up to end.

    Returns {sensor: (prev, rows)}: rows are the sensor's readings with
    start < wall_time <= end in file order, prev the last one at or before
    start (None if none was found in the files read), each as (seq, mono_ns).
    Raises OSError if csv_dir is missing. start/end are datetimes."""
    lo, hi = fmt_ts(start), fmt_ts(end)
    first_day = (start - timedelta(days=1)).date().isoformat()
    last_day = end.date().isoformat()
    paths = sorted(p for p in Path(csv_dir).iterdir()
                   if len(p.name) == 14 and p.name.endswith(".csv")
                   and first_day <= p.name[:10] <= last_day)
    out = {s: [None, []] for s in SENSORS}
    for path in paths:
        with open(path, newline="") as f:
            for row in csv.DictReader(f):
                entry = out.get(row.get("sensor"))
                ts = row.get("wall_time") or ""
                if entry is None or ts > hi:
                    continue
                try:
                    reading = (int(row["seq"]), int(row["mono_ns"]))
                except (TypeError, ValueError):
                    continue  # a torn last line; it is read whole next cycle
                if ts > lo:
                    entry[1].append(reading)
                else:
                    entry[0] = reading
    return {s: (prev, rows) for s, (prev, rows) in out.items()}


def sensor_metrics(rows, prev, period_ms):
    """Metrics for one sensor's readings (see the module docstring)."""
    period = period_ms * 1_000_000
    m = {"samples": len(rows), "dropped": 0, "seq_gaps": 0, "restarts": 0}
    jitter = []
    seq = [prev] + rows if prev is not None else rows
    for (a_seq, a_mono), (b_seq, b_mono) in zip(seq, seq[1:]):
        delta = b_mono - a_mono
        if b_seq < a_seq or delta <= 0:
            m["restarts"] += 1
            continue
        ticks = round(delta / period)
        m["dropped"] += max(0, ticks - 1)
        m["seq_gaps"] += max(0, b_seq - a_seq - 1)
        jitter.append(abs(delta - ticks * period) / 1e6)
    if jitter:
        p99 = statistics.quantiles(jitter, n=100, method="inclusive")[98] \
            if len(jitter) > 1 else jitter[0]
        m.update(jitter_mean_ms=f"{statistics.fmean(jitter):.3f}",
                 jitter_p99_ms=f"{p99:.3f}", jitter_max_ms=f"{max(jitter):.3f}")
    else:
        m.update(jitter_mean_ms="", jitter_p99_ms="", jitter_max_ms="")
    return m


# --- CPU ----------------------------------------------------------------------

def read_stat(proc_root, pid):
    """(ppid, utime+stime ticks, starttime ticks) of one process."""
    text = (Path(proc_root) / str(pid) / "stat").read_text()
    fields = text[text.rindex(")") + 2:].split()  # comm may hold spaces
    return int(fields[1]), int(fields[11]) + int(fields[12]), int(fields[19])


def cpu_snapshot(proc_root="/proc"):
    """{"uptime": s, "procs": {name: {pid, ticks, start}}} for PROCS that are
    running. If a name matches more than one process, the oldest supervisor
    and, for the others, a child of it are preferred."""
    root = Path(proc_root)
    found = {}
    for entry in root.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            name = (entry / "comm").read_text().strip()
            if name not in PROCS:
                continue
            ppid, ticks, start = read_stat(root, entry.name)
        except (OSError, ValueError, IndexError):
            continue  # exited while being read
        found.setdefault(name, []).append(
            {"pid": int(entry.name), "ppid": ppid, "ticks": ticks, "start": start})
    procs = {}
    if "supervisor" in found:
        procs["supervisor"] = min(found["supervisor"], key=lambda p: p["start"])
    sup = procs.get("supervisor", {}).get("pid")
    for name, cands in found.items():
        if name != "supervisor":
            procs[name] = max(cands, key=lambda p: (p["ppid"] == sup, -p["start"]))
    uptime = float((root / "uptime").read_text().split()[0])
    return {"uptime": uptime, "procs": procs}


def cpu_pct(prev, cur, name):
    """(pid, pct, basis) for one process, or ("", "", "") if not running."""
    p = cur["procs"].get(name)
    if p is None:
        return "", "", ""
    q = (prev or {"procs": {}})["procs"].get(name)
    if q is not None and q["pid"] == p["pid"] and q["start"] == p["start"] \
            and cur["uptime"] > prev["uptime"]:
        secs, ticks, basis = cur["uptime"] - prev["uptime"], p["ticks"] - q["ticks"], "interval"
    else:
        secs, ticks, basis = cur["uptime"] - p["start"] / CLK_TCK, p["ticks"], "lifetime"
    pct = 100.0 * ticks / CLK_TCK / secs if secs > 0 else 0.0
    return p["pid"], f"{pct:.3f}", basis


# --- cycle --------------------------------------------------------------------

def window_start(out, end, interval):
    """The previous row's window_end in out, else end - interval."""
    last = None
    try:
        with open(out, newline="") as f:
            for row in csv.DictReader(f):
                last = row.get("window_end") or last
    except FileNotFoundError:
        pass
    return parse_ts(last) if last else end - timedelta(seconds=interval)


def append_row(out, row):
    out = Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "a", newline="") as f:
        w = csv.writer(f)
        if f.tell() == 0:
            w.writerow(HEADER)
        w.writerow(row)
        f.flush()
        os.fsync(f.fileno())


def run_cycle(args, prev_cpu, now=None):
    """Record one row. Returns (cpu snapshot for the next cycle, ok, row),
    or (prev_cpu, True, None) if the window is still empty."""
    now = now or datetime.now(timezone.utc)
    end = parse_ts(fmt_ts(now - timedelta(seconds=args.lag)))  # ms, as written
    start = window_start(args.out, end, args.interval)
    if start >= end:
        print(f"soak_metrics: window empty (last window_end {fmt_ts(start)}); "
              f"nothing recorded", file=sys.stderr)
        return prev_cpu, True, None

    ok = True
    try:
        readings = read_rows(args.csv_dir, start, end)
    except OSError as e:
        print(f"soak_metrics: {args.csv_dir}: {e.strerror}", file=sys.stderr)
        readings, ok = {s: (None, []) for s in SENSORS}, False
    cpu = cpu_snapshot(args.proc)

    row = [fmt_ts(now), args.mode, fmt_ts(start), fmt_ts(end)]
    for s in SENSORS:
        prev, rows = readings[s]
        m = sensor_metrics(rows, prev, args.period[s])
        row += [m[c] for c in SENSOR_COLS]
    for p in PROCS:
        got = cpu_pct(prev_cpu, cpu, p)
        if got[0] == "":
            print(f"soak_metrics: process {p} is not running", file=sys.stderr)
            ok = False
        row += list(got)
    append_row(args.out, row)
    return cpu, ok, row


# --- main ---------------------------------------------------------------------

def parse_period(text):
    name, sep, ms = text.partition("=")
    if not sep or name not in SENSORS or not ms.isdigit() or int(ms) <= 0:
        raise argparse.ArgumentTypeError(f"expected SENSOR=MS with SENSOR in "
                                          f"{', '.join(SENSORS)}, got {text!r}")
    return name, int(ms)


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--once", action="store_true", help="record one snapshot and exit")
    ap.add_argument("--interval", type=float, default=600.0, help="seconds per cycle")
    ap.add_argument("--lag", type=float, default=30.0,
                    help="seconds a reading is given to reach the CSV")
    ap.add_argument("--csv-dir", default=str(CSV_DIR_DEFAULT))
    ap.add_argument("--out", default=str(OUT_DEFAULT))
    ap.add_argument("--period", type=parse_period, action="append", default=[],
                    metavar="SENSOR=MS", help="a sensor's --period-ms, if not the default")
    ap.add_argument("--proc", default="/proc", help=argparse.SUPPRESS)  # for tests
    args = ap.parse_args(argv)
    if args.interval <= 0 or args.lag < 0:
        ap.error("--interval must be > 0 and --lag >= 0")
    out, csv_dir = Path(args.out).resolve(), Path(args.csv_dir).resolve()
    if out == csv_dir or csv_dir in out.parents:
        ap.error("--out may not be inside --csv-dir")
    args.period = {**PERIODS_MS, **dict(args.period)}
    args.mode = "once" if args.once else "loop"
    return args


def main(argv=None):
    args = parse_args(argv)
    try:
        os.nice(19)
    except OSError:
        pass
    if args.once:
        _, ok, _ = run_cycle(args, None)
        return 0 if ok else 1

    stop = []
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda signum, frame: stop.append(signum))
    all_ok, cpu = True, None
    t0, k = time.monotonic(), 0
    while not stop:
        cpu, ok, _ = run_cycle(args, cpu)
        all_ok &= ok
        k += 1
        while not stop and time.monotonic() < t0 + k * args.interval:
            time.sleep(max(0.0, min(1.0, t0 + k * args.interval - time.monotonic())))
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
