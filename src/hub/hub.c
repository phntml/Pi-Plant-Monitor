#define _GNU_SOURCE /* getopt_long, epoll_pwait */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "analysis.h"
#include "log.h"
#include "msg.h"
#include "sock.h"
#include "store.h"

/*
 * Hub process (minimal): accepts sensor connections on a Unix socket and
 * appends every reading to a CSV through the store.
 *
 * Usage: hub [--socket=PATH] [--csv-dir=DIR | --csv=PATH] [--stale-ms=N]
 *            [--flush-ms=N] [--heartbeat-fd=N]
 *
 * Readings go to one file per UTC day, DIR/YYYY-MM-DD.csv (see store.h). The
 * default DIR is relative to the repo root; DIR is created if missing, but not
 * its parents. --csv=PATH writes everything to that one file instead.
 *
 * One epoll loop serves the listening socket, every client, and a periodic
 * timerfd. All descriptors are non-blocking and each ready client gets one
 * receive per wake-up, so a silent or chatty sensor never holds up the rest.
 *
 * Every tick (HUB_TICK_MS) the hub checks for stale clients: one that has
 * sent nothing (reading or heartbeat) for --stale-ms is logged once as
 * HEARTBEAT_MISSED, and again with recovered=1 when it next speaks. Stale
 * clients are not dropped; restarting sensors is the supervisor's job.
 *
 * Separately, the hub tracks each sensor (not connection) by its readings. One
 * with no good reading (no ERROR flag) for its timeout is logged once as
 * SENSOR_STALE, whether it is silent, gone, or sending only ERROR readings,
 * and as SENSOR_RECOVERED when a recent good reading arrives. The timeout is
 * 3 sample periods (at least 3 s), using the period in the sensor's heartbeats
 * or its default until one arrives. This state outlives connections and starts
 * with the hub, so a sensor that never connects also goes stale.
 *
 * Every message is validated before use; a malformed one is logged as
 * BAD_MSG (reason=size|type|sensor_id|sensor_id_mismatch) and dropped, but
 * the connection stays open. A client's sensor_id is latched from its first
 * valid message (reading or heartbeat); later messages must match it.
 * When a client closes (or recv fails) it is removed from epoll, its fd is
 * closed, and SENSOR_DISCONNECTED is logged with the client's gap totals.
 *
 * Each reading's seq is checked against the next one expected from that
 * client. The first reading on a connection sets the starting point: a
 * restarted sensor starts again at 0, while a sensor reconnecting after a
 * hub restart continues its sequence, beginning with a replay of its recent
 * readings (see sensor_loop.h). Those already in the CSV from before the
 * restart are dropped by the store, which also repairs a partial last row at
 * startup (see store.h). After the first reading, a forward skip is
 * logged as SEQ_GAP with the missing range and counted; the reading is still
 * stored. A seq that goes backwards (a duplicate or a confused sender) is
 * BAD_MSG reason=seq_regress and dropped.
 *
 * Valid readings from every sensor go to one batched store (see store.h):
 * the epoll thread only copies the formatted row into a fixed buffer, and a
 * writer thread does the disk write and fsync, so a slow disk never stalls
 * receiving. Rows are flushed at STORE_FLUSH_ROWS rows, or when the oldest is
 * --flush-ms old; the age is checked each tick, so that can be one tick late.
 * All buffered rows are written before the hub exits. So is everything
 * clients had already sent: on SIGTERM/SIGINT each client's socket is read
 * until empty (at most HUB_DRAIN_MAX messages, in case one keeps sending)
 * before it is closed, so a sensor stopped just before the hub loses nothing.
 *
 * Supervisor heartbeats: with --heartbeat-fd=N (an inherited socket; the
 * supervisor passes 3), a datagram goes to it at START and then from the
 * tick, every HUB_SUP_HEARTBEAT_MS. Sent from the epoll loop, they stop if
 * the loop hangs, so the supervisor can restart the hub. Each one carries the
 * hub's totals since it started (readings accepted, SEQ_GAP events, readings
 * missed; see sock_heartbeat_stats()), which the supervisor logs hourly. A
 * failed send is logged once (SYSCALL_FAIL op=heartbeat) and is never fatal.
 *
 * Exit codes:
 *   0  clean exit (SIGTERM/SIGINT)
 *   1  runtime failure (socket, CSV, epoll or timer could not be set up)
 *   2  usage error
 *
 * Analysis (see analysis.h): every accepted reading is also fed to the
 * analysis engine, and each tick tells it which sensors are offline (stale,
 * or sending ERROR readings, as tracked above) and re-evaluates its
 * diagnoses. It logs WATERING_DETECTED, DIAG_ON, DIAG_OFF and DIAG_UNKNOWN.
 */

#define EXIT_OK      0
#define EXIT_RUNTIME 1
#define EXIT_USAGE   2

#define HUB_SOCKET_DEFAULT   "hub.sock"
#define HUB_CSV_DIR_DEFAULT  "docs/evidence/readings"
#define HUB_MAX_CLIENTS      8
#define HUB_BACKLOG          8
#define HUB_TICK_MS          1000L
#define HUB_DRAIN_MAX        1024  /* messages read per client at exit */
#define HUB_STALE_MS_DEFAULT 6000L /* 3x the sensors' 2 s heartbeat */
#define HUB_SUP_HEARTBEAT_MS 2000L /* design doc: heartbeats every 2 s */

#define STALE_PERIODS        3     /* good readings missed before SENSOR_STALE */
#define STALE_MIN_MS         3000L /* must stay well above HUB_TICK_MS */
#define PERIOD_MS_MAX        (24U * 3600 * 1000) /* as the sensors' --period-ms */

/* epoll_event.data.u32 tags; client slots use their index. */
#define TAG_LISTEN UINT32_C(0xFFFFFFFF)
#define TAG_TIMER  UINT32_C(0xFFFFFFFE)

#define NS_PER_MS INT64_C(1000000)

struct client {
    int fd;             /* -1: slot free */
    uint32_t sensor_id; /* 0 until the first valid reading or heartbeat */
    int64_t last_rx_ns; /* CLOCK_MONOTONIC of accept or last message */
    bool stale;         /* HEARTBEAT_MISSED logged, not yet recovered */
    bool seq_started;   /* a reading has set next_seq on this connection */
    uint32_t next_seq;  /* seq expected in the next reading */
    uint32_t seq_gaps;  /* SEQ_GAP events on this connection */
    uint64_t seq_missed; /* readings skipped over, summed across gaps */
};

/* Per-sensor state, kept across connections. Times are CLOCK_MONOTONIC. */
struct sensor_health {
    uint32_t period_ms;        /* from its heartbeats; the default until then */
    int64_t last_reading_ns;   /* arrival of the last reading; 0 = none yet */
    int64_t last_heartbeat_ns; /* arrival of the last heartbeat; 0 = none yet */
    int64_t last_good_ns;      /* newest good reading's sample time, or hub start */
    bool errors;               /* ERROR readings since the last good one */
    bool stale;                /* SENSOR_STALE logged, not yet recovered */
};

static struct sensor_health health[SENSOR_SOIL + 1]; /* by sensor_id; [0] unused */
static struct analysis analysis;

static volatile sig_atomic_t stop_requested;

static int sup_fd = -1;          /* supervisor heartbeat socket; -1 = none */
static int64_t sup_beat_ns;      /* CLOCK_MONOTONIC of the last beat sent */
static bool sup_failing;         /* last beat failed; logged once */
static struct sock_hub_stats totals; /* since start, sent with each beat */

static void on_stop(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(FILE *out)
{
    fprintf(out, "usage: hub [--socket=PATH] [--csv-dir=DIR | --csv=PATH] [--stale-ms=N]"
                 " [--flush-ms=N] [--heartbeat-fd=N]  (defaults: %s, %s, %ld, %ld, none)\n",
            HUB_SOCKET_DEFAULT, HUB_CSV_DIR_DEFAULT, HUB_STALE_MS_DEFAULT, STORE_FLUSH_MS);
}

static int64_t mono_ns(void)
{
    struct timespec ts;
    /* CLOCK_MONOTONIC cannot fail with a valid pointer. */
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        log_error(EV_SYSCALL_FAIL, "op=fcntl fd=%d err=%s", fd, strerror(errno));
        return -1;
    }
    return 0;
}

static int epoll_add(int epfd, int fd, uint32_t tag)
{
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = tag };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        log_error(EV_SYSCALL_FAIL, "op=epoll_ctl_add fd=%d err=%s", fd, strerror(errno));
        return -1;
    }
    return 0;
}

static const char *client_name(const struct client *c)
{
    const char *n = sensor_kind_name(c->sensor_id);
    return n != NULL ? n : "unknown";
}

static void drop_client(int epfd, struct client *c)
{
    log_info(EV_SENSOR_DISCONNECTED, "sensor=%s fd=%d seq_gaps=%u seq_missed=%llu",
             client_name(c), c->fd, c->seq_gaps, (unsigned long long)c->seq_missed);
    if (epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL) < 0)
        log_warn(EV_SYSCALL_FAIL, "op=epoll_ctl_del fd=%d err=%s", c->fd, strerror(errno));
    if (sock_close(c->fd) < 0)
        log_warn(EV_SYSCALL_FAIL, "op=close fd=%d", c->fd);
    *c = (struct client){ .fd = -1 };
}

static void accept_client(int epfd, int listen_fd, struct client *clients)
{
    int fd = sock_accept(listen_fd);
    if (fd == -EAGAIN || fd == -EWOULDBLOCK)
        return; /* peer gave up before we got to it */
    if (fd < 0) {
        log_warn(EV_SYSCALL_FAIL, "op=accept err=%s", strerror(-fd));
        return;
    }
    if (set_nonblock(fd) < 0)
        goto reject;
    for (uint32_t i = 0; i < HUB_MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0)
            continue;
        if (epoll_add(epfd, fd, i) < 0)
            goto reject;
        clients[i] = (struct client){ .fd = fd, .last_rx_ns = mono_ns() };
        log_info(EV_CONNECT, "fd=%d", fd);
        return;
    }
    log_warn(EV_CONNECT, "fd=%d rejected=too_many_clients max=%d", fd, HUB_MAX_CLIENTS);
reject:
    (void)sock_close(fd);
}

/* Check a reading's seq against the next one expected. Logs and counts a
 * forward gap (the reading is still good). Returns false if seq went
 * backwards, in which case the reading must be dropped. */
static bool check_seq(struct client *c, uint32_t seq)
{
    if (!c->seq_started) { /* first reading on this connection sets the start */
        c->seq_started = true;
        c->next_seq = seq + 1;
        return true;
    }
    if (seq < c->next_seq) {
        log_warn(EV_BAD_MSG, "from=%s reason=seq_regress expected=%u got=%u",
                 client_name(c), c->next_seq, seq);
        return false;
    }
    if (seq > c->next_seq) {
        uint32_t count = seq - c->next_seq;
        c->seq_gaps++;
        c->seq_missed += count;
        totals.seq_gaps++;
        totals.seq_missed += count;
        log_warn(EV_SEQ_GAP, "sensor=%s expected=%u got=%u missing=%u-%u count=%u total=%llu",
                 client_name(c), c->next_seq, seq, c->next_seq, seq - 1, count,
                 (unsigned long long)c->seq_missed);
    }
    c->next_seq = seq + 1;
    return true;
}

static void health_init(void)
{
    int64_t now = mono_ns();
    health[SENSOR_LIGHT] = (struct sensor_health){
        .period_ms = PERIOD_MS_LIGHT, .last_good_ns = now };
    health[SENSOR_SOIL] = (struct sensor_health){
        .period_ms = PERIOD_MS_SOIL, .last_good_ns = now };
}

static int64_t health_timeout_ms(const struct sensor_health *h)
{
    int64_t ms = (int64_t)h->period_ms * STALE_PERIODS;
    return ms < STALE_MIN_MS ? STALE_MIN_MS : ms;
}

/* True if the timeout expires before the next tick: checked once per tick,
 * this reports a sensor within its timeout rather than up to a tick after. */
static bool health_overdue(const struct sensor_health *h, int64_t now)
{
    return now - h->last_good_ns > (health_timeout_ms(h) - HUB_TICK_MS) * NS_PER_MS;
}

static void health_heartbeat(const struct msg_heartbeat *hb)
{
    struct sensor_health *h = &health[hb->sensor_id];
    h->last_heartbeat_ns = mono_ns();
    if (hb->period_ms != 0 && hb->period_ms <= PERIOD_MS_MAX)
        h->period_ms = hb->period_ms;
}

static void health_reading(const struct msg_reading *r)
{
    struct sensor_health *h = &health[r->sensor_id];
    int64_t now = mono_ns();
    h->last_reading_ns = now;
    if (r->flags & MSG_FLAG_SENSOR_ERROR) {
        h->errors = true;
        return;
    }

    /* Go by sample time: a replayed old reading says nothing about now. */
    int64_t sampled = r->mono_ns < now ? r->mono_ns : now;
    if (sampled <= h->last_good_ns)
        return;
    int64_t down = now - h->last_good_ns;
    h->last_good_ns = sampled;
    h->errors = false;
    if (h->stale && !health_overdue(h, now)) {
        h->stale = false;
        log_info(EV_SENSOR_RECOVERED, "sensor=%s down_ms=%lld",
                 sensor_kind_name(r->sensor_id), (long long)(down / NS_PER_MS));
    }
}

/* Milliseconds since t, or -1 if it never happened. */
static long long age_ms(int64_t now, int64_t t)
{
    return t == 0 ? -1 : (long long)((now - t) / NS_PER_MS);
}

static void health_check(int64_t now)
{
    for (uint32_t id = SENSOR_LIGHT; id <= SENSOR_SOIL; id++) {
        struct sensor_health *h = &health[id];
        if (h->stale || !health_overdue(h, now))
            continue;
        h->stale = true;
        log_warn(EV_SENSOR_STALE,
                 "sensor=%s reason=%s timeout_ms=%lld reading_age_ms=%lld heartbeat_age_ms=%lld",
                 sensor_kind_name(id), h->errors ? "error" : "silent",
                 (long long)health_timeout_ms(h), age_ms(now, h->last_reading_ns),
                 age_ms(now, h->last_heartbeat_ns));
    }
}

/* Receive and act on one message from c. Returns true if one was received
 * (even a bad one) and c is still connected. */
static bool handle_client(int epfd, struct client *c, struct store *store)
{
    struct msg m;
    int rc = sock_recv(c->fd, &m);
    if (rc == -EAGAIN || rc == -EWOULDBLOCK)
        return false; /* spurious wake-up; nothing queued */
    if (rc == SOCK_DISCONNECTED) {
        drop_client(epfd, c);
        return false;
    }

    /* Anything the peer sent, even a malformed packet, shows it is alive. */
    if (rc == 0 || rc == -EMSGSIZE || rc == -EBADMSG) {
        c->last_rx_ns = mono_ns();
        if (c->stale) {
            c->stale = false;
            log_info(EV_HEARTBEAT_MISSED, "sensor=%s fd=%d recovered=1",
                     client_name(c), c->fd);
        }
    }
    if (rc == -EMSGSIZE || rc == -EBADMSG) {
        log_warn(EV_BAD_MSG, "from=%s reason=size", client_name(c));
        return true;
    }
    if (rc < 0) {
        log_warn(EV_SYSCALL_FAIL, "op=recv sensor=%s err=%s", client_name(c), strerror(-rc));
        drop_client(epfd, c);
        return false;
    }

    uint32_t id;
    switch (m.type) {
    case MSG_READING:
        id = m.u.reading.sensor_id;
        break;
    case MSG_HEARTBEAT:
        id = m.u.heartbeat.sensor_id;
        break;
    default:
        log_warn(EV_BAD_MSG, "from=%s reason=type type=%u", client_name(c), m.type);
        return true;
    }

    if (sensor_kind_name(id) == NULL) {
        log_warn(EV_BAD_MSG, "from=%s reason=sensor_id sensor_id=%u", client_name(c), id);
        return true;
    }
    if (c->sensor_id != 0 && id != c->sensor_id) {
        log_warn(EV_BAD_MSG, "from=%s reason=sensor_id_mismatch sensor_id=%u",
                 client_name(c), id);
        return true;
    }
    c->sensor_id = id;
    if (m.type == MSG_HEARTBEAT) {
        health_heartbeat(&m.u.heartbeat);
        return true;
    }

    const struct msg_reading *r = &m.u.reading;
    if (!check_seq(c, r->seq))
        return true;
    totals.readings++;
    health_reading(r);
    analysis_reading(&analysis, r);
    rc = store_put(store, r);
    if (rc < 0 && rc != -ENOBUFS) /* store logs its own drops */
        log_error(EV_STORE_ERROR, "sensor=%s seq=%u err=%s",
                  client_name(c), r->seq, strerror(-rc));
    return true;
}

/* Tell the supervisor the loop is alive, if it is listening. */
static void beat_supervisor(int64_t now)
{
    if (sup_fd < 0)
        return;
    sup_beat_ns = now;
    int rc = sock_heartbeat_stats(sup_fd, &totals);
    if (rc < 0 && !sup_failing)
        log_warn(EV_SYSCALL_FAIL, "op=heartbeat fd=%d err=%s", sup_fd, strerror(-rc));
    sup_failing = rc < 0;
}

/* Periodic work: supervisor heartbeat, staleness checks, flushing due rows. */
static void on_tick(int tfd, struct client *clients, int64_t stale_ns, struct store *store)
{
    uint64_t expirations;
    if (read(tfd, &expirations, sizeof expirations) < 0 && errno != EAGAIN)
        log_warn(EV_SYSCALL_FAIL, "op=read_timerfd err=%s", strerror(errno));

    int64_t now = mono_ns();
    if (now - sup_beat_ns >= HUB_SUP_HEARTBEAT_MS * NS_PER_MS)
        beat_supervisor(now);
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->fd < 0 || c->stale)
            continue;
        int64_t silent = now - c->last_rx_ns;
        if (silent > stale_ns) {
            c->stale = true;
            log_warn(EV_HEARTBEAT_MISSED, "sensor=%s fd=%d silent_ms=%lld",
                     client_name(c), c->fd, (long long)(silent / NS_PER_MS));
        }
    }
    health_check(now);
    for (uint32_t id = SENSOR_LIGHT; id <= SENSOR_SOIL; id++)
        analysis_set_online(&analysis, id, !health[id].stale && !health[id].errors);
    analysis_tick(&analysis, now);
    store_flush_due(store);
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "socket",   required_argument, NULL, 's' },
        { "csv",      required_argument, NULL, 'c' },
        { "csv-dir",  required_argument, NULL, 'd' },
        { "stale-ms", required_argument, NULL, 't' },
        { "flush-ms", required_argument, NULL, 'f' },
        { "heartbeat-fd", required_argument, NULL, 'F' },
        { "help",     no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    const char *socket_path = HUB_SOCKET_DEFAULT;
    const char *csv_path = NULL, *csv_dir = NULL;
    long stale_ms = HUB_STALE_MS_DEFAULT;
    long flush_ms = STORE_FLUSH_MS;

    int opt;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 's':
            socket_path = optarg;
            break;
        case 'c':
            csv_path = optarg;
            break;
        case 'd':
            csv_dir = optarg;
            break;
        case 't': {
            char *end;
            errno = 0;
            stale_ms = strtol(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || stale_ms <= 0
                || stale_ms > 24L * 3600 * 1000) {
                fprintf(stderr, "hub: invalid --stale-ms '%s'\n", optarg);
                usage(stderr);
                return EXIT_USAGE;
            }
            break;
        }
        case 'f': {
            char *end;
            errno = 0;
            flush_ms = strtol(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || flush_ms <= 0
                || flush_ms > 24L * 3600 * 1000) {
                fprintf(stderr, "hub: invalid --flush-ms '%s'\n", optarg);
                usage(stderr);
                return EXIT_USAGE;
            }
            break;
        }
        case 'F':
            sup_fd = sock_heartbeat_fd(optarg);
            if (sup_fd < 0) {
                fprintf(stderr, "hub: invalid --heartbeat-fd '%s': %s\n", optarg,
                        strerror(-sup_fd));
                usage(stderr);
                return EXIT_USAGE;
            }
            break;
        case 'h':
            usage(stdout);
            return EXIT_OK;
        default:
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "hub: unexpected argument '%s'\n", argv[optind]);
        usage(stderr);
        return EXIT_USAGE;
    }
    if (csv_path != NULL && csv_dir != NULL) {
        fprintf(stderr, "hub: --csv and --csv-dir cannot be used together\n");
        usage(stderr);
        return EXIT_USAGE;
    }
    if (csv_path == NULL && csv_dir == NULL)
        csv_dir = HUB_CSV_DIR_DEFAULT;
    /* For log lines: csv=PATH or csv_dir=DIR. */
    const char *csv_key = csv_dir != NULL ? "csv_dir" : "csv";
    const char *csv_val = csv_dir != NULL ? csv_dir : csv_path;
    const int64_t stale_ns = (int64_t)stale_ms * NS_PER_MS;

    if (log_open(NULL, "hub") < 0)
        return EXIT_RUNTIME;

    int exit_code = EXIT_RUNTIME;
    int listen_fd = -1, epfd = -1, tfd = -1;
    struct client clients[HUB_MAX_CLIENTS];
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)
        clients[i] = (struct client){ .fd = -1 };

    /* Block the stop signals except inside epoll_pwait, so a signal can't
     * slip in between checking stop_requested and going to sleep. */
    sigset_t block, wait_mask;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    if (sigprocmask(SIG_BLOCK, &block, &wait_mask) < 0) {
        log_error(EV_SYSCALL_FAIL, "op=sigprocmask err=%s", strerror(errno));
        return EXIT_RUNTIME;
    }
    sigdelset(&wait_mask, SIGTERM);
    sigdelset(&wait_mask, SIGINT);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) < 0 || sigaction(SIGINT, &sa, NULL) < 0) {
        log_error(EV_SYSCALL_FAIL, "op=sigaction err=%s", strerror(errno));
        return EXIT_RUNTIME;
    }

    /* After the signal mask is set: the writer thread inherits it. */
    static struct store store;
    int rc = csv_dir != NULL ? store_init_daily(&store, csv_dir) : store_init(&store, csv_path);
    if (rc < 0) {
        log_error(EV_STORE_ERROR, "op=open %s=%s err=%s", csv_key, csv_val, strerror(-rc));
        return EXIT_RUNTIME;
    }
    store_set_policy(&store, STORE_FLUSH_ROWS, flush_ms);

    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        log_error(EV_SYSCALL_FAIL, "op=epoll_create1 err=%s", strerror(errno));
        goto cleanup;
    }

    tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) {
        log_error(EV_SYSCALL_FAIL, "op=timerfd_create err=%s", strerror(errno));
        goto cleanup;
    }
    /* Tick at least as often as the stale threshold, so detection lags it
     * by at most one tick. */
    long tick_ms = stale_ms < HUB_TICK_MS ? stale_ms : HUB_TICK_MS;
    struct timespec tick = { .tv_sec = tick_ms / 1000, .tv_nsec = (tick_ms % 1000) * NS_PER_MS };
    struct itimerspec its = { .it_interval = tick, .it_value = tick };
    if (timerfd_settime(tfd, 0, &its, NULL) < 0) {
        log_error(EV_SYSCALL_FAIL, "op=timerfd_settime err=%s", strerror(errno));
        goto cleanup;
    }
    if (epoll_add(epfd, tfd, TAG_TIMER) < 0)
        goto cleanup;

    listen_fd = sock_listen(socket_path, HUB_BACKLOG);
    if (listen_fd < 0) {
        log_error(EV_SYSCALL_FAIL, "op=listen socket=%s err=%s",
                  socket_path, strerror(-listen_fd));
        goto cleanup;
    }
    if (set_nonblock(listen_fd) < 0 || epoll_add(epfd, listen_fd, TAG_LISTEN) < 0)
        goto cleanup;
    health_init();
    analysis_init(&analysis, mono_ns());
    log_info(EV_START, "socket=%s %s=%s stale_ms=%ld flush_rows=%d flush_ms=%ld",
             socket_path, csv_key, csv_val, stale_ms, STORE_FLUSH_ROWS, flush_ms);
    beat_supervisor(mono_ns());

    while (!stop_requested) {
        struct epoll_event evs[2 + HUB_MAX_CLIENTS];
        int n = epoll_pwait(epfd, evs, 2 + HUB_MAX_CLIENTS, -1, &wait_mask);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            log_error(EV_SYSCALL_FAIL, "op=epoll_pwait err=%s", strerror(errno));
            goto cleanup;
        }

        /* Clients first, so a slot freed this round can be reused below. */
        bool accept_ready = false, tick_ready = false;
        for (int i = 0; i < n; i++) {
            uint32_t tag = evs[i].data.u32;
            if (tag == TAG_LISTEN)
                accept_ready = true;
            else if (tag == TAG_TIMER)
                tick_ready = true;
            else if (tag < HUB_MAX_CLIENTS && clients[tag].fd >= 0)
                (void)handle_client(epfd, &clients[tag], &store);
        }
        if (accept_ready)
            accept_client(epfd, listen_fd, clients);
        if (tick_ready)
            on_tick(tfd, clients, stale_ns, &store);
    }
    log_info(EV_SIGNAL, "stopping");
    /* Store what the clients had already sent before closing them. */
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)
        for (int n = 0; clients[i].fd >= 0 && n < HUB_DRAIN_MAX &&
                        handle_client(epfd, &clients[i], &store); n++)
            ;
    exit_code = EXIT_OK;

cleanup:
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)
        if (clients[i].fd >= 0)
            drop_client(epfd, &clients[i]);
    if (tfd >= 0 && sock_close(tfd) < 0)
        exit_code = EXIT_RUNTIME;
    if (epfd >= 0 && sock_close(epfd) < 0)
        exit_code = EXIT_RUNTIME;
    if (listen_fd >= 0) {
        if (sock_close(listen_fd) < 0)
            exit_code = EXIT_RUNTIME;
        if (unlink(socket_path) < 0) {
            log_warn(EV_SYSCALL_FAIL, "op=unlink socket=%s err=%s",
                     socket_path, strerror(errno));
            exit_code = EXIT_RUNTIME;
        }
    }
    if (sup_fd >= 0 && sock_close(sup_fd) < 0)
        exit_code = EXIT_RUNTIME;
    rc = store_shutdown(&store);
    if (rc < 0) {
        log_error(EV_STORE_ERROR, "op=close %s=%s err=%s", csv_key, csv_val, strerror(-rc));
        exit_code = EXIT_RUNTIME;
    }
    if (exit_code == EXIT_OK)
        log_info(EV_STOP, NULL);
    return exit_code;
}
