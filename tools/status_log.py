#!/usr/bin/env python3
"""Parse and check the supervisor's status (HEARTBEAT) lines.

Usage: status_log.py [--max-gap-s=N] [LOG ...]   (default: stdin, 3700 s)

Reads log files (or stdin), keeps the supervisor's HEARTBEAT lines and
prints them as CSV on stdout: the timestamp, then every key of the line in
order. Exits 1, naming the line on stderr, if a line lacks a key, has an
extra or misordered key or a non-integer value, or comes more than
--max-gap-s seconds after the previous one (the line is due hourly; a gap
means the supervisor stalled or restarted). Exits 2 on a usage error.
The line format is documented at the top of src/supervisor/supervisor.c.
"""

import argparse
import csv
import fileinput
import sys
from datetime import datetime

CHILDREN = ("hub", "light_proc", "soil_proc")
KEYS = (
    ["uptime_s"]
    + [f"{c}.{f}" for c in CHILDREN for f in ("alive", "pid", "rss_kb", "restarts")]
    + ["readings", "seq_gaps", "seq_missed"]
)


def parse(line):
    """Return (timestamp, [values]) for a status line, None for any other
    line; raise ValueError for a malformed status line."""
    fields = line.rstrip("\n").split(" ")
    # <timestamp> <LEVEL> <name>[<pid>] <EVENT> <message...>
    if len(fields) < 4 or fields[3] != "HEARTBEAT" or not fields[2].startswith("supervisor["):
        return None
    pairs = fields[4:]
    if len(pairs) != len(KEYS):
        raise ValueError(f"expected {len(KEYS)} fields, got {len(pairs)}")
    values = []
    for want, pair in zip(KEYS, pairs):
        key, sep, val = pair.partition("=")
        if not sep or key != want:
            raise ValueError(f"expected key {want}, got {pair!r}")
        values.append(int(val))
    ts = datetime.strptime(fields[0], "%Y-%m-%dT%H:%M:%S.%fZ")
    return ts, values


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--max-gap-s", type=float, default=3700.0)
    ap.add_argument("logs", nargs="*")
    args = ap.parse_args()

    out = csv.writer(sys.stdout)
    out.writerow(["timestamp"] + KEYS)
    prev = None
    count = 0
    with fileinput.input(args.logs) as f:
        for line in f:
            try:
                got = parse(line)
            except ValueError as e:
                print(f"{fileinput.filename()}:{fileinput.filelineno()}: bad status line: {e}",
                      file=sys.stderr)
                return 1
            if got is None:
                continue
            ts, values = got
            if prev is not None and (ts - prev).total_seconds() > args.max_gap_s:
                print(f"{fileinput.filename()}:{fileinput.filelineno()}: "
                      f"{(ts - prev).total_seconds():.0f} s since the previous status line",
                      file=sys.stderr)
                return 1
            prev = ts
            count += 1
            out.writerow([line.split(" ", 1)[0]] + values)
    print(f"{count} status lines ok", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
