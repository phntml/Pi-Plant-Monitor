# Overview
This project will be an always-on houseplant monitor using a Raspberry Pi 4, with the idea being catered towards plant owners who are very busy and away for long periods of time. The project requires two sensors that run in isolated processes that feed a hub, writing to a crash-safe log where a supervisor keeps everything alive unattended without needing a network connection.
# Problem & User
The user is an indoor houseplant owner who is gone for most of the day and the problem they face is that plants are harmed while unattended for extended periods of time. Soil can dry out after a bright day and hot day, stay soggy for a week, or sit in a corner that is too dark to utilize the water it is given. A phone reminder can be used to say: "Make sure to water your plant on Tuesday at 8am", but it cannot see how fast the pot is drying or the other varying conditions. That requires a device that is present and awake all day for days at a time, measuring the conditions of the plant.
# Architecture
![Pi Plant Monitor Architecture](evidence/graphs/system-architecture.png)
Two sensors enter through separate Linux kernel interfaces, specifically so that a fault in one bus cannot stall the other. Each sensor samples on its own timer and sends fixed-size readings to the hub over a Unix socket. The hub is a single-threaded loop that checks the staleness and sequence gaps, feeds the analysis, and hands readings to the store; being the only code writing data onto the disk. The supervisor starts every child, restarts any that die or stop sending heartbeats, and is itself restarted by `systemd`.
## Sensor Wiring Map
### Raspberry Pi Header Connections
![Raspberry Pi Wiring](evidence/graphs/pi_wiring.png)
### Sensor Connections
- Soil Sensor
	- VCC ⟶ 3.3V rail
	- GND ⟶ Ground rail
	- AOUT ⟶ MCP3008 CH0 (1)
- MCP3008
	- VDD (16) & VREF (15) ⟶ 3.3V rail
	- AGND (14) & DGND (9) ⟶ Ground rail

## Sensor Details
### Soil
$$
\text{Calibration:}\\
\text{Dry}=875\pm1\ \ \ \
\text{Wet}=415\pm1\\ \\
\text{Formula:}\\
\text{moisture \%}=\frac{876-\text{raw}}{(876-415)}*100\\ \\
\text{Sample Rate: 10 seconds}
$$
### Light
$$
\text{Formula:}\\
\text{lux}=\frac{\text{raw}}{1.2}\ \ \ \ \text{raw}=(\text{first byte}*256)+\text{second byte}\\ \\
\text{Sample Rate: 1 second}
$$

# Mechanism Mapping
Two mechanisms are implemented: 
- Multi-process with Supervisor (E)
- Custom storage layer (D)
Both follow the same general idea that no one is required to watch the device when something goes wrong.
## Mechanism Table

|             Mechanism              |                                                                    Implemented By                                                                    |                                                                                  Justification                                                                                  |                                                           How its Measured                                                           |
| :--------------------------------: | :--------------------------------------------------------------------------------------------------------------------------------------------------: | :-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------: | :----------------------------------------------------------------------------------------------------------------------------------: |
| **Multi-Process Architecture (E)** | `light_proc` and `soil_proc` (for each sensor), `hub` (aggregates over Unix socket), `supervisor` (execs, signals, restarts, and heartbeat timeouts) | The owner is away for hours so faults wouldn't be noticed. A crash or hang must not stop readings and must be detected, logged, and recovered without monitoring from a person. |             `kill -9` and `SIGSTOP` on each child, record time to detect, restart, detect readings lost, and log lines.              |
|    **Custom Storage Layer (D)**    |                                `store` (inside the hub): batched-append only, `fsync` policy, and recovery on startup                                |                       Every diagnosis is a trend of drying rate against light received. The Pi runs from an SD card and writes are batched to limit wear.                       | Batched write rate and `fsync` count per hour. Repeated `kill -9` calls mid-write with validation to each file to measure rows lost. |
## Failure-Mode Table

|         Component          |         Failure          |                          Detected By                          |                                             System Response                                             |                                              Log                                               |
| :------------------------: | :----------------------: | :-----------------------------------------------------------: | :-----------------------------------------------------------------------------------------------------: | :--------------------------------------------------------------------------------------------: |
|        Light sensor        |        Unplugged         |           `read` on kernel returns `EIO` or `ENXIO`           |            Reading sent with `ERROR` flag, backend retries on later samples, diagnoses pause            | `LIGHT_READ_ERROR` (rate limited), `SENSOR_STALE light`, then `SENSOR_RECOVERED light down=Ns` |
|        Soil sensor         |        Unplugged         |           Values stuck or identical for $N$ samples           |                                Reading flagged `ERROR`, diagnoses pause                                 |                       `SENSOR_SUSPECT soil` then `SENSOR_RECOVERED soil`                       |
| `light_proc` & `soil_porc` |          Crash           | Supervisor calls `SIGCHILD` through `signalfd` then `waitpid` |                   Restart sensor with increasing backoff (1sec doubling up to 60sec)                    |    `CHILD_KILLED <proc>`, `CHILD_STARTED <proc> pid=id`, `SENSOR_STALE`/`SENSOR_RECOVERED`     |
| `light_proc` & `soil_porc` |        Crash Loop        |        Supervisor detects $N$ restarts within a window        |                               Marked `FAILED`, retried after 60sec delay                                |                `CHILD_FAILED <proc> restarts=N`, then a retry line every minute                |
| `light_proc` & `soil_porc` |           Hang           |             Supervisor  detects heartbeat timeout             |                                 `SIGKILL` then the normal restart path                                  |                           `CHILD_HUNG <proc>`, then the crash lines                            |
|            Hub             |          Crash           |                  Supervisor calls `SIGCHILD`                  | Hub restarted, sensors buffer recent readings and reconnect with backoff, store recovers file on starup |      `CHILD_KILLED hub`, `HUB_LOST`, `HUB_RECONNECTED` for each sensor, `STORE_RECOVERED`      |
|            Hub             | Incorrect message format |               Size, type, and sensor ID checks                |                                             Message dropped                                             |                                   `MSG_INVALID from=<proc>`                                    |
|           Store            |     Crash mid-flush      |                     Torn last line found                      |                                   File truncated to last complete row                                   |                                   `STORE_RECOVERED bytes=N`                                    |
|           Store            | `write` / `fsync` fails  |              Return value checked on every call               |                                        Keep buffering and retry                                         |                     `STORE_WRITE_ERROR errno=..` and `STORE_DROPPED n=...`                     |
|           Store            |       SD card full       |                   Retention & log rotation                    |                       Oldest daily file deleted at 30 days, logs rotated at 10MB                        |                                   `RETETION_DELETE file...`                                    |
|         Supervisor         |          Crash           |                       Nothing above it                        |                     Run the supervisor as a `systemd` service with `restart=always`                     |                    `systemd` entry, `SUPERVISOR_START` and `CLEANUP_ORPHAN`                    |
|          Whole Pi          |        Power loss        |                             Boot                              |                          `systemd` starts the supervisor, store recovery runs                           |                `SUPERVISOR_START` after a gap in heartbeats, visible in the CSV                |
## Storage & Data
Readings go to a daily, batched append-only CSV with readings from both light and soil processes logged once per second for light and once per ten seconds for soil. The flush policy is fulfilled when either 10 rows have been filled or 15 seconds have passed since the last flush. The process logs and heartbeats are logged about every minute as single lines with the time, process, and event details. On power cut at most the only thing lost is the last unflushed batch and startup recovery removes any half-written row. Each CSV file is kept for a maximum of 30 days, with any file that is older than 30 days being deleted; the CSV file rolls over to the next day at midnight GMT, so for Denver, CO the file rolls over to the next day at 5 PM MST (GMT-7).
## Constraints & Substitutions
The original plan was cut down from four sensors down to only two, which originally included a $\text{CO}_{2}$ sensor and pH sensor as well. This cost no pH or air-quality diagnosis capabilities but the cut was justified due to cost and complexity concerns. The price of reliable pH and $\text{CO}_{2}$ sensors can become quite expensive, and the complexity of adding two more surfaces to pull data from would overblow the scope of the project.

Also, the project had to pivot from containing 2 members to only myself due to complications that arose the the other team member. This put a strain on the workflow as my workflow doubled to completing the entire project by myself and conducting design decisions by myself as well.
## Evaluation Plan
The project will be evaluated by measuring the: 
- Sample Jitter (<50 ms)
- Dropped Readings (0 under normal operations)
- CPU Utilization (<5%)
- Crash Recovery (Detected in 1 s, restarted within 2 s, 0 readings lost)
- Hang Recovery (Detected and restarted within 10 s of heartbeat timeout)
- Crash Consistency (All files valid after recovery, never lose more than 1 batch)
## Ownership
Because of recent developments I will own all of the mechanisms, tools, tests, and docs.
## AI-Use Plan
Claude Code will be used to help plan and write code, explain kernel interfaces, review diffs, and write tests. The shipped product does not call any models or APIs and has no network capabilities. Branches will be used for each major/sub-issue.
