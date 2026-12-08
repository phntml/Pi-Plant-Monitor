#define _POSIX_C_SOURCE 200809L

#include "sensor_loop.h"

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "calibration.h"
#include "log.h"
#include "msg.h"
#include "sock.h"

#define NS_PER_SEC 1000000000LL

static int now_ns(clockid_t id, int64_t *out)
{
    struct timespec ts;
    if (clock_gettime(id, &ts) < 0)
        return -errno;
    *out = (int64_t)ts.tv_sec * NS_PER_SEC + ts.tv_nsec;
    return 0;
}

/* Sleep until CLOCK_MONOTONIC reaches deadline. 0, -EINTR or -errno. */
static int sleep_until(int64_t deadline)
{
    struct timespec ts = {
        .tv_sec  = (time_t)(deadline / NS_PER_SEC),
        .tv_nsec = (long)(deadline % NS_PER_SEC),
    };
    return -clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/*
 * Index of the next tick after tick to run: tick + 1, or the first tick
 * still in the future if now is already past that. Adds skipped ticks
 * to *skipped.
 */
static uint64_t next_tick(int64_t t0, int64_t interval, uint64_t tick, int64_t now,
                          uint64_t *skipped)
{
    uint64_t next = tick + 1;
    if (now >= t0 + (int64_t)next * interval) {
        uint64_t future = (uint64_t)((now - t0) / interval) + 1;
        *skipped += future - next;
        next = future;
    }
    return next;
}

static int send_heartbeat(const struct sensor_loop_cfg *cfg, int fd, pid_t pid,
                          struct sensor_loop_stats *st)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_HEARTBEAT;
    m.u.heartbeat.pid = (int32_t)pid;
    m.u.heartbeat.reading_count = st->readings;
    m.u.heartbeat.sensor_id = (uint32_t)cfg->kind;
    m.u.heartbeat.period_ms = (uint32_t)(cfg->period_ns / 1000000);
    int rc = sock_send(fd, &m);
    if (rc == 0)
        st->heartbeats++;
    return rc;
}

/* The last SENSOR_RING_LEN readings taken, oldest at head. */
struct ring {
    struct msg_reading r[SENSOR_RING_LEN];
    uint32_t head;
    uint32_t count;
};

static void ring_push(struct ring *rg, const struct msg_reading *r)
{
    rg->r[(rg->head + rg->count) % SENSOR_RING_LEN] = *r;
    if (rg->count < SENSOR_RING_LEN)
        rg->count++;
    else
        rg->head = (rg->head + 1) % SENSOR_RING_LEN;
}

/* Connection state toward the hub. */
struct link {
    int *fd;
    bool down;            /* HUB_LOST logged, not yet reconnected */
    int64_t lost_at;      /* CLOCK_MONOTONIC when the hub was lost */
    int64_t retry_ns;     /* delay before the next attempt */
    int64_t reconnect_at; /* CLOCK_MONOTONIC of the next attempt */
    uint32_t attempts;    /* connect attempts this outage */
    uint32_t taken_down;  /* readings taken this outage */
};

/* Read-failure state, for logging SENSOR_FAULT / SENSOR_OK once per outage. */
struct fault {
    bool on;        /* SENSOR_FAULT logged, no good read since */
    int64_t since;  /* CLOCK_MONOTONIC of the first failed read */
    uint32_t failed; /* failed reads this outage */
};

/* BH1750 full scale: the largest lux a 16-bit raw reading can convert to. */
#define LIGHT_LUX_MAX (65535.0 / LIGHT_COUNTS_PER_LUX)

/*
 * Whether v is physically possible for this sensor: finite and inside the
 * sensor's range. Anything else is a hardware fault, never a reading.
 */
static bool plausible(enum sensor_kind kind, double v)
{
    if (!isfinite(v) || v < 0.0)
        return false;
    return kind == SENSOR_LIGHT ? v <= LIGHT_LUX_MAX : v <= 100.0;
}

/* Sample the backend into m, stamping it with the next seq. */
static int take_reading(const struct sensor_loop_cfg *cfg, struct backend *b,
                        struct sensor_loop_stats *st, struct fault *ft, struct msg *m)
{
    struct backend_reading r = backend_read(b);
    if (r.status == BACKEND_OK && !plausible(cfg->kind, r.value))
        r = (struct backend_reading){ .status = BACKEND_FAIL, .err = ERANGE };

    memset(m, 0, sizeof *m);
    m->type = MSG_READING;
    m->u.reading.sensor_id = (uint32_t)cfg->kind;
    m->u.reading.seq = st->readings;
    int rc = now_ns(CLOCK_REALTIME, &m->u.reading.timestamp_ns);
    if (rc == 0)
        rc = now_ns(CLOCK_MONOTONIC, &m->u.reading.mono_ns);
    if (rc < 0) {
        log_error(EV_SYSCALL_FAIL, "op=clock_gettime err=%s", strerror(-rc));
        return rc;
    }
    if (b->ops != NULL && b->ops->simulated)
        m->u.reading.flags |= MSG_FLAG_SIMULATED;
    const char *sensor = sensor_kind_name(cfg->kind);
    if (r.status == BACKEND_OK) {
        m->u.reading.value = r.value;
        if (ft->on) {
            ft->on = false;
            log_info(EV_SENSOR_OK, "sensor=%s down_ms=%lld failed=%u seq=%u", sensor,
                     (long long)((m->u.reading.mono_ns - ft->since) / 1000000), ft->failed,
                     st->readings);
        }
    } else {
        m->u.reading.flags |= MSG_FLAG_SENSOR_ERROR; /* value stays 0 */
        if (!ft->on) {
            ft->on = true;
            ft->since = m->u.reading.mono_ns;
            ft->failed = 0;
            log_warn(EV_SENSOR_FAULT, "sensor=%s err=%s seq=%u", sensor, strerror(r.err),
                     st->readings);
        }
        ft->failed++;
    }
    st->readings++;
    return 0;
}

/* Schedule the next reconnect attempt, doubling the delay up to the cap. */
static void backoff(struct link *ln, int64_t now)
{
    ln->retry_ns *= 2;
    if (ln->retry_ns > SENSOR_RETRY_MAX_NS)
        ln->retry_ns = SENSOR_RETRY_MAX_NS;
    ln->reconnect_at = now + ln->retry_ns;
}

/*
 * Filter a send result: a lost hub with hub_path set closes the socket,
 * logs HUB_LOST and schedules the first reconnect, then reports success
 * so the loop keeps sampling. Anything else passes through.
 */
static int on_send(const struct sensor_loop_cfg *cfg, struct link *ln,
                   struct sensor_loop_stats *st, int rc, int64_t now)
{
    if (rc != SOCK_DISCONNECTED || cfg->hub_path == NULL)
        return rc;
    sock_close(*ln->fd); /* logs its own error; the fd is released either way */
    *ln->fd = -1;
    ln->down = true;
    ln->lost_at = now;
    ln->retry_ns = SENSOR_RETRY_MIN_NS;
    ln->reconnect_at = now + ln->retry_ns;
    ln->attempts = 0;
    ln->taken_down = 0;
    st->hub_lost++;
    log_warn(EV_HUB_LOST, "socket=%s seq=%u retry_ms=%lld", cfg->hub_path, st->readings,
             (long long)(SENSOR_RETRY_MIN_NS / 1000000));
    return 0;
}

/*
 * One reconnect attempt: connect, send a heartbeat, replay the ring. On any
 * disconnect along the way, back off and stay down. Returns 0 or -errno.
 */
static int try_reconnect(const struct sensor_loop_cfg *cfg, struct link *ln,
                         const struct ring *rg, pid_t pid, struct sensor_loop_stats *st,
                         int64_t now)
{
    ln->attempts++;
    int fd = sock_connect(cfg->hub_path); /* logs its own failure */
    if (fd < 0) {
        backoff(ln, now);
        return 0;
    }

    int rc = send_heartbeat(cfg, fd, pid, st);
    for (uint32_t i = 0; rc == 0 && i < rg->count; i++) {
        struct msg m;
        memset(&m, 0, sizeof m);
        m.type = MSG_READING;
        m.u.reading = rg->r[(rg->head + i) % SENSOR_RING_LEN];
        rc = sock_send(fd, &m);
    }
    if (rc != 0) {
        sock_close(fd);
        if (rc != SOCK_DISCONNECTED)
            return rc;
        backoff(ln, now);
        return 0;
    }

    *ln->fd = fd;
    ln->down = false;
    uint32_t dropped = ln->taken_down > rg->count ? ln->taken_down - rg->count : 0;
    st->reconnects++;
    st->replayed += rg->count;
    st->dropped += dropped;
    log_info(EV_HUB_RECONNECTED,
             "socket=%s attempts=%u down_ms=%lld replayed=%u first_seq=%u dropped=%u",
             cfg->hub_path, ln->attempts, (long long)((now - ln->lost_at) / 1000000),
             rg->count, rg->count ? rg->r[rg->head].seq : st->readings, dropped);
    return 0;
}

/*
 * Tell the supervisor this loop is alive, if it is listening. Only the first
 * failure of a run of failures is logged; none is fatal.
 */
static void beat_supervisor(const struct sensor_loop_cfg *cfg, bool *failing)
{
    if (cfg->sup_fd <= 0)
        return;
    int rc = sock_heartbeat(cfg->sup_fd);
    if (rc < 0 && !*failing)
        log_warn(EV_SYSCALL_FAIL, "op=heartbeat fd=%d err=%s", cfg->sup_fd, strerror(-rc));
    *failing = rc < 0;
}

int sensor_loop(const struct sensor_loop_cfg *cfg, struct backend *b, int *fd,
                struct sensor_loop_stats *st)
{
    memset(st, 0, sizeof *st);
    if (cfg->period_ns <= 0 || cfg->heartbeat_ns <= 0 || sensor_kind_name(cfg->kind) == NULL)
        return -EINVAL;

    const pid_t pid = getpid();
    int64_t t0;
    int rc = now_ns(CLOCK_MONOTONIC, &t0);
    if (rc < 0) {
        log_error(EV_SYSCALL_FAIL, "op=clock_gettime err=%s", strerror(-rc));
        return rc;
    }

    struct ring ring = { .count = 0 }; /* 2.5 KiB, fixed: no allocation */
    struct link ln = { .fd = fd };
    struct fault ft = { .on = false };
    bool sup_failing = false;

    /* First heartbeats right away, so liveness never waits on a sample. */
    beat_supervisor(cfg, &sup_failing);
    rc = on_send(cfg, &ln, st, send_heartbeat(cfg, *fd, pid, st), t0);
    if (rc != 0)
        return rc;
    uint64_t k = 0; /* next sample tick */
    uint64_t j = 1; /* next heartbeat tick */

    for (;;) {
        if (cfg->stop != NULL && *cfg->stop)
            return 0;

        int64_t sample_at = t0 + (int64_t)k * cfg->period_ns;
        int64_t beat_at = t0 + (int64_t)j * cfg->heartbeat_ns;
        /* Heartbeats stay on their grid while down: the supervisor's must. */
        int64_t other_at = ln.down && ln.reconnect_at < beat_at ? ln.reconnect_at : beat_at;
        rc = sleep_until(sample_at < other_at ? sample_at : other_at);
        if (rc == -EINTR)
            continue; /* re-check *stop; deadlines are unchanged */
        if (rc < 0) {
            log_error(EV_SYSCALL_FAIL, "op=clock_nanosleep err=%s", strerror(-rc));
            return rc;
        }

        int64_t now;
        if ((rc = now_ns(CLOCK_MONOTONIC, &now)) < 0) {
            log_error(EV_SYSCALL_FAIL, "op=clock_gettime err=%s", strerror(-rc));
            return rc;
        }

        if (ln.down && now >= ln.reconnect_at) {
            rc = try_reconnect(cfg, &ln, &ring, pid, st, now);
            if (rc != 0)
                return rc;
        }

        if (now >= sample_at) {
            struct msg m;
            if ((rc = take_reading(cfg, b, st, &ft, &m)) < 0)
                return rc;
            ring_push(&ring, &m.u.reading);
            if (ln.down) {
                ln.taken_down++;
            } else {
                rc = on_send(cfg, &ln, st, sock_send(*fd, &m), now);
                if (rc != 0)
                    return rc;
            }
            if (cfg->count != 0 && st->readings >= cfg->count)
                return 0;

            int64_t after;
            if ((rc = now_ns(CLOCK_MONOTONIC, &after)) < 0) {
                log_error(EV_SYSCALL_FAIL, "op=clock_gettime err=%s", strerror(-rc));
                return rc;
            }
            uint64_t skipped = 0;
            uint64_t next = next_tick(t0, cfg->period_ns, k, after, &skipped);
            if (skipped != 0) {
                int64_t late = after - (t0 + (int64_t)(k + 1) * cfg->period_ns);
                log_warn(EV_SAMPLE_OVERRUN, "missed=%llu late_ms=%lld seq=%u",
                         (unsigned long long)skipped, (long long)(late / 1000000),
                         st->readings - 1);
                st->missed_ticks += skipped;
            }
            k = next;
        }

        if (now >= beat_at) {
            beat_supervisor(cfg, &sup_failing); /* independent of the hub link */
            if (!ln.down) {
                rc = on_send(cfg, &ln, st, send_heartbeat(cfg, *fd, pid, st), now);
                if (rc != 0)
                    return rc;
            }
            int64_t after;
            if ((rc = now_ns(CLOCK_MONOTONIC, &after)) < 0) {
                log_error(EV_SYSCALL_FAIL, "op=clock_gettime err=%s", strerror(-rc));
                return rc;
            }
            uint64_t ignored = 0;
            j = next_tick(t0, cfg->heartbeat_ns, j, after, &ignored);
        }
    }
}
