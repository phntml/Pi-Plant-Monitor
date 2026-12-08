# CS370-Term-Project-2026
This will be our repo for our CS370 Term Project


## Running

Build with `make`, then start the whole system from the repo root with one command:

```
./build/bin/supervisor --backend=fake
```

The supervisor starts `hub`, then `light_proc` and `soil_proc`, and logs `CHILD_STARTED name=<name> pid=<pid>` for each. The default `--backend=real` reads the BH1750 light sensor on `/dev/i2c-1` and the soil probe through an MCP3008 on `/dev/spidev0.0` (moisture %, calibrated in `src/sensors/calibration.h`). `--backend=fake` uses synthetic readings for running without the hardware; with `real` and no hardware the sensors exit at once.

A child that dies is restarted after a backoff delay: 1s, then doubling with each consecutive failure up to 60s (a child that ran for 60s starts again at 1s). Each restart is logged as `CHILD_RESTART name=<name> attempt=<n> delay_ms=<ms>`. With `--backend=real` on a machine without the sensor hardware you will see the sensors restarted this way.

Each child also sends the supervisor a heartbeat every 2s over an inherited socket (fd 3, `--heartbeat-fd=3`), straight from its main loop and independent of the hub connection and of sensor reads. A child that is alive but silent for 10s is hung: the supervisor logs `CHILD_HUNG name=<name> pid=<pid> silent_ms=<ms> timeout_ms=10000`, sends SIGTERM, then SIGKILL 2s later (`SIGNAL ... sig=KILL reason=hang_timeout`), and restarts it with the same backoff as a crash. To try it, run `kill -STOP $(pgrep -x light_proc)` in a second terminal. A failing sensor is not a hang: the sensor logs `SENSOR_FAULT` once and `SENSOR_OK` when reads recover, and keeps running. With the fake backend, `--unplug-file=<path>` on a sensor simulates an unplugged sensor: reads fail with EIO while that file exists.

Children inherit only fds 0-2 and the heartbeat socket on fd 3: every fd the system opens is close-on-exec, and the supervisor marks every fd above 3 close-on-exec before each exec, including fds it inherited without the flag. To check, compare `ls -l /proc/$(pgrep -x light_proc)/fd` before and after a few `kill -9`s; the count stays the same.

Once an hour (`--status-ms=N` to change it, min 1000) the supervisor logs one status line: `HEARTBEAT uptime_s=... <child>.alive=0|1 <child>.pid=... <child>.rss_kb=... <child>.restarts=...` for hub, light_proc and soil_proc, then the hub's `readings= seq_gaps= seq_missed=` totals (sent in its heartbeats, summed across hub restarts). A dead child shows `pid=0 rss_kb=-1`. `tools/status_log.py [--max-gap-s=N] supervisor.log` turns these lines into CSV and exits 1 on a malformed line or a gap over N seconds (default 3700).

To see all 4 processes, with the supervisor as the parent (PPID) of the other three, run this in a second terminal:

```
ps -o pid,ppid,args -p $(pgrep -x supervisor) --ppid $(pgrep -x supervisor)
```

Stop everything with Ctrl-C, or `kill $(pgrep -x supervisor)`.
