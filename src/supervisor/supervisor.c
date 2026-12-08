#define _GNU_SOURCE /* getopt_long, pipe2, SOCK_CLOEXEC */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "sock.h"

/*
 * Supervisor: starts every other process of the system from a static table
 * and stays their parent.
 *
 * Usage: supervisor [--backend=real|fake] [--status-ms=N]
 *
 *   --backend   passed to both sensors (default: real, as theirs)
 *   --status-ms interval of the status line below (default: 1 hour, min 1000)
 *
 * Children are started in table order. The hub comes first, and the sensors
 * only once it accepts connections, because a sensor exits if its first
 * connect fails. The check is a connection of our own, which the hub logs as
 * a client that connects and leaves (sensor=unknown).
 *
 * The binaries are found next to the supervisor's own. Children inherit its
 * working directory, so hub.sock and the hub's default CSV directory are
 * relative to wherever the supervisor was started.
 *
 * SIGCHLD is blocked and taken synchronously with the stop signals; on each
 * one every exited child is reaped (waitpid(-1)), so none stays a zombie.
 *
 * Each child is logged as CHILD_STARTED once its exec has succeeded, and as
 * CHILD_EXITED when reaped. If any child cannot be started, or the hub does not
 * come up, the ones already running are stopped and the supervisor exits 1.
 *
 * On SIGTERM/SIGINT the children are stopped in reverse order of dependency:
 * the sensors, then the hub, so it stores their last readings. A child that
 * ignores SIGTERM for STOP_TIMEOUT_MS is killed. From the first stop signal on
 * nothing is restarted, and pending restarts are cancelled. Once every child
 * is gone, SYSTEM_STOPPED sig=TERM|INT|none code=<exit code> is logged (then
 * STOP, on a clean exit).
 *
 * Each child runs in its own process group, so Ctrl+C in a terminal (SIGINT
 * to the foreground group) reaches only the supervisor, which then stops the
 * children in the order above rather than all at once. In exchange, each
 * child is sent SIGTERM by the kernel if the supervisor dies
 * (PR_SET_PDEATHSIG), so it is not left running.
 *
 * A child that dies while the system runs is restarted after a delay: 1s
 * after its first death, doubling with each consecutive one, at most 60s.
 * Each restart is logged as CHILD_RESTART name= attempt=N delay_ms=M when it
 * is scheduled. A child that ran for RESTART_RESET_MS before dying counts as
 * healthy again and restarts from attempt 1. Children that die during
 * shutdown, or after a startup failure, are not restarted. A restarted hub is
 * not waited for: the sensors reconnect on their own.
 *
 * Hangs: each child gets one end of a SOCK_DGRAM socketpair as fd 3
 * (--heartbeat-fd=3) and sends a 1-byte heartbeat on it every 2s from its
 * main loop, whatever the state of its sensor or of the hub. The supervisor
 * drains these at least every HEARTBEAT_CHECK_MS. A child that has sent none
 * for its heartbeat_timeout_ms (counted from its start until the first one)
 * is alive but stuck: it is logged as CHILD_HUNG name= pid= silent_ms=
 * timeout_ms=, sent SIGTERM, and HANG_TERM_GRACE_MS later SIGKILL (logged as
 * SIGNAL sig=KILL reason=hang_timeout). Its death then takes the normal path
 * above: CHILD_EXITED, then a CHILD_RESTART with backoff. A failing sensor
 * read is reported by the sensor and the hub, never here, so an unplugged
 * sensor is not restarted. Hangs are not checked while stopping.
 *
 * Fds: a child gets only fds 0-2 and its heartbeat socket on fd 3. Every fd
 * the supervisor opens is close-on-exec, and before each exec the child marks
 * every fd above 3 close-on-exec too, so fds the supervisor itself inherited
 * without the flag are not passed on, and restarts leak none.
 *
 * Status: every --status-ms (default STATUS_INTERVAL_MS, one hour), counted
 * from START, one HEARTBEAT line gives the state of the system. Every field is
 * always present, in this order, as space-separated key=value integers:
 *
 *   uptime_s=N
 *   then for each child (hub, light_proc, soil_proc):
 *     <name>.alive=0|1 <name>.pid=N <name>.rss_kb=N <name>.restarts=N
 *   readings=N seq_gaps=N seq_missed=N
 *
 * A dead child has pid=0 and rss_kb=-1; rss_kb is VmRSS from
 * /proc/<pid>/status (-1 if it cannot be read). restarts counts the restarts
 * scheduled since START. readings/seq_gaps/seq_missed are the hub's totals,
 * sent in its heartbeats (see sock_heartbeat_stats()) and summed across hub
 * restarts; what a dying hub counted after its last heartbeat (< 2 s) is lost.
 * If the loop falls behind, missed lines are skipped, not logged in a burst.
 * tools/status_log.py parses and checks these lines.
 *
 * Exit codes:
 *   0  clean exit (SIGTERM/SIGINT, every child stopped when asked)
 *   1  runtime failure (a child could not be started or had to be killed)
 *   2  usage error
 */

#define EXIT_OK      0
#define EXIT_RUNTIME 1
#define EXIT_USAGE   2

#define HUB_SOCKET           "hub.sock"
#define HEARTBEAT_TIMEOUT_MS 10000L /* design doc: hang timeout */
#define HUB_READY_TIMEOUT_MS 10000L
#define HUB_POLL_MS          10L
#define STOP_TIMEOUT_MS      10000L
#define RESTART_MIN_MS       1000L  /* delay before the first restart */
#define RESTART_MAX_MS       60000L /* cap on the doubling delay */
#define RESTART_RESET_MS     60000L /* uptime after which failures reset */
#define HEARTBEAT_CHECK_MS   1000L  /* heartbeats are drained this often */
#define HANG_TERM_GRACE_MS   2000L  /* SIGTERM to SIGKILL for a hung child */
#define STATUS_INTERVAL_MS   3600000L /* default --status-ms: hourly */
#define STATUS_MIN_MS        1000L

#define HB_CHILD_FD  3 /* the child's heartbeat socket, as in HB_FD_ARG */
#define HB_FD_ARG    "--heartbeat-fd=3"

#define CHILD_ARGV_MAX 8

struct child {
    const char *name;
    const char *path;           /* relative to the supervisor's own directory */
    char *argv[CHILD_ARGV_MAX]; /* argv[0] first, NULL-terminated */
    long heartbeat_timeout_ms;  /* hang timeout; 0: not monitored */
    pid_t pid;                  /* 0: not running */
    int hb_fd;                  /* our end of its heartbeat socket; -1: none */
    int64_t last_hb_ms;         /* mono_ms() of its start or last heartbeat */
    int64_t kill_at_ms;         /* hung: SIGKILL due at this mono_ms(); 0: not hung */
    unsigned restarts;          /* total restarts scheduled */
    unsigned failures;          /* consecutive deaths; drives the delay */
    int64_t started_ms;         /* mono_ms() of the last successful start */
    int64_t restart_at_ms;      /* mono_ms() of the pending restart; 0: none */
};

static char backend_arg[32] = "--backend=real"; /* set from --backend */

/* In start order. */
enum { CHILD_HUB, CHILD_LIGHT, CHILD_SOIL, CHILD_COUNT };
static struct child children[CHILD_COUNT] = {
    [CHILD_HUB] = {
        .name = "hub", .path = "hub",
        .argv = { "hub", "--socket=" HUB_SOCKET, HB_FD_ARG, NULL },
        .heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS, .hb_fd = -1,
    },
    [CHILD_LIGHT] = {
        .name = "light_proc", .path = "light_proc",
        .argv = { "light_proc", "--socket=" HUB_SOCKET, backend_arg, HB_FD_ARG, NULL },
        .heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS, .hb_fd = -1,
    },
    [CHILD_SOIL] = {
        .name = "soil_proc", .path = "soil_proc",
        .argv = { "soil_proc", "--socket=" HUB_SOCKET, backend_arg, HB_FD_ARG, NULL },
        .heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS, .hb_fd = -1,
    },
};

static sigset_t handled;   /* SIGTERM, SIGINT, SIGCHLD: blocked, taken by next_signal() */
static sigset_t orig_mask; /* restored in children */
static int stop_signal;    /* SIGTERM or SIGINT once received */
static bool stopping;      /* stopping children: do not restart them */

static int64_t status_ms = STATUS_INTERVAL_MS; /* from --status-ms */
static int64_t status_at_ms;     /* mono_ms() of the next status line */
static int64_t started_at_ms;    /* mono_ms() at START */
static struct sock_hub_stats hub_cur;  /* the running hub's last reported totals */
static struct sock_hub_stats hub_base; /* totals of hubs that have died */

static void usage(FILE *out)
{
    fprintf(out, "usage: supervisor [--backend=real|fake] [--status-ms=N]"
                 "  (defaults: real, %ld)\n", STATUS_INTERVAL_MS);
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    /* CLOCK_MONOTONIC cannot fail with a valid pointer. */
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Log one reaped child: code=N if it exited, sig=NAME if a signal killed it. */
static void log_child_exit(const char *name, pid_t pid, int status)
{
    if (WIFEXITED(status)) {
        log_event(WEXITSTATUS(status) == 0 ? LOG_LEVEL_INFO : LOG_LEVEL_WARN, EV_CHILD_EXITED,
                  "name=%s pid=%ld code=%d", name, (long)pid, WEXITSTATUS(status));
        return;
    }
    int sig = WTERMSIG(status);
    const char *sname = sigabbrev_np(sig);
    char num[16];
    if (sname == NULL) {
        snprintf(num, sizeof num, "%d", sig);
        sname = num;
    }
    log_warn(EV_CHILD_EXITED, "name=%s pid=%ld sig=%s%s", name, (long)pid, sname,
             WCOREDUMP(status) ? " core=1" : "");
}

/*
 * Schedule a restart of a dead child, with a delay of RESTART_MIN_MS doubled
 * for each consecutive earlier failure, capped at RESTART_MAX_MS.
 */
static void schedule_restart(struct child *c)
{
    int64_t now = mono_ms();
    if (c->started_ms != 0 && now - c->started_ms >= RESTART_RESET_MS)
        c->failures = 0;
    int64_t delay = RESTART_MIN_MS;
    for (unsigned i = 0; i < c->failures && delay < RESTART_MAX_MS; i++)
        delay *= 2;
    if (delay > RESTART_MAX_MS)
        delay = RESTART_MAX_MS;
    c->failures++;
    c->restarts++;
    c->restart_at_ms = now + delay;
    log_warn(EV_CHILD_RESTART, "name=%s attempt=%u delay_ms=%lld",
             c->name, c->failures, (long long)delay);
}

/* Close a child's heartbeat socket, so none leaks across restarts. */
static void close_hb(struct child *c)
{
    if (c->hb_fd >= 0) {
        (void)sock_close(c->hb_fd); /* logs its own error; released either way */
        c->hb_fd = -1;
    }
    c->kill_at_ms = 0;
}

/*
 * Reap every child that has exited. SIGCHLDs coalesce, so one signal may stand
 * for several deaths; waitpid(-1) also collects any child the table does not
 * know, so no zombie is left behind.
 */
static void reap_children(void)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid == 0 || (pid < 0 && errno == ECHILD))
            return; /* none left to reap */
        if (pid < 0) {
            log_error(EV_SYSCALL_FAIL, "op=waitpid err=%s", strerror(errno));
            return;
        }
        struct child *c = NULL;
        for (int i = 0; i < CHILD_COUNT; i++) {
            if (children[i].pid == pid) {
                c = &children[i];
                c->pid = 0;
                close_hb(c);
                if (i == CHILD_HUB) { /* a new hub counts from 0 */
                    hub_base.readings += hub_cur.readings;
                    hub_base.seq_gaps += hub_cur.seq_gaps;
                    hub_base.seq_missed += hub_cur.seq_missed;
                    hub_cur = (struct sock_hub_stats){ 0 };
                }
                break;
            }
        }
        log_child_exit(c != NULL ? c->name : "unknown", pid, status);
        if (c != NULL && !stopping)
            schedule_restart(c);
    }
}

/*
 * Sleep until a handled signal arrives, or for timeout_ms (-1: no limit), and
 * act on it: reap children, or record the stop request. Returns 0 or -errno.
 */
static int next_signal(int64_t timeout_ms)
{
    int sig;
    if (timeout_ms < 0) {
        sig = sigwaitinfo(&handled, NULL);
    } else {
        struct timespec ts = { .tv_sec = timeout_ms / 1000,
                               .tv_nsec = (timeout_ms % 1000) * 1000000 };
        sig = sigtimedwait(&handled, NULL, &ts);
    }
    if (sig < 0) {
        if (errno == EAGAIN || errno == EINTR)
            return 0;
        int err = errno;
        log_error(EV_SYSCALL_FAIL, "op=sigwait err=%s", strerror(err));
        return -err;
    }
    if (sig == SIGCHLD) {
        reap_children();
    } else if (stop_signal == 0) {
        stop_signal = sig;
        log_info(EV_SIGNAL, "sig=%s", sig == SIGTERM ? "TERM" : "INT");
        stopping = true; /* a death from now on is not restarted */
        for (int i = 0; i < CHILD_COUNT; i++)
            children[i].restart_at_ms = 0;
    }
    return 0;
}

/* Directory holding the supervisor's own binary. Returns 0 or -errno. */
static int own_dir(char *buf, size_t size)
{
    ssize_t n = readlink("/proc/self/exe", buf, size);
    if (n < 0)
        return -errno;
    if ((size_t)n >= size)
        return -ENAMETOOLONG;
    buf[n] = '\0';
    char *slash = strrchr(buf, '/');
    if (slash == NULL)
        return -EINVAL;
    *slash = '\0';
    return 0;
}

/*
 * Fork and exec one child. The child reports a failed exec through a
 * close-on-exec pipe; a successful exec closes it, which we read as EOF.
 * Returns 0 or -errno, already logged.
 */
static int start_child(struct child *c, const char *dir)
{
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", dir, c->path);
    if (n < 0 || (size_t)n >= sizeof path) {
        log_error(EV_SYSCALL_FAIL, "op=exec name=%s err=%s", c->name, strerror(ENAMETOOLONG));
        return -ENAMETOOLONG;
    }

    /* Heartbeat socket first, so the exec-status pipe rarely lands on fd 3. */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) < 0) {
        int err = errno;
        log_error(EV_SYSCALL_FAIL, "op=socketpair name=%s err=%s", c->name, strerror(err));
        return -err;
    }

    /* For the child's fallback below; sysconf is not async-signal-safe. */
    long open_max = sysconf(_SC_OPEN_MAX);
    if (open_max < 0)
        open_max = 1024; /* indeterminate: the usual default soft limit */

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        int err = errno;
        log_error(EV_SYSCALL_FAIL, "op=pipe2 name=%s err=%s", c->name, strerror(err));
        (void)sock_close(sv[0]);
        (void)sock_close(sv[1]);
        return -err;
    }

    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        log_error(EV_SYSCALL_FAIL, "op=fork name=%s err=%s", c->name, strerror(err));
        (void)sock_close(pfd[0]);
        (void)sock_close(pfd[1]);
        (void)sock_close(sv[0]);
        (void)sock_close(sv[1]);
        return -err;
    }
    if (pid == 0) {
        /* Move the exec-status pipe off HB_CHILD_FD if it is there, then
         * put the heartbeat end on it without CLOEXEC. */
        int err = 0;
        /* Own process group: a terminal's SIGINT goes to the supervisor
         * only. SIGTERM if the supervisor dies, unless it already has. */
        if (setpgid(0, 0) < 0 || prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
            err = errno;
        else if (getppid() != parent)
            err = ESRCH;
        if (err == 0 && pfd[1] == HB_CHILD_FD) {
            int moved = fcntl(pfd[1], F_DUPFD_CLOEXEC, HB_CHILD_FD + 1);
            if (moved < 0)
                err = errno;
            else
                pfd[1] = moved; /* fd 3 itself is replaced by dup2 below */
        }
        if (err == 0 && (sv[1] == HB_CHILD_FD ? fcntl(sv[1], F_SETFD, 0)
                                              : dup2(sv[1], HB_CHILD_FD)) < 0)
            err = errno;
        /* Everything above fd 3, inherited fds included, closes on exec;
         * pfd[1] must stay open until then, so mark rather than close. */
        if (err == 0 && close_range(HB_CHILD_FD + 1, ~0U, CLOSE_RANGE_CLOEXEC) < 0) {
            if (errno != ENOSYS && errno != EINVAL) {
                err = errno;
            } else { /* kernel < 5.11: one fd at a time */
                for (long fd = HB_CHILD_FD + 1; err == 0 && fd < open_max; fd++)
                    if (fcntl((int)fd, F_SETFD, FD_CLOEXEC) < 0 && errno != EBADF)
                        err = errno;
            }
        }
        if (err == 0 && sigprocmask(SIG_SETMASK, &orig_mask, NULL) == 0)
            execv(path, c->argv);
        if (err == 0)
            err = errno;
        /* If this write fails too, the parent still sees us exit 127. */
        ssize_t w = write(pfd[1], &err, sizeof err);
        (void)w;
        _exit(127);
    }
    c->pid = pid;
    c->hb_fd = sv[0];
    (void)sock_close(sv[1]);
    (void)sock_close(pfd[1]);

    int child_err = 0;
    ssize_t got;
    do {
        got = read(pfd[0], &child_err, sizeof child_err);
    } while (got < 0 && errno == EINTR);
    int read_err = errno;
    (void)sock_close(pfd[0]);

    if (got != 0) {
        int err = got == (ssize_t)sizeof child_err ? child_err : got < 0 ? read_err : EIO;
        log_error(EV_SYSCALL_FAIL, "op=exec name=%s path=%s err=%s",
                  c->name, path, strerror(err));
        return -err; /* the caller's stop_children() reaps it */
    }
    c->started_ms = mono_ms();
    c->last_hb_ms = c->started_ms; /* the first heartbeat is due within the timeout */
    log_info(EV_CHILD_STARTED, "name=%s pid=%ld", c->name, (long)pid);
    return 0;
}

/*
 * Wait until the hub accepts connections. The caller removed any old socket
 * file, so one that appears now is this hub's. Returns 0 when ready or when
 * asked to stop, else -errno, already logged.
 */
static int wait_hub_ready(void)
{
    int64_t deadline = mono_ms() + HUB_READY_TIMEOUT_MS;
    while (stop_signal == 0) {
        if (children[CHILD_HUB].pid == 0) {
            log_error(EV_SYSCALL_FAIL, "op=wait_hub err=hub exited during startup");
            return -ECHILD;
        }
        /* The file exists slightly before the hub listens, so also connect. */
        if (access(HUB_SOCKET, F_OK) == 0) {
            int fd = sock_connect(HUB_SOCKET);
            if (fd >= 0) {
                (void)sock_close(fd);
                return 0;
            }
        }
        if (mono_ms() >= deadline) {
            log_error(EV_SYSCALL_FAIL, "op=wait_hub socket=%s err=%s",
                      HUB_SOCKET, strerror(ETIMEDOUT));
            return -ETIMEDOUT;
        }
        int rc = next_signal(HUB_POLL_MS);
        if (rc < 0)
            return rc;
    }
    return 0;
}

static int start_all(const char *dir)
{
    if (unlink(HUB_SOCKET) < 0 && errno != ENOENT) {
        int err = errno;
        log_error(EV_SYSCALL_FAIL, "op=unlink socket=%s err=%s", HUB_SOCKET, strerror(err));
        return -err;
    }
    for (int i = 0; i < CHILD_COUNT && stop_signal == 0; i++) {
        int rc = start_child(&children[i], dir);
        if (rc == 0 && i == CHILD_HUB)
            rc = wait_hub_ready();
        if (rc < 0)
            return rc;
    }
    return 0;
}

/* ms until the next thing to do: a pending restart or hang SIGKILL, or the
 * status line (0 if overdue), and at most HEARTBEAT_CHECK_MS, the heartbeat
 * check interval. */
static int64_t next_wait(void)
{
    int64_t wait = HEARTBEAT_CHECK_MS, now = mono_ms();
    if (status_at_ms - now < wait)
        wait = status_at_ms > now ? status_at_ms - now : 0;
    for (int i = 0; i < CHILD_COUNT; i++) {
        const int64_t ats[] = { children[i].restart_at_ms, children[i].kill_at_ms };
        for (size_t k = 0; k < sizeof ats / sizeof ats[0]; k++) {
            if (ats[k] == 0)
                continue;
            int64_t left = ats[k] > now ? ats[k] - now : 0;
            if (left < wait)
                wait = left;
        }
    }
    return wait;
}

/* Read every heartbeat queued on c's socket; true if there was any. The
 * hub's carry its totals, of which the latest are kept. */
static bool drain_heartbeats(struct child *c)
{
    bool got = false;
    for (;;) {
        unsigned char buf[64];
        ssize_t n = recv(c->hb_fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n >= 0) {
            got = true;
            if (c == &children[CHILD_HUB] && n == (ssize_t)SOCK_HUB_BEAT_SIZE)
                memcpy(&hub_cur, buf + 1, sizeof hub_cur);
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            log_error(EV_SYSCALL_FAIL, "op=recv name=%s fd=%d err=%s",
                      c->name, c->hb_fd, strerror(errno));
        return got;
    }
}

static void signal_child(const struct child *c, int sig)
{
    /* pid is cleared only when reaped, so it cannot have been reused. */
    if (kill(c->pid, sig) < 0)
        log_error(EV_SYSCALL_FAIL, "op=kill name=%s pid=%ld sig=%d err=%s",
                  c->name, (long)c->pid, sig, strerror(errno));
}

/*
 * Detect hung children: alive (not reaped) but silent for their heartbeat
 * timeout. A hung child gets SIGTERM, then SIGKILL after HANG_TERM_GRACE_MS;
 * its death is reaped and restarted like any other. Only heartbeats count:
 * sensor errors and hub state are reported elsewhere and never get here.
 */
static void check_hangs(void)
{
    int64_t now = mono_ms();
    for (int i = 0; i < CHILD_COUNT; i++) {
        struct child *c = &children[i];
        if (c->pid == 0 || c->hb_fd < 0 || c->heartbeat_timeout_ms <= 0)
            continue;
        if (c->kill_at_ms != 0) {
            if (now >= c->kill_at_ms) {
                log_error(EV_SIGNAL, "name=%s pid=%ld sig=KILL reason=hang_timeout",
                          c->name, (long)c->pid);
                signal_child(c, SIGKILL);
                c->kill_at_ms = INT64_MAX; /* sent; wait for the reap */
            }
            continue;
        }
        if (drain_heartbeats(c))
            c->last_hb_ms = now;
        int64_t silent = now - c->last_hb_ms;
        if (silent > c->heartbeat_timeout_ms) {
            log_warn(EV_CHILD_HUNG, "name=%s pid=%ld silent_ms=%lld timeout_ms=%ld",
                     c->name, (long)c->pid, (long long)silent, c->heartbeat_timeout_ms);
            signal_child(c, SIGTERM);
            c->kill_at_ms = now + HANG_TERM_GRACE_MS;
        }
    }
}

/*
 * Restart every child whose restart is due. A failed restart is not fatal: a
 * failed exec is reaped as an exit 127 and rescheduled there; a failed
 * pipe2/fork left no child, so it is rescheduled here.
 */
static void run_restarts(const char *dir)
{
    int64_t now = mono_ms();
    for (int i = 0; i < CHILD_COUNT && stop_signal == 0; i++) {
        struct child *c = &children[i];
        if (c->restart_at_ms == 0 || now < c->restart_at_ms)
            continue;
        c->restart_at_ms = 0;
        if (start_child(c, dir) < 0 && c->pid == 0)
            schedule_restart(c);
    }
}

/* VmRSS of pid in kB, from /proc/<pid>/status; -1 if it cannot be read.
 * A missing file only means the child just died, so that is not logged. */
static long read_rss_kb(pid_t pid)
{
    char path[48];
    snprintf(path, sizeof path, "/proc/%ld/status", (long)pid);
    FILE *f = fopen(path, "re"); /* close-on-exec: no leak into children */
    if (f == NULL) {
        if (errno != ENOENT && errno != ESRCH)
            log_warn(EV_SYSCALL_FAIL, "op=read_status pid=%ld err=%s",
                     (long)pid, strerror(errno));
        return -1;
    }
    long kb = -1;
    char line[128];
    while (fgets(line, sizeof line, f) != NULL) {
        if (sscanf(line, "VmRSS: %ld kB", &kb) == 1)
            break;
        kb = -1;
    }
    bool rerr = ferror(f);
    if (fclose(f) != 0 || rerr)
        log_warn(EV_SYSCALL_FAIL, "op=read_status pid=%ld err=%s", (long)pid,
                 rerr ? "read failed" : strerror(errno));
    else if (kb < 0)
        log_warn(EV_SYSCALL_FAIL, "op=read_status pid=%ld err=no VmRSS", (long)pid);
    return kb;
}

/* Log the status line (see the top of this file) if it is due. */
static void log_status(void)
{
    int64_t now = mono_ms();
    if (now < status_at_ms)
        return;
    /* Next one on the grid from START, skipping any missed ones. */
    status_at_ms += ((now - status_at_ms) / status_ms + 1) * status_ms;

    char kids[CHILD_COUNT][128];
    for (int i = 0; i < CHILD_COUNT; i++) {
        const struct child *c = &children[i];
        long rss = c->pid != 0 ? read_rss_kb(c->pid) : -1;
        snprintf(kids[i], sizeof kids[i], "%s.alive=%d %s.pid=%ld %s.rss_kb=%ld %s.restarts=%u",
                 c->name, c->pid != 0, c->name, (long)c->pid, c->name, rss, c->name,
                 c->restarts);
    }
    _Static_assert(CHILD_COUNT == 3, "status line format lists three children");
    log_info(EV_HEARTBEAT, "uptime_s=%lld %s %s %s readings=%llu seq_gaps=%llu seq_missed=%llu",
             (long long)((now - started_at_ms) / 1000), kids[0], kids[1], kids[2],
             (unsigned long long)(hub_base.readings + hub_cur.readings),
             (unsigned long long)(hub_base.seq_gaps + hub_cur.seq_gaps),
             (unsigned long long)(hub_base.seq_missed + hub_cur.seq_missed));
}

static bool any_running(int first, int last)
{
    for (int i = first; i <= last; i++)
        if (children[i].pid != 0)
            return true;
    return false;
}

static void signal_children(int first, int last, int sig)
{
    for (int i = first; i <= last; i++) {
        struct child *c = &children[i];
        /* pid is cleared only when reaped, so it cannot have been reused. */
        if (c->pid != 0 && kill(c->pid, sig) < 0)
            log_error(EV_SYSCALL_FAIL, "op=kill name=%s pid=%ld sig=%d err=%s",
                      c->name, (long)c->pid, sig, strerror(errno));
    }
}

/* Stop children[first..last] and wait for them. Returns 0, or -1 if any had
 * to be killed or could not be waited for. */
static int stop_children(int first, int last)
{
    int result = 0;
    const int sigs[] = { SIGTERM, SIGKILL };
    for (size_t s = 0; s < sizeof sigs / sizeof sigs[0]; s++) {
        if (!any_running(first, last))
            break;
        if (sigs[s] == SIGKILL) {
            result = -1;
            for (int i = first; i <= last; i++)
                if (children[i].pid != 0)
                    log_error(EV_SIGNAL, "name=%s pid=%ld sig=KILL reason=stop_timeout",
                              children[i].name, (long)children[i].pid);
        }
        signal_children(first, last, sigs[s]);
        int64_t deadline = mono_ms() + STOP_TIMEOUT_MS;
        while (any_running(first, last)) {
            int64_t left = deadline - mono_ms();
            if (left <= 0 || next_signal(left) < 0)
                break;
        }
    }
    return any_running(first, last) ? -1 : result;
}

static int setup_signals(void)
{
    /* An inherited SIG_IGN would make the kernel reap children itself. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGCHLD, &sa, NULL) < 0)
        return -errno;

    sigemptyset(&handled);
    sigaddset(&handled, SIGTERM);
    sigaddset(&handled, SIGINT);
    sigaddset(&handled, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &handled, &orig_mask) < 0)
        return -errno;
    return 0;
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "backend", required_argument, NULL, 'b' },
        { "status-ms", required_argument, NULL, 's' },
        { "help",    no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    const char *backend = "real";

    int opt;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 'b':
            backend = optarg;
            break;
        case 's': {
            char *end;
            errno = 0;
            long long v = strtoll(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || v < STATUS_MIN_MS ||
                v > INT64_MAX / 4) {
                fprintf(stderr, "supervisor: invalid --status-ms value '%s' (min %ld)\n",
                        optarg, STATUS_MIN_MS);
                usage(stderr);
                return EXIT_USAGE;
            }
            status_ms = v;
            break;
        }
        case 'h':
            usage(stdout);
            return EXIT_OK;
        default: /* getopt_long already printed the reason */
            usage(stderr);
            return EXIT_USAGE;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "supervisor: unexpected argument '%s'\n", argv[optind]);
        usage(stderr);
        return EXIT_USAGE;
    }
    if (strcmp(backend, "real") != 0 && strcmp(backend, "fake") != 0) {
        fprintf(stderr, "supervisor: invalid --backend value '%s'\n", backend);
        usage(stderr);
        return EXIT_USAGE;
    }
    snprintf(backend_arg, sizeof backend_arg, "--backend=%s", backend);

    if (log_open(NULL, "supervisor") < 0)
        return EXIT_RUNTIME;

    int rc = setup_signals();
    if (rc < 0) {
        log_error(EV_SYSCALL_FAIL, "op=setup_signals err=%s", strerror(-rc));
        return EXIT_RUNTIME;
    }
    char dir[PATH_MAX];
    rc = own_dir(dir, sizeof dir);
    if (rc < 0) {
        log_error(EV_SYSCALL_FAIL, "op=readlink path=/proc/self/exe err=%s", strerror(-rc));
        return EXIT_RUNTIME;
    }
    log_info(EV_START, "children=%d backend=%s bindir=%s status_ms=%lld", CHILD_COUNT,
             backend, dir, (long long)status_ms);
    started_at_ms = mono_ms();
    status_at_ms = started_at_ms + status_ms;

    int exit_code = EXIT_OK;
    rc = start_all(dir);
    while (rc == 0 && stop_signal == 0) {
        rc = next_signal(next_wait());
        if (rc == 0 && stop_signal == 0) {
            check_hangs();
            run_restarts(dir);
            log_status();
        }
    }
    if (rc < 0)
        exit_code = EXIT_RUNTIME;

    stopping = true;

    /* Sensors first, so the hub is still there for their last readings. */
    if (stop_children(CHILD_LIGHT, CHILD_SOIL) < 0)
        exit_code = EXIT_RUNTIME;
    if (stop_children(CHILD_HUB, CHILD_HUB) < 0)
        exit_code = EXIT_RUNTIME;
    for (int i = 0; i < CHILD_COUNT; i++)
        close_hb(&children[i]); /* any not yet reaped */
    log_event(exit_code == EXIT_OK ? LOG_LEVEL_INFO : LOG_LEVEL_WARN, EV_SYSTEM_STOPPED,
              "sig=%s code=%d",
              stop_signal == SIGTERM ? "TERM" : stop_signal == SIGINT ? "INT" : "none",
              exit_code);
    if (exit_code == EXIT_OK)
        log_info(EV_STOP, NULL);
    return exit_code;
}
