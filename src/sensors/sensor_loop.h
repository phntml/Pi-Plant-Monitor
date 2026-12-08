#ifndef SENSOR_LOOP_H
#define SENSOR_LOOP_H

#include <signal.h>
#include <stdint.h>

#include "backend.h"

/*
 * The sampling loop shared by every sensor process.
 *
 * Timing is drift-free: t0 = CLOCK_MONOTONIC at start, sample k is due at
 * t0 + k*period_ns and heartbeat j at t0 + j*heartbeat_ns. Deadlines are
 * computed from k and j, never from the previous wake-up, and the loop
 * sleeps with clock_nanosleep(TIMER_ABSTIME) until the earlier of the two,
 * so per-iteration overhead never accumulates.
 *
 *   readings    seq = 0, 1, 2, ... (+1 per reading taken), sensor_id,
 *               timestamp_ns (CLOCK_REALTIME) and mono_ns (CLOCK_MONOTONIC)
 *               read back to back at sample time; MSG_FLAG_SIMULATED when the
 *               backend is simulated, MSG_FLAG_SENSOR_ERROR on a failed read.
 *   heartbeats  one immediately at start, then on their own grid,
 *               independent of the sample period and of overruns.
 *   overrun     if a sample runs past later ticks, those ticks are skipped
 *               (logged once as SAMPLE_OVERRUN, counted in missed_ticks) and
 *               the loop resumes on the original grid: no catch-up burst.
 *               Skipped ticks show as a gap in mono_ns, not in seq.
 *               Late heartbeats are likewise sent once, not in a burst.
 *
 * Hub loss: when cfg->hub_path is set and a send finds the hub gone, the
 * loop logs HUB_LOST, closes the socket (*fd = -1) and keeps sampling on the
 * same grid; heartbeats are skipped while disconnected. It reconnects to
 * hub_path after SENSOR_RETRY_MIN_NS, doubling the delay after each failed
 * attempt up to SENSOR_RETRY_MAX_NS. On success it sends a heartbeat, then
 * replays the last SENSOR_RING_LEN readings (sent or not, oldest first, so a
 * killed hub's unread or unflushed readings are resent too) and logs
 * HUB_RECONNECTED. Readings taken while down beyond the ring's capacity are
 * lost and reported as dropped=. A replayed reading may already be stored:
 * (sensor, seq) is a reading's identity. With hub_path NULL a lost hub ends
 * the loop with SOCK_DISCONNECTED instead.
 *
 * Supervisor heartbeats: with cfg->sup_fd set, a 1-byte datagram goes to it
 * at start and on every heartbeat tick (see sock_heartbeat()), whether or not
 * the hub is connected and whether or not reads succeed. It says only that
 * this loop is running, so the supervisor restarts a hung process but never
 * one whose sensor is unplugged or whose hub is gone. A failed send is
 * logged once (SYSCALL_FAIL op=heartbeat) and never ends the loop.
 *
 * Sensor faults: a read fails when the backend reports a failure (bus error,
 * timeout, a raw value the hardware cannot produce) or returns a value that is
 * not finite or outside the sensor's physical range (light 0..BH1750 full
 * scale lux, soil 0..100 %; err=ERANGE). The first failed read after good ones
 * (or at start) logs SENSOR_FAULT once; the first good read after that logs
 * SENSOR_OK with the outage length and failed-read count. Nothing else is
 * logged per failed read, so an unplugged sensor costs two log lines per
 * outage, but every failed read is still sent, value 0 and
 * MSG_FLAG_SENSOR_ERROR set, so the outage shows as ERROR rows.
 *
 * Stopping: the loop returns once *stop is nonzero. A signal handler that
 * sets it interrupts the sleep; one that arrives just before the sleep
 * starts is seen at the next wake-up, at most min(period, heartbeat) later.
 */

struct sensor_loop_cfg {
    enum sensor_kind kind;
    int64_t  period_ns;           /* sample period, > 0 */
    int64_t  heartbeat_ns;        /* heartbeat interval, > 0 */
    uint32_t count;               /* stop after this many readings; 0 = no limit */
    volatile sig_atomic_t *stop;  /* may be NULL */
    const char *hub_path;         /* reconnect here when the hub is lost; NULL = give up */
    int sup_fd;                   /* supervisor heartbeat socket; 0 = none */
};

#define SENSOR_RING_LEN     64                 /* recent readings kept for replay */
#define SENSOR_RETRY_MIN_NS 100000000LL        /* first reconnect delay: 100 ms */
#define SENSOR_RETRY_MAX_NS 5000000000LL       /* reconnect delay cap: 5 s */

struct sensor_loop_stats {
    uint32_t readings;     /* readings taken (= next seq); sent unless the hub was down */
    uint32_t heartbeats;   /* heartbeats sent */
    uint64_t missed_ticks; /* sample ticks skipped by overruns */
    uint32_t hub_lost;     /* HUB_LOST events */
    uint32_t reconnects;   /* HUB_RECONNECTED events */
    uint64_t replayed;     /* readings resent after reconnects */
    uint64_t dropped;      /* readings taken while down that fell out of the ring */
};

/*
 * Run the loop on an initialized backend, sending to the connected socket *fd.
 * With hub_path set the loop may close *fd and replace it (or leave -1 while
 * disconnected); the caller closes whatever *fd holds afterwards.
 * st is always filled in. Returns 0 on a clean stop (count reached or *stop
 * set), SOCK_DISCONNECTED if the peer went away and hub_path is NULL, or
 * -errno (-EINVAL for a bad cfg).
 */
int sensor_loop(const struct sensor_loop_cfg *cfg, struct backend *b, int *fd,
                struct sensor_loop_stats *st);

#endif /* SENSOR_LOOP_H */
