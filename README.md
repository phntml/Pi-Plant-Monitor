# Pi Plant Monitor
A Raspberry Pi 4 system, written in C, that tracks light and soil moisture for house plant owners who are away during the day.

![](docs/evidence/image.png)

## Features
- **Fault Isolation**: Each sesnor runs its own process and sends the readings to an `epoll` hub over a Unix domain socket.
- **Self-Healing**: A supervisor restarts crashed or hung processes with exponential backoff.
- **Durable Storage**: Append-only CSV with batched `fsync`
- **Diagnoses**: Flags plants that are too dry or overwatered
- **Status CLI**: Shows readings, sensor health and diagnoses

## Hardware
| Part | Interface |
|---|---|
| Raspberry Pi 4 | |
| BH1750 light sensor | I²C (`/dev/i2c-1`) |
| Capacitive soil moisture sensor + MCP3008 ADC | SPI (`/dev/spidev0.0`) |

## Quick Start
```
make
./build/bin/supervisor 2>>plant.log						## w/ sensors
./build/bin/supervisor --backend=fake 2>>plant.log		## w/o sensors
```
In a second terminal to check the status:
```
ui/plant.py status
```
Stop with Ctrl-C, however to keep it running after disconnecting from SSH or closing the terminal, start it inside `tmux`.

See [Running Documentation](docs/RUNNING.md) for detailed instructions for unattended runs, process supervision, fault testing, status CLI, and soak metrics.

## Results
Over a 40-hour soak test: 155,000+ readings logged, with 99th-percentile timing jitter under 0.25ms

![Jitter per Sensor](docs/evidence/graphs/latency_cdf.png)

## Requirements
- C17 compiler, GNU make and Linux headers
- Python3 (Standard library w/ `matplotlib` only for `tools/plot_soak.py`)
- Optional: valgrind for `make memcheck`

## Testing
```
make test			# unit tests
make uitest			# status CLI
make tooltest		# tools (after make)
make asan			# AddressSanitizer
make memcheck		# valgrind
```
