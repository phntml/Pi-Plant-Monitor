#ifndef SENSOR_H
#define SENSOR_H

#include "backend.h"

/*
 * Shared main for the sensor processes (light_proc, soil_proc).
 *
 * Usage: <proc> [--backend=real|fake] [--socket=PATH] [--count=N]
 *               [--period-ms=N] [--heartbeat-ms=N] [--heartbeat-fd=N]
 *               [--unplug-file=PATH]
 *
 *   --backend    backend to read from (default: real)
 *   --socket     hub socket to send readings to (default: SENSOR_SOCKET_DEFAULT)
 *   --count      stop cleanly after N readings; 0 = run until signalled
 *   --period-ms  sample period (default: 1000 for light, 10000 for soil)
 *   --heartbeat-ms  heartbeat interval, to the hub and the supervisor (2000)
 *   --heartbeat-fd  inherited supervisor heartbeat socket (the supervisor
 *                   passes 3); without it no supervisor heartbeats are sent
 *   --unplug-file   fake backend only: reads fail with EIO while PATH exists
 *
 * Every reading from a simulated backend carries MSG_FLAG_SIMULATED.
 *
 * Shutdown on SIGTERM/SIGINT: the handler only sets a flag; the sampling
 * loop sees it (the signal interrupts its sleep) and returns, then the hub
 * socket and backend are closed, SENSOR_EXIT is logged (code=, reason=,
 * sig=), STOP is logged last, and the process exits 0 with only the
 * standard descriptors open. Every other exit also logs SENSOR_EXIT, with
 * reason=count or error.
 *
 * Hub loss: the first connect must succeed (else exit 1). After that a lost
 * hub is never fatal: HUB_LOST is logged, sampling continues, the socket is
 * retried with backoff (100 ms doubling to 5 s), and on reconnect the recent
 * readings are replayed and HUB_RECONNECTED is logged (see sensor_loop.h).
 *
 * Exit codes:
 *   0  clean exit (--count reached, or SIGTERM/SIGINT)
 *   1  runtime failure (backend init, first hub connect, send error)
 *   2  usage error (unknown option or bad value)
 */

#define SENSOR_SOCKET_DEFAULT "hub.sock"

int sensor_main(enum sensor_kind kind, int argc, char **argv);

#endif /* SENSOR_H */
