# CS370-Term-Project-2026
This will be our repo for our CS370 Term Project


## Running

`cd` to the repository root, build with `make`, then start the whole system with either:

```
./build/bin/supervisor				 		# If you have the sensors	
./build/bin/supervisor --backend=fake		# If you don't have the sensors
```

The supervisor starts `hub`, then `light_proc` and `soil_proc`, and logs `CHILD_STARTED name=<name> pid=<pid>` for each. The default `--backend=real` reads the BH1750 light sensor on `/dev/i2c-1` (lux) and the soil probe through an MCP3008 on `/dev/spidev0.0` (moisture %, calibrated in `src/sensors/calibration.h`). `--backend=fake` uses synthetic readings for running without the hardwaree.

A child that dies is restarted after a backoff delay: 1s, then doubling with each consecutive failure up to 60s (a child that ran for 60s starts again at 1s). Each restart is logged as `CHILD_RESTART name=<name> attempt=<n> delay_ms=<ms>`.

Each child also sends the supervisor a heartbeat every 2s over an inherited socket (fd 3, `--heartbeat-fd=3`), straight from its main loop and independent of the hub connection and of sensor reads. A child that is alive but silent for 10s is hung: the supervisor logs `CHILD_HUNG name=<name> pid=<pid> silent_ms=<ms> timeout_ms=10000`, sends SIGTERM, then SIGKILL 2s later (`SIGNAL ... sig=KILL reason=hang_timeout`), and restarts it with the same backoff as a crash. To try it, run `kill -STOP $(pgrep -x light_proc)` in a second terminal. A failing sensor is not a hang: the sensor logs `SENSOR_FAULT` once and `SENSOR_OK` when reads recover, and keeps running. With the fake backend, `--unplug-file=<path>` on a sensor simulates an unplugged sensor: reads fail with EIO while that file exists.

Children inherit only fds 0-2 and the heartbeat socket on fd 3: every fd the system opens is close-on-exec, and the supervisor marks every fd above 3 close-on-exec before each exec, including fds it inherited without the flag. To check, compare `ls -l /proc/$(pgrep -x light_proc)/fd` before and after a few `kill -9`s; the count stays the same.

Once an hour (`--status-ms=N` to change it, min 1000) the supervisor logs one status line: `HEARTBEAT uptime_s=... <child>.alive=0|1 <child>.pid=... <child>.rss_kb=... <child>.restarts=...` for hub, light_proc and soil_proc, then the hub's `readings= seq_gaps= seq_missed=` totals (sent in its heartbeats, summed across hub restarts). A dead child shows `pid=0 rss_kb=-1`. `tools/status_log.py [--max-gap-s=N] supervisor.log` turns these lines into CSV and exits 1 on a malformed line or a gap over N seconds (default 3700).

To see all 4 processes, with the supervisor as the parent (PPID) of the other three, run this in a second terminal:

```
ps -o pid,ppid,args -p $(pgrep -x supervisor) --ppid $(pgrep -x supervisor)
```

Stop everything with Ctrl-C, or `kill $(pgrep -x supervisor)`.

### Keeping it running after the terminal or SSH session closes

Started in the foreground as above, the system stops when its terminal closes or the SSH connection drops: the supervisor gets SIGHUP, which it does not handle, so it exits, and the kernel then sends each child SIGTERM. For a long run such as the 48h soak, start it in one of these ways instead. In each, the log goes to `plant.log` so the [Status CLI](#status-cli) can read it.

**tmux (recommended).** tmux keeps the session alive on the Pi after you disconnect, and you can reattach to see the output or stop it with Ctrl-C. Install it once with `sudo apt install tmux`, then:

```
tmux new -s plant                              # start a session named "plant"
cd <repo root>
./build/bin/supervisor 2>>plant.log            # starts the system
```

Detach with Ctrl-b then d; the system keeps running, and you can log out. Later, reconnect and run `tmux attach -t plant` to get back to it (`tmux ls` lists sessions). To watch the log live instead, run `tail -f plant.log` in the session. Stop it with Ctrl-C inside the session, or `kill $(pgrep -x supervisor)` from anywhere. The same works with `screen` (`screen -S plant`, detach with Ctrl-a then d, reattach with `screen -r plant`).

**nohup.** Without tmux, start it in the background with SIGHUP ignored, from the repo root:

```
nohup ./build/bin/supervisor >/dev/null 2>>plant.log &
```

It survives logout; follow it with `tail -f plant.log` and stop it with `kill $(pgrep -x supervisor)`. Unlike tmux, there is no terminal to come back to, so everything you see is in `plant.log`.

Neither way survives a reboot or power loss of the Pi; after one, start the system again the same way. Check that it is up with `pgrep -a supervisor` or `ui/plant.py status`.

## Status CLI

`ui/plant.py` is the terminal interface, meant to be run on the Pi while the system runs on the real sensors. It only reads what the daemons wrote: the daily CSVs and the log. The daemons log to stderr, so start the system from the repo root with its log saved to a file:

```
./build/bin/supervisor 2>>plant.log
```

Then, from any directory:

```
ui/plant.py status
```

It shows how long the supervisor and the hub have been up and which backend is running, with a warning if the readings are not from real hardware (`--backend=fake` or `SYNTHETIC` rows). For each sensor it shows:

- the latest CSV reading (value, age, seq, flags). An `ERROR` reading has no real value, so it shows `read failed` and the last good reading. Rows reach the CSV in batches, so the age includes the flush delay (up to 15s).
- its state: the last `SENSOR_STALE`/`SENSOR_RECOVERED` line since the hub started (`unknown` if none).
- its hardware: the sensor process's last `START`, `SENSOR_FAULT`, `SENSOR_OK` or failed init (for example `INIT FAILED err=No such file or directory` when `/dev/i2c-1` or `/dev/spidev0.0` is missing).
- its process: the supervisor's last `CHILD_STARTED`/`CHILD_EXITED`/`CHILD_RESTART` line for it.

Each diagnosis comes from its last `DIAG_ON`/`DIAG_OFF`/`DIAG_UNKNOWN` line since the hub started. For an offline sensor, the diagnoses that depend on it are listed. By default it reads `docs/evidence/readings/` and `plant.log` in the repo, wherever it is run from. Options: `--csv-dir=DIR` or `--csv=FILE`, `--log=FILE`, `--now=ISO`. Tests: `make uitest`.

## Soak metrics

`tools/soak_metrics.py` records the soak's evaluation metrics while the system runs: per sensor, sample jitter and dropped readings; per process (hub, light_proc, soil_proc, supervisor), CPU usage. It is read-only toward the system (it runs at nice 19, only reads the daily CSVs and `/proc`, and never signals a daemon), so it can run beside the 48h soak. Start the system from the repo root as above, then in a second terminal:

```
tools/soak_metrics.py
```

It loops, one cycle every 10 minutes (`--interval=S`), appending one row per cycle to `soak/metrics.csv` (`--out=FILE`; it may not be inside the readings directory). Stop it with Ctrl-C or `kill`; it finishes the current cycle first. To keep it running after logging out, use `mkdir -p soak && nohup tools/soak_metrics.py 2>>soak/metrics.log &`. For a single snapshot instead of the loop:

```
tools/soak_metrics.py --once
```

Each row covers the readings since the previous row's `window_end` (or the last `--interval` for the first row), up to 30s ago (`--lag=S`, longer than the hub's 15s CSV flush), so every sample is counted exactly once, across loop restarts and `--once` runs. The columns are:

- `run_time, mode, window_start, window_end`: when it ran, `loop` or `once`, and the window covered.
- `<sensor>_samples`: readings in the window.
- `<sensor>_dropped`: scheduled readings with none (seq gaps, skipped overrun ticks, restart downtime); `<sensor>_seq_gaps` and `<sensor>_restarts` break this down.
- `<sensor>_jitter_mean_ms`, `_p99_ms`, `_max_ms`: how far each reading's interval is from a whole number of periods (target < 50 ms).
- `<proc>_pid`, `<proc>_cpu_pct`, `<proc>_cpu_basis`: CPU as % of one core (target < 5%), since the previous cycle (`interval`) or, on the first cycle, `--once` or after a restart, over the process's life (`lifetime`). Empty if the process is not running.

Jitter and drops assume the default periods (light 1000 ms, soil 10000 ms); if a sensor runs with `--period-ms`, pass it as `--period=light=MS`. Other options: `--csv-dir=DIR`. It exits 1 if the readings directory or a process is missing (the row is still written), 2 on a usage error. Tests: `make tooltest` (the fake-backend test needs `make` first).

After the soak, `tools/plot_soak.py` turns `soak/metrics.csv`, the readings in `docs/evidence/readings` and the supervisor's HEARTBEAT lines in `plant.log` into the evaluation graphs in `docs/evidence/graphs/`: per-reading jitter histogram and CDF per sensor (same jitter math as `soak_metrics.py`, over the soak's span), window jitter over time, CPU per process, and RSS per child. It also prints a summary table. Options: `--metrics=FILE`, `--log=FILE`, `--csv-dir=DIR`, `--out-dir=DIR`. Needs matplotlib (`pip install matplotlib`).


# Dependecies
- C toolchain: a C17 compiler (cc/gcc) and GNU make
- C libraries: glibc/POSIX and Linux headers (sys/epoll, timerfd, prctl, linux/i2c-dev.h, linux/spi/spidev.h), pthreads (-pthread) and libm (-lm)
- Memory checks: the make asan target needs AddressSanitizer/UBSan support in the compiler, and make memcheck needs valgrind
- Python 3: standard library only for ui/ and tools/
- matplotlib (brings numpy, pillow and others): needed only for tools/plot_soak.py. It's the project's only third-party Python package.
- strace: used to capture the evidence in docs/evidence/flush/; not needed to build or run
