# Evaluation Report

Raspberry Pi indoor plant monitor (light + soil moisture), solo project, CS 370.

## 1. Setup and method

**System:**
Four processes on one Pi: `light_proc` (BH1750, 1 Hz), `soil_proc` (capacitive probe through an MCP3008, every 10 s), `hub` (epoll aggregator, writes the append-only CSV with batched `fsync`), and `supervisor`.

**Measurement Script:**
`tools/soak_metrics.py` runs beside the system. It only reads the daily CSVs and `/proc` and never signals a daemon. Every 10 minutes it appends one row to `soak/metrics.csv` to cover jitter and CPU utilization per process, and RSS comes from the hourly heartbeat lines in the system log.

**Definitions:**

- *Jitter*: How far a reading's interval is from a whole number of sampling periods. It is derived from the timestamps of stored readings, so it measures how regularly samples are taken. It is **not** sample-to-storage latency. 
	- Target: < 50 ms.
- *CPU*: Percent of one core over the previous 10-minute window, from `/proc` tick counts. 
	- Target: < 5 %.
- *RSS*: Resident set size at each hourly heartbeat.

**Reproduce:**
Run `tools/soak_metrics.py` during a soak, then plot from `soak/metrics.csv` and the readings CSVs using `soak/plot_soak.py`.

## 2. Timing: sampling jitter

### 2.1 Summary

| Sensor | Period | Readings | Mean | p99 | Max | Target |
|---|---|---|---|---|---|---|
| light | 1000 ms | 140,941 | 0.015 ms | 0.228 ms | 201.228 ms | < 50 ms |
| soil | 10000 ms | 14,093 | 0.019 ms | 0.126 ms | 3.202 ms | < 50 ms |

Mean and p99 are more than 200× below the target for both sensors. One number does not meet it: the
light sensor's maximum, 201 ms.

### 2.2 Distribution

![Jitter CDF per sensor](evidence/graphs/latency_cdf.png)

*Figure 1. Jitter CDF per sensor (log x-axis).*

![Per-reading jitter histograms](evidence/graphs/jitter_over_time.png)

*Figure 2. Per-reading jitter histograms (log count axis).*

Most readings fall within a few tens of microseconds of schedule. About half of the light readings are within roughly 5 µs and about 78 % are within 10 µs. The soil sensor has a slightly heavier center (about 55 % within 10 µs), with a shoulder around 20–40 µs and almost everything inside 0.13 ms.

The histograms show the tail is isolated readings, not a broad spread. The light sensor has about two readings near 200 ms (That occured during startup) and one near 5 ms. The soil sensor has three readings between 0.6 ms and 3.2 ms.

### 2.3 Jitter over time

![Jitter per 10-minute window](evidence/graphs/jitter_over_time.png)

*Figure 3. Window mean, p99 and max jitter per 10-minute window (log y-axis).*

- **Light.** The 201 ms maximum is in the first window of the soak, so it looks like a startup transient. After that, window maxima stay near 0.5 ms with occasional spikes of 1–4 ms. Window means stay near 0.01 ms for the whole run.
- **Soil.** There are three brief spikes, at about 20:20 UTC and 22:30 UTC on 12-08 and about 11:00 UTC on 12-09. The largest window maximum is 3.2 ms. Each lasted one or two windows, and means returned to baseline immediately.
- No sustained drift in jitter appears over the ~39 h.

## 3. Resource footprint

### 3.1 CPU

![CPU per process](evidence/graphs/cpu_per_process.png)

*Figure 4. CPU per process per 10-minute window, with distribution.*

| Process | Typical | Range | Target |
|---|---|---|---|
| hub | 0.022 % | 0.018–0.023 % | < 5 % |
| light_proc | 0.012 % | 0.010–0.013 % | < 5 % |
| soil_proc | 0.003 % | 0.003–0.005 % | < 5 % |
| supervisor | 0.007 % | 0.005–0.008 % | < 5 % |

All four processes together use about 0.04 % of one core. The hub handles every message from both sensors plus the CSV flushes, and `light_proc` runs ten times as often as `soil_proc`. CPU is computed from `/proc` clock ticks, and one 10 ms tick over a 600 s window is about 0.0017 %. There was no dramatic upward trend over the ~39 h.

### 3.2 Memory

![RSS per process](evidence/graphs/rss_per_process.png)

*Figure 5. RSS per process at each hourly heartbeat (n = 39).*

| Process | RSS (all 39 heartbeats) |
|---|---|
| hub | 1552 KiB |
| light_proc | 1504 KiB |
| soil_proc | 1504 KiB |

RSS did not change at any heartbeat, so there is no sign of a leak or buffer growth over this period.
 
## 4. Domain

The product's job is a continuous, trustworthy record, so the primary metric is sustained sample rate with drop accounting from the sequence counters.

- Stored readings: 140,941 (light) and 14,093 (soil).
- At the normal rates these correspond to 39.15 h for both sensors, which is consistent with no missed samples.

## 5. Fault-injection Results

- `make faulttest` for mid-flush kills passed 16 times in a row (*As of 12/3/2026*) and tests using a child process of the store running its code and the parent sends `SIGKILL` at random points and only kills within the flush period count.
	- Store restarts with a valid CSV and nothing was lost
