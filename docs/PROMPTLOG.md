# Episode 1 - Shared Sensor Loop (Revised)
## Issue prompt: 

Handle the sensor's shared sensor loop: samples at the configured rate using `clock_nanosleep`, stamps each reading with a sequence number, monotonic time and wall time, sends it, and sends a heartbeat on its own interval. This is considered done when: both processes use the same loop code, sequence numbers increase by 1 per reading, and the measured sample period stays within a tolerance.

## Revision

The first plan Claude Code produced changed the hub and added `mono_ns` to the heartbeat. The revision removed the hub change, since staleness detection belonged to a later task (4.3), so I dropped mono_ns, and stamped the arrival time instead in the tests.

# Episode 2 - Hub Loss Reconnect (Revised)
## Issue Prompt:

Handle the case if the hub needs to reconnect. If the hub is lost, log `HUB_LOST`, keep sampling, and retry the connection with increasing delays (100ms doubling up to 5s). Keep a small buffer of recent readings and send them on reconnect. This is considered done when: killing and restarting the hub produces HUB_LOST and HUB_RECONNECTED log lines and the sequence numbers afterward have no gaps.

## Revision

I asked for a stale socket file, duplicate row, partial row, and header check to align with the later fault injection test (7.3). So the revised plan documented the duplicate, partial row allowance as a TODO and addeed the assertion of one header.

# Episode 3 - `DISCONNECT` vs. `SENSOR_DISCONNECTED` (Judgement Call)

Claude Code repeatedly tried to recommend using `DISCONNECT`, contrary to my design decisions. I chose to overrule the agent and keep `SENSOR_DISCONNECTED` to match the issues and design decisions I made.

# Episode 4 - Simulating Unplug (Judgement Call)

When creating the fake sensor backend, I needed to be able to ensure that behavior would be consistent when an unplug occurs on the fake and real backend. Claude Code recommended a `--unplug-file` flag for the backend for just this case. I chose to go along as suggested to keep behavior consistent and predictable so that later tests can test unplugs and replugs mid-run to confirm functionality on the Pi.

# Episode 5 - CLI Communication (Rejected Diff)

I forgot to cover how the CLI would communicate with the Pi, and especially in the case since I was using my laptop to SSH into the Pi and control it from there. Claude Code recognized this and recommended to include SSH code functionality in the CLI tool using local files as well. I chose against this because I didn't want any network functionality (since it went against the spec) or network-like code in the repository, and I also didn't want any C daemon changes either for the CLI.

# Episode 6 - Sensor Debugging Loop (Hardware)

The BH1750 light sensors had issues connecting to the Pi due to user-error. I tried prompting for changes to the code or different causes that may be the reason due to an empty `i2cdetect`, with `i2ctransfer` writes failing and reads returning `0x00 0x00`. I ultimately found the cause to be the breadboard setup and soldering orientation as connecting the pins directly to the Pi made the sensor work, but not completely as I also realized that I soldered the pins incorrectly. But I fixed those issues and the sensor worked.
