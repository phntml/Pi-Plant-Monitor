#!/usr/bin/env python3
"""Plot the soak's evaluation graphs: jitter, CPU and RSS per process.

Usage: plot_soak.py [--metrics=FILE] [--log=FILE] [--csv-dir=DIR] [--out-dir=DIR]
       (defaults: soak/metrics.csv, plant.log, docs/evidence/readings,
        docs/evidence/graphs)

The soak span is the first window_start to the last window_end in --metrics.
Writes these PNGs to --out-dir:
  latency_distribution.png  per sensor, histogram of every reading's timing
                            jitter |Δ - round(Δ/P)·P| over the soak span,
                            computed from the daily CSVs in --csv-dir exactly
                            as tools/soak_metrics.py does (restarts skipped)
  latency_cdf.png           the same values as an empirical CDF
  jitter_over_time.png      per sensor, the window mean / p99 / max jitter
                            from --metrics
  cpu_per_process.png       CPU % of one core per process from --metrics
                            (interval-basis rows only) over time and as a box plot
  rss_per_process.png       RSS per child from the supervisor's HEARTBEAT lines
                            in --log that fall within the soak span
and prints a summary table on stdout. Needs matplotlib. Exits 0, 1 if an
input is missing or malformed, 2 on a usage error.
"""

import argparse
import csv
import statistics
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))

import soak_metrics as sm  # noqa: E402  (also puts ui/ on sys.path)
import status_log  # noqa: E402
from plant import SENSORS  # noqa: E402

import matplotlib  # noqa: E402
matplotlib.use("Agg")
import matplotlib.dates as mdates  # noqa: E402
import matplotlib.pyplot as plt  # noqa: E402

METRICS_DEFAULT = REPO / "docs/evidence/soak/metrics.csv"
LOG_DEFAULT = REPO / "plant.log"
OUT_DIR_DEFAULT = REPO / "docs/evidence/graphs"
JITTER_TARGET_MS = 50.0
CPU_TARGET_PCT = 5.0
CHILDREN = status_log.CHILDREN

# Fixed colour per entity (categorical slots 1, 2, 3, 7 of the reference
# palette); a sensor and its process share a colour.
COLOR = {"hub": "#257de0", "light_proc": "#f47230", "soil_proc": "#00b894",
         "supervisor": "#6a4ce2", "light": "#f47230", "soil": "#00b894"}
TEXT, TEXT2, GRID = "#191919", "#666666", "#e6e6e6"
STAT_STYLE = {"mean": "-", "p99": "--", "max": ":"}

plt.rcParams.update({
    "figure.facecolor": "white", "axes.facecolor": "white",
    "axes.edgecolor": GRID, "axes.labelcolor": TEXT2, "axes.titlecolor": TEXT,
    "axes.titlesize": 11, "axes.titleweight": "bold", "axes.labelsize": 9,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8,
    "axes.spines.top": False, "axes.spines.right": False,
    "xtick.color": TEXT2, "ytick.color": TEXT2, "xtick.labelsize": 8,
    "ytick.labelsize": 8, "legend.fontsize": 8, "legend.frameon": False,
    "lines.linewidth": 2, "font.size": 9, "text.color": TEXT,
})


# --- data ---------------------------------------------------------------------

def load_metrics(path):
    """Rows of metrics.csv as dicts, with window_end parsed as "t"."""
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise ValueError("no rows")
    for r in rows:
        r["t"] = sm.parse_ts(r["window_end"])
    return rows


def pair_jitter(prev, rows, period_ms):
    """Per-pair jitter in ms over one sensor's (seq, mono_ns) readings, as in
    soak_metrics.sensor_metrics; restart pairs are skipped."""
    period = period_ms * 1_000_000
    seq = [prev] + rows if prev is not None else rows
    out = []
    for (a_seq, a_mono), (b_seq, b_mono) in zip(seq, seq[1:]):
        delta = b_mono - a_mono
        if b_seq < a_seq or delta <= 0:
            continue
        out.append(abs(delta - round(delta / period) * period) / 1e6)
    return out


def load_rss(path, start, end):
    """[(time, {child: rss_kb})] from the HEARTBEAT lines in start..end.
    A dead child (rss_kb -1) is left out of that line's dict."""
    idx = {c: status_log.KEYS.index(f"{c}.rss_kb") for c in CHILDREN}
    out = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            try:
                got = status_log.parse(line)
            except ValueError as e:
                raise ValueError(f"{path}:{n}: bad status line: {e}") from None
            if got is None:
                continue
            ts = got[0].replace(tzinfo=start.tzinfo)
            if start <= ts <= end:
                out.append((ts, {c: got[1][i] for c, i in idx.items() if got[1][i] >= 0}))
    return out


def num(text):
    return float(text) if text not in ("", None) else None


def pct(values, q):
    """q-th percentile (0-100) by the inclusive method soak_metrics uses."""
    if len(values) < 2:
        return values[0]
    return statistics.quantiles(values, n=1000, method="inclusive")[int(q * 10) - 1]


# --- figures ------------------------------------------------------------------

def time_axis(ax):
    ax.xaxis.set_major_locator(mdates.HourLocator(byhour=range(0, 24, 6)))
    ax.xaxis.set_major_formatter(mdates.DateFormatter("%m-%d\n%H:%M"))
    ax.set_xlabel("time (UTC)")


def save(fig, out_dir, name):
    path = Path(out_dir) / name
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {path}", file=sys.stderr)


def plot_distribution(jitter, out_dir):
    fig, axes = plt.subplots(1, len(SENSORS), figsize=(11, 4))
    for ax, s in zip(axes, SENSORS):
        v = jitter[s]
        ax.hist(v, bins=60, color=COLOR[s], edgecolor="white", linewidth=0.5)
        ax.set_yscale("log")
        ax.set_title(f"{s} sensor: per-reading jitter (n={len(v):,})")
        ax.set_xlabel("jitter (ms)")
        ax.set_ylabel("readings (log scale)")
        for label, x, style in (("mean", statistics.fmean(v), "-"),
                                ("p99", pct(v, 99), "--"), ("max", max(v), ":")):
            ax.axvline(x, color=TEXT2, linestyle=style, linewidth=1)
            ax.annotate(f"{label} {x:.3f}", (x, 1), xycoords=("data", "axes fraction"),
                        xytext=(3, -12 - 11 * list(STAT_STYLE).index(label)),
                        textcoords="offset points", fontsize=8, color=TEXT2)
    fig.suptitle(f"Sample timing jitter over the soak (target < {JITTER_TARGET_MS:g} ms)",
                 color=TEXT, fontsize=12)
    fig.tight_layout()
    save(fig, out_dir, "latency_distribution.png")


def plot_cdf(jitter, out_dir):
    fig, ax = plt.subplots(figsize=(8, 4.5))
    floor = min(x for s in SENSORS for x in jitter[s] if x > 0)
    for k, s in enumerate(SENSORS):
        v = sorted(max(x, floor) for x in jitter[s])
        n = len(v)
        ax.step(v, [(i + 1) / n for i in range(n)], where="post", color=COLOR[s],
                label=f"{s} (n={n:,})")
        p99 = pct(jitter[s], 99)
        ax.plot([p99], [0.99], "o", color=COLOR[s], markersize=8,
                markeredgecolor="white", markeredgewidth=2)
        ax.annotate(f"{s} p99 {p99:.3f} ms", (p99, 0.99), xytext=(8, -16 - 14 * k),
                    textcoords="offset points", fontsize=8, color=TEXT2)
    ax.set_xscale("log")
    ax.set_ylim(0, 1.02)
    ax.set_xlabel("jitter (ms, log scale)")
    ax.set_ylabel("fraction of readings ≤ x")
    ax.set_title(f"Jitter CDF per sensor (target < {JITTER_TARGET_MS:g} ms)")
    ax.legend(loc="lower right")
    fig.tight_layout()
    save(fig, out_dir, "latency_cdf.png")


def plot_jitter_over_time(rows, out_dir):
    fig, axes = plt.subplots(len(SENSORS), 1, figsize=(11, 6), sharex=True)
    for ax, s in zip(axes, SENSORS):
        for stat, style in STAT_STYLE.items():
            pts = [(r["t"], num(r[f"{s}_jitter_{stat}_ms"])) for r in rows]
            pts = [(t, y) for t, y in pts if y is not None]
            ax.plot([t for t, _ in pts], [y for _, y in pts], linestyle=style,
                    color=COLOR[s], linewidth=2 if stat == "mean" else 1.2,
                    label=f"window {stat}")
        ax.set_yscale("log")
        ax.set_ylabel("jitter (ms, log)")
        worst = max(num(r[f"{s}_jitter_max_ms"]) or 0 for r in rows)
        ax.set_title(f"{s} sensor: jitter per 10-min window "
                     f"(worst {worst:.3f} ms; target < {JITTER_TARGET_MS:g} ms)")
        ax.legend(loc="upper right", ncol=3)
    time_axis(axes[-1])
    fig.tight_layout()
    save(fig, out_dir, "jitter_over_time.png")


def cpu_series(rows):
    """{proc: [(t, pct)]} over interval-basis rows."""
    return {p: [(r["t"], float(r[f"{p}_cpu_pct"])) for r in rows
                if r[f"{p}_cpu_basis"] == "interval" and r[f"{p}_cpu_pct"]]
            for p in sm.PROCS}


def plot_cpu(cpu, out_dir):
    fig, (ax, box) = plt.subplots(1, 2, figsize=(12, 4.5),
                                  gridspec_kw={"width_ratios": [3, 1]})
    for p in sm.PROCS:
        ax.plot([t for t, _ in cpu[p]], [y for _, y in cpu[p]], color=COLOR[p],
                linewidth=1.5, label=p)
    ax.set_ylim(0, max(y for p in sm.PROCS for _, y in cpu[p]) * 1.3)
    ax.set_ylabel("CPU (% of one core)")
    ax.set_title(f"CPU per process, 10-min windows (target < {CPU_TARGET_PCT:g}%)")
    ax.legend(loc="upper right", ncol=4)
    time_axis(ax)
    bp = box.boxplot([[y for _, y in cpu[p]] for p in sm.PROCS], patch_artist=True,
                     widths=0.5, medianprops={"color": TEXT, "linewidth": 1.5},
                     flierprops={"markersize": 4, "markeredgecolor": TEXT2})
    box.set_xticks(range(1, len(sm.PROCS) + 1), sm.PROCS, rotation=20)
    for patch, p in zip(bp["boxes"], sm.PROCS):
        patch.set_facecolor(COLOR[p])
        patch.set_edgecolor("white")
    box.set_ylim(bottom=0)
    box.set_title("Distribution")
    box.set_ylabel("CPU (% of one core)")
    fig.tight_layout()
    save(fig, out_dir, "cpu_per_process.png")


def plot_rss(rss, out_dir):
    fig, ax = plt.subplots(figsize=(11, 4))
    for k, c in enumerate(CHILDREN):
        pts = [(t, v[c] / 1024) for t, v in rss if c in v]
        kib = sorted({v[c] for _, v in rss if c in v})
        if not kib:
            continue  # dead at every heartbeat
        span = f"{kib[0]} KiB" if len(kib) == 1 else f"{kib[0]}-{kib[-1]} KiB"
        # dashed after the first, so a series hidden under an equal one shows
        ax.step([t for t, _ in pts], [y for _, y in pts], where="post",
                color=COLOR[c], label=f"{c} ({span})",
                linestyle="-" if k == 0 else (0, (4, 4)) if k == 1 else (4, (4, 4)))
        ax.plot([t for t, _ in pts], [y for _, y in pts], "o", color=COLOR[c],
                markersize=4, markeredgecolor="white", markeredgewidth=1)
    top = max(v for _, d in rss for v in d.values()) / 1024
    ax.set_ylim(0, top * 1.3)
    ax.set_ylabel("RSS (MiB)")
    ax.set_title(f"Resident memory per process, hourly heartbeat (n={len(rss)})")
    ax.legend(loc="lower right", ncol=3)
    time_axis(ax)
    fig.tight_layout()
    save(fig, out_dir, "rss_per_process.png")


# --- summary ------------------------------------------------------------------

def summary(rows, jitter, cpu, rss):
    print(f"soak span {rows[0]['window_start']} .. {rows[-1]['window_end']} "
          f"({len(rows)} windows)")
    print(f"\n{'sensor':<8}{'n':>9}{'mean ms':>10}{'p50 ms':>10}{'p99 ms':>10}"
          f"{'max ms':>10}{'dropped':>9}{'restarts':>10}")
    for s in SENSORS:
        v = jitter[s]
        dropped = sum(int(r[f"{s}_dropped"] or 0) for r in rows)
        restarts = sum(int(r[f"{s}_restarts"] or 0) for r in rows)
        print(f"{s:<8}{len(v):>9,}{statistics.fmean(v):>10.3f}{pct(v, 50):>10.3f}"
              f"{pct(v, 99):>10.3f}{max(v):>10.3f}{dropped:>9}{restarts:>10}")
    print(f"\n{'process':<12}{'cpu mean %':>11}{'cpu max %':>11}{'rss min KiB':>13}"
          f"{'rss max KiB':>13}")
    for p in sm.PROCS:
        v = [y for _, y in cpu[p]]
        r = [d[p] for _, d in rss if p in d]
        rmin, rmax = (f"{min(r)}", f"{max(r)}") if r else ("-", "-")
        print(f"{p:<12}{statistics.fmean(v) if v else 0:>11.3f}{max(v, default=0):>11.3f}"
              f"{rmin:>13}{rmax:>13}")


# --- main ---------------------------------------------------------------------

def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--metrics", default=str(METRICS_DEFAULT))
    ap.add_argument("--log", default=str(LOG_DEFAULT))
    ap.add_argument("--csv-dir", default=str(sm.CSV_DIR_DEFAULT))
    ap.add_argument("--out-dir", default=str(OUT_DIR_DEFAULT))
    return ap.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    try:
        rows = load_metrics(args.metrics)
        start, end = sm.parse_ts(rows[0]["window_start"]), rows[-1]["t"]
        readings = sm.read_rows(args.csv_dir, start, end)
        rss = load_rss(args.log, start, end)
    except (OSError, ValueError, KeyError) as e:
        print(f"plot_soak: {e}", file=sys.stderr)
        return 1
    jitter = {s: pair_jitter(*readings[s], sm.PERIODS_MS[s]) for s in SENSORS}
    missing = [s for s in SENSORS if not jitter[s]]
    if missing or not rss:
        print(f"plot_soak: no data for {', '.join(missing or ['RSS heartbeats'])} "
              f"in the soak span", file=sys.stderr)
        return 1
    cpu = cpu_series(rows)

    Path(args.out_dir).mkdir(parents=True, exist_ok=True)
    plot_distribution(jitter, args.out_dir)
    plot_cdf(jitter, args.out_dir)
    plot_jitter_over_time(rows, args.out_dir)
    plot_cpu(cpu, args.out_dir)
    plot_rss(rss, args.out_dir)
    summary(rows, jitter, cpu, rss)
    return 0


if __name__ == "__main__":
    sys.exit(main())
