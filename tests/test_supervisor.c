#define _XOPEN_SOURCE 700 /* realpath, mkdtemp */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Acceptance tests for the supervisor.
 *
 * Startup (both runs): `supervisor --backend=fake` must log CHILD_STARTED with
 * a name and pid for the hub, then light_proc and soil_proc; all three must be
 * its children, and both sensors must reach the hub.
 *
 * Clean shutdown: on SIGTERM every child must exit 0 (CHILD_EXITED code=0),
 * the hub last, then the supervisor, which logs SYSTEM_STOPPED sig=TERM code=0
 * then STOP, leaving no process or socket behind.
 *
 * Ctrl+C: SIGINT to the supervisor's whole process group, as a terminal sends
 * it, must reach only the supervisor: each sensor must exit on the SIGTERM it
 * forwards (SENSOR_EXIT ... sig=TERM), the sensors before the hub, all with
 * code=0 and none restarted; then SYSTEM_STOPPED sig=INT code=0 and STOP. No
 * child process or process group may remain, and the CSV must be complete:
 * header first, every row whole (6 fields, '\n'-terminated), and for each
 * sensor exactly seqs 0..N-1, where N is the readings= its STOP line reports.
 *
 * Child deaths: kill -9 on each child in turn must produce CHILD_EXITED with
 * its name, pid and sig=KILL, and the child must already be reaped: a zombie
 * still answers kill(pid, 0), a reaped child gives ESRCH. The supervisor keeps
 * running and restarts each one: CHILD_RESTART attempt=1 delay_ms=1000, then
 * CHILD_STARTED with a new pid that is again its child. Afterwards all three
 * restarted children stop cleanly.
 *
 * Fd hygiene: the supervisor is started holding an fd without close-on-exec
 * (leak-marker). No child may hold it, and after 5 restarts of every child
 * (kill -9; sensors, then the hub) each child's /proc/<pid>/fd count, and the
 * supervisor's, must equal its count after the first start.
 *
 * Crash loop: with a light_proc that crashes on every start, the supervisor
 * restarts it with attempt=1,2,3 and delay_ms=1000,2000,4000, and the starts
 * are at least that far apart, at increasing intervals. The other children
 * are never restarted, and the supervisor still stops cleanly.
 *
 * Hang: kill -STOP on light_proc, then on the hub. Each must be logged as
 * CHILD_HUNG within the 10s heartbeat timeout plus one check interval (with
 * silent_ms >= 10000), SIGKILLed (SIGNAL sig=KILL reason=hang_timeout) at
 * least the 2s grace later, reaped as sig=KILL and restarted through the
 * normal backoff path as a new child. Nothing else is restarted meanwhile:
 * in particular the sensors survive the hub's hang, because their supervisor
 * heartbeats do not depend on the hub.
 *
 * Unplugged sensor: light_proc runs with --unplug-file. Creating the file
 * mid-run makes its reads fail for longer than the hang timeout plus grace;
 * that must log SENSOR_FAULT exactly once and no CHILD_HUNG, CHILD_EXITED or
 * CHILD_RESTART. Removing the file logs SENSOR_OK from the same pid.
 *
 * Status line: with --status-ms=1000, the supervisor logs HEARTBEAT every
 * second. Every key must be there, in order, with an integer value; live
 * children show their pid and a positive RSS. Killing a sensor bumps its
 * restarts and changes its pid; killing the hub does too, and the hub's
 * reading totals never go down across its restart.
 */

#define CHILDREN 3

static const char *const names[CHILDREN] = { "hub", "light_proc", "soil_proc" };
static char tmpdir[] = "/tmp/test_supervisor-XXXXXX";

/* The hub's default CSV directory, whose parents must exist. */
static const char *const dirs[] = { "docs", "docs/evidence", "docs/evidence/readings" };

static long parent_of(long pid)
{
    char path[64], line[256];
    assert(snprintf(path, sizeof path, "/proc/%ld/status", pid) < (int)sizeof path);
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    long ppid = -1;
    while (ppid < 0 && fgets(line, sizeof line, f) != NULL)
        (void)sscanf(line, "PPid: %ld", &ppid);
    assert(fclose(f) == 0);
    return ppid;
}

static void remove_csvs(void)
{
    DIR *d = opendir(dirs[2]);
    assert(d != NULL);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char path[512];
        assert(snprintf(path, sizeof path, "%s/%s", dirs[2], e->d_name) < (int)sizeof path);
        assert(unlink(path) == 0);
    }
    assert(closedir(d) == 0);
}

static char prog[512]; /* absolute path of the supervisor */
static const char *sup_extra_arg; /* one more supervisor argument, or NULL */
static char bindir[512]; /* directory holding prog and the real children */

static long long mono_ms(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Read lines from err until one contains want (echoing them); returns it in
 * line. */
static void read_until(FILE *err, const char *want, char *line, size_t size)
{
    do {
        assert(fgets(line, (int)size, err) != NULL); /* supervisor must not exit */
        fputs(line, stderr);
    } while (strstr(line, want) == NULL);
}

/* Start the supervisor at path in tmpdir; its stderr is returned. */
static pid_t spawn_supervisor(const char *path, FILE **err)
{
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t parent = getpid();
    pid_t sup = fork();
    assert(sup >= 0);
    if (sup == 0) {
        /* If a failed assert kills the test, stop the supervisor too, rather
         * than leave it restarting children and holding the output open. */
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent)
            _exit(127);
        /* Own group, so a test can signal it as a terminal's Ctrl+C does. */
        if (setpgid(0, 0) < 0)
            _exit(127);
        if (dup2(pfd[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execl(path, "supervisor", "--backend=fake", sup_extra_arg, (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err = fdopen(pfd[0], "r");
    assert(*err != NULL);
    return sup;
}

/* Start the supervisor at path in tmpdir and wait until the system is up. Its
 * stderr, shared with its children, is returned in *err and the children's
 * pids, in table order, in pids. */
static pid_t start_system_at(const char *path, FILE **err, long pids[CHILDREN])
{
    pid_t sup = spawn_supervisor(path, err);

    /* Both sensors log START only after connecting to the hub. */
    char line[1024];
    int started = 0, connected = 0;
    while (started < CHILDREN || connected < 2) {
        assert(fgets(line, sizeof line, *err) != NULL); /* must not exit */
        fputs(line, stderr);
        assert(strstr(line, "] CHILD_EXITED ") == NULL);
        const char *ev = strstr(line, "] CHILD_STARTED ");
        if (ev != NULL) {
            char name[32];
            assert(started < CHILDREN);
            assert(sscanf(ev, "] CHILD_STARTED name=%31s pid=%ld", name, &pids[started]) == 2);
            assert(strcmp(name, names[started]) == 0); /* hub first */
            started++;
        }
        if (strstr(line, "_proc[") != NULL && strstr(line, "] START ") != NULL)
            connected++;
    }
    for (int i = 0; i < CHILDREN; i++)
        assert(parent_of(pids[i]) == (long)sup);
    return sup;
}

static pid_t start_system(FILE **err, long pids[CHILDREN])
{
    return start_system_at(prog, err, pids);
}

/* SIGTERM the supervisor and read its output to EOF (all processes gone).
 * Returns the number of CHILD_EXITED lines; each must say code=0, and the
 * hub's, if any, must come last. */
static int stop_system(pid_t sup, FILE *err)
{
    assert(kill(sup, SIGTERM) == 0);
    char line[1024];
    int exited = 0, stopped = 0, system_stopped = 0;
    bool hub_exited = false;
    while (fgets(line, sizeof line, err) != NULL) {
        fputs(line, stderr);
        const char *ev = strstr(line, "] CHILD_EXITED ");
        if (ev != NULL) {
            char name[32];
            long pid;
            int code;
            assert(sscanf(ev, "] CHILD_EXITED name=%31s pid=%ld code=%d", name, &pid, &code) == 3);
            assert(code == 0);
            assert(!hub_exited); /* hub last */
            hub_exited = strcmp(name, "hub") == 0;
            exited++;
        }
        if (strstr(line, " supervisor[") != NULL &&
            strstr(line, "] SYSTEM_STOPPED sig=TERM code=0") != NULL) {
            assert(stopped == 0); /* before STOP */
            system_stopped++;
        }
        if (strstr(line, " supervisor[") != NULL && strstr(line, "] STOP") != NULL)
            stopped++;
    }
    assert(fclose(err) == 0);
    assert(system_stopped == 1);
    assert(stopped == 1);
    assert(exited == 0 || hub_exited);

    int status;
    assert(waitpid(sup, &status, 0) == sup);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return exited;
}

static void test_clean_shutdown(void)
{
    /* A stale socket file must not be taken for a running hub. */
    FILE *stale = fopen("hub.sock", "w");
    assert(stale != NULL && fclose(stale) == 0);

    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    assert(stop_system(sup, err) == CHILDREN);
    for (int i = 0; i < CHILDREN; i++)
        assert(kill((pid_t)pids[i], 0) < 0 && errno == ESRCH);
    assert(access("hub.sock", F_OK) != 0); /* the hub removed it */
}

/* Check one CSV: header, whole rows; count each sensor's rows into rows[]
 * (0: light, 1: soil) and mark their seqs in seen[][]. */
#define CSV_MAX_SEQ 4096
static void check_csv(const char *path, long rows[2], bool seen[2][CSV_MAX_SEQ])
{
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    assert(fgets(line, sizeof line, f) != NULL);
    assert(strcmp(line, "wall_time,mono_ns,sensor,seq,value,flags\n") == 0);
    while (fgets(line, sizeof line, f) != NULL) {
        size_t len = strlen(line);
        assert(len > 0 && line[len - 1] == '\n'); /* whole row, last one too */
        int commas = 0;
        for (size_t i = 0; i < len; i++)
            commas += line[i] == ',';
        assert(commas == 5);
        char sensor[16];
        unsigned long seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%lu,", sensor, &seq) == 2);
        int k = strcmp(sensor, "light") == 0 ? 0 : strcmp(sensor, "soil") == 0 ? 1 : -1;
        assert(k >= 0 && seq < CSV_MAX_SEQ);
        assert(!seen[k][seq]); /* no duplicates */
        seen[k][seq] = true;
        rows[k]++;
    }
    assert(!ferror(f) && fclose(f) == 0);
}

static void test_ctrl_c(void)
{
    remove_csvs(); /* only this run's readings */
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    struct timespec run = { .tv_sec = 3 }; /* a few readings from each sensor */
    while (nanosleep(&run, &run) < 0)
        assert(errno == EINTR);

    assert(kill(-sup, SIGINT) == 0); /* the whole group, as Ctrl+C */
    char line[1024];
    int exited = 0, sensor_term = 0, system_stopped = 0, stopped = 0;
    bool hub_exited = false;
    long readings[2] = { -1, -1 }; /* light, soil: from their STOP lines */
    while (fgets(line, sizeof line, err) != NULL) {
        fputs(line, stderr);
        assert(strstr(line, "] CHILD_RESTART ") == NULL);
        const char *ev = strstr(line, "] CHILD_EXITED ");
        if (ev != NULL) {
            char name[32];
            long pid;
            int code;
            assert(sscanf(ev, "] CHILD_EXITED name=%31s pid=%ld code=%d", name, &pid, &code) == 3);
            assert(code == 0);
            assert(!hub_exited); /* hub last */
            hub_exited = strcmp(name, "hub") == 0;
            exited++;
        }
        bool sensor = strstr(line, "_proc[") != NULL;
        if (sensor && strstr(line, "] SENSOR_EXIT ") != NULL) {
            assert(strstr(line, " sig=TERM ") != NULL); /* forwarded, not the INT */
            sensor_term++;
        }
        ev = strstr(line, "] STOP ");
        if (sensor && ev != NULL) {
            int k = strstr(line, "light_proc[") != NULL ? 0 : 1;
            long lost;
            assert(readings[k] < 0);
            assert(sscanf(ev, "] STOP readings=%ld heartbeats=%*u missed=%*u lost=%ld",
                          &readings[k], &lost) == 2);
            assert(lost == 0);
        }
        if (strstr(line, " supervisor[") != NULL) {
            if (strstr(line, "] SYSTEM_STOPPED sig=INT code=0") != NULL) {
                assert(stopped == 0);
                system_stopped++;
            }
            if (strstr(line, "] STOP") != NULL)
                stopped++;
        }
    }
    assert(fclose(err) == 0);
    assert(exited == CHILDREN && hub_exited && sensor_term == 2);
    assert(system_stopped == 1 && stopped == 1);
    int status;
    assert(waitpid(sup, &status, 0) == sup);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (int i = 0; i < CHILDREN; i++) { /* no child, nor anything in its group */
        assert(kill((pid_t)pids[i], 0) < 0 && errno == ESRCH);
        assert(kill(-(pid_t)pids[i], 0) < 0 && errno == ESRCH);
    }

    /* Complete CSV: every reading each sensor sent, once. */
    static bool seen[2][CSV_MAX_SEQ];
    memset(seen, 0, sizeof seen);
    long rows[2] = { 0, 0 };
    DIR *d = opendir(dirs[2]);
    assert(d != NULL);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char path[512];
        assert(snprintf(path, sizeof path, "%s/%s", dirs[2], e->d_name) < (int)sizeof path);
        check_csv(path, rows, seen);
    }
    assert(closedir(d) == 0);
    for (int k = 0; k < 2; k++) {
        fprintf(stderr, "test_supervisor: ctrl-c %s rows=%ld readings=%ld\n",
                k == 0 ? "light" : "soil", rows[k], readings[k]);
        assert(readings[k] > 0 && readings[k] <= CSV_MAX_SEQ);
        assert(rows[k] == readings[k]);
        for (long q = 0; q < readings[k]; q++)
            assert(seen[k][q]);
    }
}

static void test_kill9_each_child(void)
{
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);

    /* Sensors first, then the hub. */
    const int order[CHILDREN] = { 1, 2, 0 };
    for (int k = 0; k < CHILDREN; k++) {
        int i = order[k];
        assert(kill((pid_t)pids[i], SIGKILL) == 0);

        char want[96], line[1024];
        assert(snprintf(want, sizeof want, "] CHILD_EXITED name=%s pid=%ld sig=KILL\n",
                        names[i], pids[i]) < (int)sizeof want);
        do {
            assert(fgets(line, sizeof line, err) != NULL); /* supervisor must not exit */
            fputs(line, stderr);
        } while (strstr(line, want) == NULL);
        assert(strstr(line, " WARN supervisor[") != NULL);

        /* Logged only after waitpid, so it must be gone, not a zombie. */
        assert(kill((pid_t)pids[i], 0) < 0 && errno == ESRCH);
        assert(waitpid(sup, NULL, WNOHANG) == 0); /* supervisor still running */

        /* Restarted after the first backoff step, as a new child. */
        assert(snprintf(want, sizeof want, "] CHILD_RESTART name=%s attempt=1 delay_ms=1000\n",
                        names[i]) < (int)sizeof want);
        read_until(err, want, line, sizeof line);
        assert(snprintf(want, sizeof want, "] CHILD_STARTED name=%s pid=", names[i])
               < (int)sizeof want);
        read_until(err, want, line, sizeof line);
        long pid;
        assert(sscanf(strstr(line, want) + strlen(want), "%ld", &pid) == 1);
        assert(pid != pids[i]);
        assert(parent_of(pid) == (long)sup);

        /* Up again (a sensor logs START once connected) before the next kill;
         * a sensor whose first connect fails exits and would be restarted. */
        assert(snprintf(want, sizeof want, " %s[%ld] START ", names[i], pid) < (int)sizeof want);
        read_until(err, want, line, sizeof line);
    }

    /* Every restarted child stops cleanly; the restarted hub removes its socket. */
    assert(stop_system(sup, err) == CHILDREN);
    assert(access("hub.sock", F_OK) != 0);
}

#define FD_RESTARTS 5
#define LEAK_MARKER "leak-marker"

/* Number of fds pid holds, from /proc/<pid>/fd. */
static int count_fds(long pid)
{
    char path[64];
    assert(snprintf(path, sizeof path, "/proc/%ld/fd", pid) < (int)sizeof path);
    DIR *d = opendir(path);
    assert(d != NULL);
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    assert(closedir(d) == 0);
    return n;
}

/* Print pid's fds and their targets; true if any target ends in suffix. */
static bool dump_fds(const char *tag, const char *name, long pid, const char *suffix)
{
    char path[64];
    assert(snprintf(path, sizeof path, "/proc/%ld/fd", pid) < (int)sizeof path);
    DIR *d = opendir(path);
    assert(d != NULL);
    bool found = false;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char link[128], target[512];
        assert(snprintf(link, sizeof link, "%s/%s", path, e->d_name) < (int)sizeof link);
        ssize_t n = readlink(link, target, sizeof target - 1);
        if (n < 0) /* opendir's own fd, already closed */
            continue;
        target[n] = '\0';
        fprintf(stderr, "test_supervisor: fds %s %s[%ld] %s -> %s\n",
                tag, name, pid, e->d_name, target);
        size_t tl = (size_t)n, sl = strlen(suffix);
        if (tl >= sl && strcmp(target + tl - sl, suffix) == 0)
            found = true;
    }
    assert(closedir(d) == 0);
    return found;
}

/* pid's fd count once it has stayed the same for 500 ms (sockets to peers
 * that just died or connected settle within that). */
static int stable_fd_count(long pid)
{
    const struct timespec tick = { .tv_sec = 0, .tv_nsec = 100 * 1000000L };
    int last = count_fds(pid), same = 0;
    for (int i = 0; i < 50 && same < 5; i++) {
        assert(nanosleep(&tick, NULL) == 0);
        int n = count_fds(pid);
        same = n == last ? same + 1 : 0;
        last = n;
    }
    assert(same >= 5);
    return last;
}

/*
 * SIGKILL the children in which[0..n), then follow each through CHILD_RESTART
 * attempt=attempt and CHILD_STARTED (its new pid goes into pids) until it is
 * up: a sensor logs START; after the hub, both sensors log HUB_RECONNECTED.
 */
static void restart_round(FILE *err, pid_t sup, long pids[CHILDREN], const int *which, int n,
                          unsigned attempt)
{
    bool killed[CHILDREN] = { false }, started[CHILDREN] = { false };
    bool ready[CHILDREN] = { false };
    for (int k = 0; k < n; k++) {
        killed[which[k]] = true;
        assert(kill((pid_t)pids[which[k]], SIGKILL) == 0);
    }
    for (;;) {
        bool done = true;
        for (int i = 0; i < CHILDREN; i++) {
            if (killed[i] && (!started[i] || !ready[i]))
                done = false;
            if (killed[0] && i > 0 && !ready[i]) /* hub restarted: sensors reconnect */
                done = false;
        }
        if (done)
            break;

        char line[1024], name[32];
        assert(fgets(line, sizeof line, err) != NULL); /* supervisor must not exit */
        fputs(line, stderr);
        const char *ev;
        if ((ev = strstr(line, "] CHILD_RESTART ")) != NULL) {
            unsigned got;
            assert(sscanf(ev, "] CHILD_RESTART name=%31s attempt=%u", name, &got) == 2);
            bool ours = false;
            for (int i = 0; i < CHILDREN; i++)
                ours |= killed[i] && strcmp(name, names[i]) == 0;
            assert(ours && got == attempt);
        }
        if ((ev = strstr(line, "] CHILD_STARTED ")) != NULL) {
            long pid;
            assert(sscanf(ev, "] CHILD_STARTED name=%31s pid=%ld", name, &pid) == 2);
            int i = 0;
            while (i < CHILDREN && strcmp(name, names[i]) != 0)
                i++;
            assert(i < CHILDREN && killed[i] && !started[i]);
            assert(parent_of(pid) == (long)sup);
            pids[i] = pid;
            started[i] = true;
            if (i == 0)
                ready[0] = true; /* the sensors' reconnects show it is up */
        }
        for (int i = 1; i < CHILDREN; i++) {
            char who[48];
            assert(snprintf(who, sizeof who, " %s[", names[i]) < (int)sizeof who);
            const char *p = strstr(line, who);
            if (p == NULL)
                continue;
            long pid = atol(p + strlen(who));
            if (killed[i] && strstr(line, "] START ") != NULL) {
                assert(started[i] ? pid == pids[i] : true);
                ready[i] = true;
                pids[i] = pid; /* START may come before CHILD_STARTED */
            }
            if (killed[0] && !killed[i] && strstr(line, "] HUB_RECONNECTED ") != NULL) {
                assert(pid == pids[i]);
                ready[i] = true;
            }
        }
    }
}

static void test_fd_stable_across_restarts(void)
{
    /* An fd the supervisor inherits without close-on-exec; its children must
     * never get it. */
    int fd = open(LEAK_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    /* Well above fd 3, which the heartbeat socket would replace anyway;
     * dup2 leaves it without close-on-exec. */
    int leak = dup2(fd, 20);
    assert(leak == 20 && close(fd) == 0);
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    assert(close(leak) == 0);

    int base[CHILDREN], sup_base = stable_fd_count(sup);
    for (int i = 0; i < CHILDREN; i++) {
        base[i] = stable_fd_count(pids[i]);
        assert(!dump_fds("start", names[i], pids[i], "/" LEAK_MARKER));
        fprintf(stderr, "test_supervisor: fds start %s[%ld] count=%d\n", names[i], pids[i],
                base[i]);
    }
    assert(dump_fds("start", "supervisor", sup, "/" LEAK_MARKER)); /* the plant took */

    /* Sensors and hub in separate steps: a sensor that starts before the hub
     * listens exits on its first connect. */
    static const int sensors[] = { 1, 2 }, hub[] = { 0 };
    for (unsigned r = 1; r <= FD_RESTARTS; r++) {
        restart_round(err, sup, pids, sensors, 2, r);
        restart_round(err, sup, pids, hub, 1, r);
    }

    for (int i = 0; i < CHILDREN; i++) {
        int now = stable_fd_count(pids[i]);
        fprintf(stderr, "test_supervisor: fds after %d restarts %s[%ld] count=%d (start %d)\n",
                FD_RESTARTS, names[i], pids[i], now, base[i]);
        assert(!dump_fds("restarted", names[i], pids[i], "/" LEAK_MARKER));
        assert(now == base[i]);
    }
    int sup_now = stable_fd_count(sup);
    fprintf(stderr, "test_supervisor: fds after %d restarts supervisor count=%d (start %d)\n",
            FD_RESTARTS, sup_now, sup_base);
    assert(sup_now == sup_base); /* no heartbeat socket left behind */

    assert(stop_system(sup, err) == CHILDREN);
    assert(access("hub.sock", F_OK) != 0);
    assert(unlink(LEAK_MARKER) == 0);
}

/* Copy the supervisor into dir/supervisor, so that it looks for its children
 * in dir. */
static void copy_supervisor(const char *dir)
{
    char path[512];
    assert(snprintf(path, sizeof path, "%s/supervisor", dir) < (int)sizeof path);
    FILE *in = fopen(prog, "rb");
    assert(in != NULL);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
    assert(fd >= 0);
    FILE *out = fdopen(fd, "wb");
    assert(out != NULL);
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        assert(fwrite(buf, 1, n, out) == n);
    assert(ferror(in) == 0);
    assert(fclose(in) == 0 && fclose(out) == 0);
}

#define CRASH_RESTARTS 3

static void test_crash_loop_backoff(void)
{
    /* bin/: a copied supervisor, the real hub and soil_proc, and a light_proc
     * that kills itself with SIGSEGV on every start. */
    assert(mkdir("bin", 0755) == 0);
    copy_supervisor("bin");
    char target[600];
    assert(snprintf(target, sizeof target, "%s/hub", bindir) < (int)sizeof target);
    assert(symlink(target, "bin/hub") == 0);
    assert(snprintf(target, sizeof target, "%s/soil_proc", bindir) < (int)sizeof target);
    assert(symlink(target, "bin/soil_proc") == 0);
    FILE *script = fopen("bin/light_proc", "w");
    assert(script != NULL);
    assert(fputs("#!/bin/sh\nkill -SEGV $$\n", script) >= 0);
    assert(fclose(script) == 0);
    assert(chmod("bin/light_proc", 0755) == 0);

    char abs[512];
    assert(realpath("bin/supervisor", abs) != NULL);
    FILE *err;
    pid_t sup = spawn_supervisor(abs, &err);

    /* Initial start plus CRASH_RESTARTS restarts; stop once the next restart
     * is scheduled, so light_proc is not running when we stop. */
    long long started[CRASH_RESTARTS + 1];
    long delays[CRASH_RESTARTS + 1];
    int starts = 0, restarts = 0;
    char line[1024];
    while (restarts < CRASH_RESTARTS + 1) {
        assert(fgets(line, sizeof line, err) != NULL); /* supervisor must not exit */
        long long now = mono_ms();
        fputs(line, stderr);
        if (strstr(line, "] CHILD_STARTED name=light_proc ") != NULL) {
            assert(starts == restarts); /* each start follows its scheduling */
            started[starts++] = now;
        }
        const char *ev = strstr(line, "] CHILD_RESTART ");
        if (ev != NULL) {
            char name[32];
            unsigned attempt;
            long delay;
            assert(sscanf(ev, "] CHILD_RESTART name=%31s attempt=%u delay_ms=%ld",
                          name, &attempt, &delay) == 3);
            assert(strcmp(name, "light_proc") == 0); /* nothing else restarts */
            assert(attempt == (unsigned)restarts + 1);
            assert(delay == 1000L << restarts);
            assert(strstr(line, " WARN supervisor[") != NULL);
            delays[restarts++] = delay;
        }
    }
    assert(starts == CRASH_RESTARTS + 1);

    /* Each restart waited at least its delay, and the intervals grow. */
    for (int k = 1; k <= CRASH_RESTARTS; k++) {
        long long gap = started[k] - started[k - 1];
        fprintf(stderr, "test_supervisor: light_proc restart %d after %lld ms (delay %ld)\n",
                k, gap, delays[k - 1]);
        assert(gap >= delays[k - 1]);
        assert(gap < delays[k - 1] + 1000);
        if (k > 1)
            assert(gap > started[k - 1] - started[k - 2]);
    }

    /* Only the hub and soil_proc are left to stop. */
    assert(stop_system(sup, err) == 2);
    assert(access("hub.sock", F_OK) != 0);

    const char *const files[] = { "bin/supervisor", "bin/hub", "bin/soil_proc", "bin/light_proc" };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
        assert(unlink(files[i]) == 0);
    assert(rmdir("bin") == 0);
}

#define HANG_TIMEOUT_MS 10000LL /* the supervisor's HEARTBEAT_TIMEOUT_MS */
#define HANG_CHECK_MS   1000LL  /* its HEARTBEAT_CHECK_MS */
#define HANG_GRACE_MS   2000LL  /* its HANG_TERM_GRACE_MS */

/* Like read_until, but every supervisor child event (CHILD_HUNG,
 * CHILD_EXITED, CHILD_RESTART, CHILD_STARTED) must be about only. */
static void read_until_only(FILE *err, const char *want, const char *only,
                            char *line, size_t size)
{
    static const char *const evs[] = { "] CHILD_HUNG ", "] CHILD_EXITED ",
                                       "] CHILD_RESTART ", "] CHILD_STARTED " };
    char name[48];
    assert(snprintf(name, sizeof name, " name=%s ", only) < (int)sizeof name);
    do {
        assert(fgets(line, (int)size, err) != NULL); /* supervisor must not exit */
        fputs(line, stderr);
        for (size_t i = 0; i < sizeof evs / sizeof evs[0]; i++)
            if (strstr(line, evs[i]) != NULL)
                assert(strstr(line, name) != NULL);
    } while (strstr(line, want) == NULL);
}

/* SIGSTOP child i and follow it through hang detection to its restart;
 * returns the new pid. */
static long hang_child(FILE *err, pid_t sup, int i, long pid)
{
    const char *name = names[i];
    char want[128], line[1024];
    long long stopped = mono_ms();
    assert(kill((pid_t)pid, SIGSTOP) == 0);

    assert(snprintf(want, sizeof want, "] CHILD_HUNG name=%s pid=%ld silent_ms=", name, pid)
           < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    long long hung = mono_ms();
    long long silent;
    long timeout;
    assert(sscanf(strstr(line, want) + strlen(want), "%lld timeout_ms=%ld", &silent, &timeout)
           == 2);
    fprintf(stderr, "test_supervisor: %s hung after %lld ms stopped (silent_ms=%lld)\n",
            name, hung - stopped, silent);
    assert(strstr(line, " WARN supervisor[") != NULL);
    assert(timeout == HANG_TIMEOUT_MS);
    assert(silent > HANG_TIMEOUT_MS && silent <= HANG_TIMEOUT_MS + HANG_CHECK_MS + 500);
    assert(hung - stopped <= HANG_TIMEOUT_MS + HANG_CHECK_MS + 500);

    /* Still alive (stopped) until the SIGKILL: SIGTERM cannot act on it. */
    assert(snprintf(want, sizeof want, "] SIGNAL name=%s pid=%ld sig=KILL reason=hang_timeout\n",
                    name, pid) < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    long long killed = mono_ms();
    assert(killed - hung >= HANG_GRACE_MS - 100); /* both read a little late */

    /* Then the normal crash path. */
    assert(snprintf(want, sizeof want, "] CHILD_EXITED name=%s pid=%ld sig=KILL\n", name, pid)
           < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    assert(kill((pid_t)pid, 0) < 0 && errno == ESRCH);
    assert(snprintf(want, sizeof want, "] CHILD_RESTART name=%s attempt=1 delay_ms=1000\n",
                    name) < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    assert(snprintf(want, sizeof want, "] CHILD_STARTED name=%s pid=", name) < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    long npid;
    assert(sscanf(strstr(line, want) + strlen(want), "%ld", &npid) == 1);
    assert(npid != pid);
    assert(parent_of(npid) == (long)sup);
    assert(snprintf(want, sizeof want, " %s[%ld] START ", name, npid) < (int)sizeof want);
    read_until_only(err, want, name, line, sizeof line);
    assert(waitpid(sup, NULL, WNOHANG) == 0); /* supervisor still running */
    return npid;
}

static void test_hang_sigstop(void)
{
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);

    pids[1] = hang_child(err, sup, 1, pids[1]); /* light_proc */
    pids[0] = hang_child(err, sup, 0, pids[0]); /* hub */

    /* The sensors lived through the hub's hang: same pids, still ours. */
    for (int i = 1; i < CHILDREN; i++)
        assert(parent_of(pids[i]) == (long)sup);

    assert(stop_system(sup, err) == CHILDREN);
    assert(access("hub.sock", F_OK) != 0);
}

#define UNPLUG_MS 15000LL /* longer than HANG_TIMEOUT_MS + HANG_GRACE_MS */

/* Check one line of the unplug test; count light_proc's SENSOR_FAULTs. */
static void check_unplug_line(const char *line, long lpid, int *faults)
{
    assert(strstr(line, "] CHILD_HUNG ") == NULL);
    assert(strstr(line, "] CHILD_EXITED ") == NULL);
    assert(strstr(line, "] CHILD_RESTART ") == NULL);
    const char *lp = strstr(line, " light_proc[");
    if (lp != NULL)
        assert(atol(lp + strlen(" light_proc[")) == lpid); /* same process throughout */
    if (lp != NULL && strstr(line, "] SENSOR_FAULT sensor=light err=Input/output error ") != NULL)
        (*faults)++;
}

static void test_unplugged_sensor_no_restart(void)
{
    /* bin/: a copied supervisor, the real hub and soil_proc, and a light_proc
     * wrapper that execs the real one with --unplug-file (same pid, same
     * inherited heartbeat fd). */
    char unplug[600], target[600];
    assert(snprintf(unplug, sizeof unplug, "%s/unplug", tmpdir) < (int)sizeof unplug);
    assert(mkdir("bin", 0755) == 0);
    copy_supervisor("bin");
    assert(snprintf(target, sizeof target, "%s/hub", bindir) < (int)sizeof target);
    assert(symlink(target, "bin/hub") == 0);
    assert(snprintf(target, sizeof target, "%s/soil_proc", bindir) < (int)sizeof target);
    assert(symlink(target, "bin/soil_proc") == 0);
    FILE *script = fopen("bin/light_proc", "w");
    assert(script != NULL);
    assert(fprintf(script, "#!/bin/sh\nexec '%s/light_proc' \"$@\" '--unplug-file=%s'\n",
                   bindir, unplug) > 0);
    assert(fclose(script) == 0);
    assert(chmod("bin/light_proc", 0755) == 0);

    char abs[512];
    assert(realpath("bin/supervisor", abs) != NULL);
    FILE *err;
    long pids[CHILDREN];
    /* An unplugged sensor logs only SENSOR_FAULT, not one line per read, so
     * the supervisor's 1 s status line is what keeps the timed loop below
     * waking up (its blocking fgets would otherwise wait forever). */
    sup_extra_arg = "--status-ms=1000";
    pid_t sup = start_system_at(abs, &err, pids);
    sup_extra_arg = NULL;
    long lpid = pids[1];

    /* Unplug for longer than a hang would take to be acted on. */
    FILE *f = fopen(unplug, "w");
    assert(f != NULL && fclose(f) == 0);
    long long t0 = mono_ms();
    int faults = 0;
    char line[1024];
    while (mono_ms() - t0 < UNPLUG_MS) {
        assert(fgets(line, sizeof line, err) != NULL); /* supervisor logs every second */
        fputs(line, stderr);
        check_unplug_line(line, lpid, &faults);
    }
    assert(faults == 1);
    assert(kill((pid_t)lpid, 0) == 0 && parent_of(lpid) == (long)sup);

    /* Plug back in: reads recover in the same process. */
    assert(unlink(unplug) == 0);
    char want[64];
    assert(snprintf(want, sizeof want, " light_proc[%ld] SENSOR_OK sensor=light ", lpid)
           < (int)sizeof want);
    do {
        assert(fgets(line, sizeof line, err) != NULL);
        fputs(line, stderr);
        check_unplug_line(line, lpid, &faults);
    } while (strstr(line, want) == NULL);
    assert(faults == 1);
    assert(kill((pid_t)lpid, 0) == 0 && parent_of(lpid) == (long)sup);

    assert(stop_system(sup, err) == CHILDREN);
    assert(access("hub.sock", F_OK) != 0);

    const char *const files[] = { "bin/supervisor", "bin/hub", "bin/soil_proc", "bin/light_proc" };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
        assert(unlink(files[i]) == 0);
    assert(rmdir("bin") == 0);
}

struct status {
    long long uptime_s;
    long long alive[CHILDREN], pid[CHILDREN], rss_kb[CHILDREN], restarts[CHILDREN];
    long long readings, seq_gaps, seq_missed;
};

/* Parse a status line's message: every key in order, each an integer. */
static void parse_status(const char *line, struct status *st)
{
    const char *msg = strstr(line, "] HEARTBEAT ");
    assert(msg != NULL && strstr(line, " INFO supervisor[") != NULL);
    msg += strlen("] HEARTBEAT ");

    enum { NKEYS = 1 + 4 * CHILDREN + 3 };
    char keys[NKEYS][32];
    long long *vals[NKEYS];
    int k = 0;
    snprintf(keys[k], sizeof keys[k], "uptime_s");
    vals[k++] = &st->uptime_s;
    static const char *const fields[] = { "alive", "pid", "rss_kb", "restarts" };
    for (int i = 0; i < CHILDREN; i++) {
        long long *dst[] = { &st->alive[i], &st->pid[i], &st->rss_kb[i], &st->restarts[i] };
        for (int f = 0; f < 4; f++) {
            snprintf(keys[k], sizeof keys[k], "%s.%s", names[i], fields[f]);
            vals[k++] = dst[f];
        }
    }
    snprintf(keys[k], sizeof keys[k], "readings");
    vals[k++] = &st->readings;
    snprintf(keys[k], sizeof keys[k], "seq_gaps");
    vals[k++] = &st->seq_gaps;
    snprintf(keys[k], sizeof keys[k], "seq_missed");
    vals[k++] = &st->seq_missed;
    assert(k == NKEYS);

    char buf[1024];
    assert(snprintf(buf, sizeof buf, "%s", msg) < (int)sizeof buf);
    buf[strcspn(buf, "\n")] = '\0';
    char *save = NULL;
    char *tok = strtok_r(buf, " ", &save);
    for (k = 0; k < NKEYS; k++, tok = strtok_r(NULL, " ", &save)) {
        assert(tok != NULL);
        char *eq = strchr(tok, '=');
        assert(eq != NULL);
        *eq = '\0';
        assert(strcmp(tok, keys[k]) == 0);
        char *end;
        errno = 0;
        *vals[k] = strtoll(eq + 1, &end, 10);
        assert(errno == 0 && end != eq + 1 && *end == '\0');
    }
    assert(tok == NULL); /* nothing after the last key */
}

/* Read the next status line, checking it against the previous one. */
static void next_status(FILE *err, struct status *st, const struct status *prev)
{
    char line[1024];
    read_until(err, "] HEARTBEAT ", line, sizeof line);
    parse_status(line, st);
    assert(st->uptime_s > prev->uptime_s);
    assert(st->readings >= prev->readings && st->seq_gaps >= prev->seq_gaps &&
           st->seq_missed >= prev->seq_missed);
    for (int i = 0; i < CHILDREN; i++) {
        assert(st->alive[i] == 0 || st->alive[i] == 1);
        assert(st->restarts[i] >= prev->restarts[i]);
        if (st->alive[i])
            assert(st->pid[i] > 0 && st->rss_kb[i] > 0);
        else
            assert(st->pid[i] == 0 && st->rss_kb[i] == -1);
    }
}

/* Kill child i and read status lines until it is back with a new pid. */
static void kill_and_wait_status(FILE *err, int i, struct status *st)
{
    struct status prev = *st;
    assert(kill((pid_t)prev.pid[i], SIGKILL) == 0);
    for (int n = 0; !(st->alive[i] && st->pid[i] != prev.pid[i]); n++) {
        assert(n < 15); /* the first restart waits 1 s */
        struct status last = *st;
        next_status(err, st, &last);
    }
    assert(st->restarts[i] == prev.restarts[i] + 1);
    fprintf(stderr, "test_supervisor: status %s pid %lld -> %lld restarts=%lld readings=%lld\n",
            names[i], prev.pid[i], st->pid[i], st->restarts[i], st->readings);
}

static void test_status_line(void)
{
    sup_extra_arg = "--status-ms=1000";
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    sup_extra_arg = NULL;

    struct status st = { .uptime_s = -1 }, prev;
    for (int n = 0; n < 3 || st.readings == 0; n++) {
        assert(n < 15); /* readings reach the hub within a few seconds */
        prev = st;
        next_status(err, &st, &prev);
        for (int i = 0; i < CHILDREN; i++) {
            assert(st.alive[i] == 1 && st.pid[i] == pids[i] && st.restarts[i] == 0);
        }
    }

    kill_and_wait_status(err, 1, &st); /* light_proc */
    long long before = st.readings;
    kill_and_wait_status(err, 0, &st); /* hub: its totals carry over */
    assert(st.readings >= before);
    for (int n = 0; st.readings <= before; n++) {
        assert(n < 15); /* the new hub's readings add on */
        prev = st;
        next_status(err, &st, &prev);
    }
    assert(stop_system(sup, err) == CHILDREN);
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_supervisor -> build/bin/supervisor */
    const char *slash = strrchr(argv[0], '/');
    assert(slash != NULL);
    char rel[512];
    int n = snprintf(rel, sizeof rel, "%.*s/../supervisor", (int)(slash - argv[0]), argv[0]);
    assert(n > 0 && (size_t)n < sizeof rel);
    char *abs = realpath(rel, NULL);
    assert(abs != NULL);
    n = snprintf(prog, sizeof prog, "%s", abs);
    assert(n > 0 && (size_t)n < sizeof prog);
    n = snprintf(bindir, sizeof bindir, "%.*s", (int)(strrchr(abs, '/') - abs), abs);
    assert(n > 0 && (size_t)n < sizeof bindir);
    free(abs);

    assert(mkdtemp(tmpdir) != NULL);
    assert(chdir(tmpdir) == 0);
    for (int i = 0; i < 2; i++) /* the hub creates the last one */
        assert(mkdir(dirs[i], 0755) == 0);

    test_clean_shutdown();
    test_ctrl_c();
    test_kill9_each_child();
    test_fd_stable_across_restarts();
    test_crash_loop_backoff();
    test_hang_sigstop();
    test_unplugged_sensor_no_restart();
    test_status_line();

    remove_csvs();
    for (int i = 2; i >= 0; i--)
        assert(rmdir(dirs[i]) == 0);
    assert(chdir("/") == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_supervisor: all asserts passed\n");
    return 0;
}
