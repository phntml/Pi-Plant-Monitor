#define _GNU_SOURCE /* realpath, mkdtemp, SYS_* */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * Fault test: power loss in the middle of a flush, ROUNDS times in a row into
 * the same CSV, then a clean run; the CSV must stay valid throughout.
 *
 * Power off: the supervisor puts each child in a process group of its own, so
 * killing the supervisor's group alone would only make the children shut down
 * cleanly (PR_SET_PDEATHSIG SIGTERM), flushing everything. Instead every group
 * of the tree (hub, sensors, supervisor) is sent SIGSTOP, so nothing runs on,
 * and then SIGKILL. The kill is timed by inotify: the first IN_MODIFY on the
 * CSV after the system is up is a flush's write(), whose fsync() follows, and
 * the kill comes 0..MAX_DELAY_US later. Just before it, the hub's threads are
 * sampled (/proc/<hub>/task/<tid>/syscall) to report how often one was still
 * inside fsync() or write(); that is reported, not required.
 *
 * Lost page cache: SIGKILL alone leaves everything write() got in the page
 * cache, where a power cut would lose what was not yet fsynced. So after the
 * kill the in-flight flush, everything past `durable` (the size before it:
 * the writer starts a flush only once the previous fsync returned), is cut to
 * a random length, usually mid-row.
 *
 * Restart: the next boot's hub must log STORE_RECOVERED bytes=<the partial
 * row> if the cut left one, and nothing otherwise, and the CSV must then begin
 * with exactly the bytes kept: nothing durable lost, only the partial row cut.
 *
 * At the end, after a last flush, the system is stopped cleanly and the whole
 * CSV checked: the header once, then whole rows of 6 fields; per sensor,
 * mono_ns strictly increasing, and seqs in runs that each start at 0 (a new
 * sensor process) with no hole or repeat, at most one run per boot; the last
 * run is exactly the last process's STOP readings=. No SEQ_GAP or BAD_MSG, and
 * no child dies or restarts, in any boot.
 *
 * The work directory sits next to this binary, not in /tmp, which is often a
 * tmpfs where fsync() costs nothing. FAULT_SEED=<n> repeats a run's choices.
 */

#define CHILDREN     3
#define ROUNDS       3      /* power losses */
#define BOOTS        (ROUNDS + 1)
#define MAX_DELAY_US 2000   /* from the flush's IN_MODIFY to the kill */
#define FLUSH_WAIT_S 30     /* a flush is due every 10 rows, ~9 s */
#define TIMEOUT_S    600    /* whole test; valgrind is slow */
#define HEADER       "wall_time,mono_ns,sensor,seq,value,flags\n"

enum { HUB, LIGHT, SOIL };
static const char *const names[CHILDREN] = { "hub", "light_proc", "soil_proc" };
static const char *const kinds[2] = { "light", "soil" };
static const char *const dirs[] = { "docs", "docs/evidence", "docs/evidence/readings" };

static char workdir[PATH_MAX];
static char prog[PATH_MAX]; /* absolute path of the supervisor */
static unsigned seed;

/* What the log of one boot said. Sensors are indexed 0 light, 1 soil. */
static struct obs {
    int store_recovered;     /* STORE_RECOVERED lines */
    long recovered_bytes;    /* bytes= of the last one */
    long stop_pid[2], stop_readings[2];
    bool stopping;           /* SIGTERM sent to the supervisor */
    bool hub_exited;
    int clean_exits, system_stopped, stop;
} obs;

static _Noreturn void fail_line(const char *why, const char *line)
{
    fprintf(stderr, "fault_power_loss: %s: %s", why, line);
    abort();
}

#define FAIL(...)                                                   \
    do {                                                            \
        fprintf(stderr, "fault_power_loss: seed=%u: ", seed);       \
        fprintf(stderr, __VA_ARGS__);                               \
        fputc('\n', stderr);                                        \
        abort();                                                    \
    } while (0)

static int kind_index(const char *kind)
{
    return strcmp(kind, "light") == 0 ? 0 : strcmp(kind, "soil") == 0 ? 1 : -1;
}

/* Record one log line ("<time> <LEVEL> <proc>[<pid>] <EVENT> <args>") in obs. */
static void scan(const char *line)
{
    fputs(line, stderr);
    char proc[32], ev[48];
    long pid;
    int args = 0;
    if (sscanf(line, "%*s %*s %31[^[][%ld] %47s %n", proc, &pid, ev, &args) != 3)
        return; /* not a log line */
    const char *a = line + args;

    if (strcmp(ev, "SEQ_GAP") == 0 || strcmp(ev, "BAD_MSG") == 0)
        fail_line("unexpected event", line);

    if (strcmp(proc, "supervisor") == 0) {
        if (strcmp(ev, "CHILD_RESTART") == 0)
            fail_line("no child may die before the power loss", line);
        if (strcmp(ev, "CHILD_EXITED") == 0) { /* only at the end, cleanly, hub last */
            if (!obs.stopping || strstr(a, " code=0") == NULL || obs.hub_exited)
                fail_line("unclean exit", line);
            obs.hub_exited = strncmp(a, "name=hub ", 9) == 0;
            obs.clean_exits++;
        } else if (strcmp(ev, "SYSTEM_STOPPED") == 0) {
            if (!obs.stopping || strstr(a, "sig=TERM code=0") != a || obs.stop != 0)
                fail_line("unclean stop", line);
            obs.system_stopped++;
        } else if (strcmp(ev, "STOP") == 0) {
            obs.stop++;
        }
        return;
    }
    if (strcmp(proc, "hub") == 0) {
        if (strcmp(ev, "STORE_RECOVERED") == 0) {
            assert(sscanf(a, "bytes=%ld", &obs.recovered_bytes) == 1);
            obs.store_recovered++;
        }
        return;
    }
    int k = strcmp(proc, "light_proc") == 0 ? 0 : strcmp(proc, "soil_proc") == 0 ? 1 : -1;
    if (k >= 0 && strcmp(ev, "STOP") == 0) {
        assert(obs.stopping && obs.stop_pid[k] == 0);
        obs.stop_pid[k] = pid;
        assert(sscanf(a, "readings=%ld", &obs.stop_readings[k]) == 1);
    }
}

static void next_line(FILE *err, char *line, size_t size)
{
    if (fgets(line, (int)size, err) == NULL)
        FAIL("the supervisor's output ended early");
    scan(line);
}

/* The CSVs, daily files in name order, as malloc'd paths; returns the count. */
static int list_csvs(char *files[], int max)
{
    int n = 0;
    DIR *d = opendir(dirs[2]);
    if (d == NULL) {
        assert(errno == ENOENT);
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        assert(n < max);
        files[n] = malloc(512);
        assert(files[n] != NULL);
        assert(snprintf(files[n], 512, "%s/%s", dirs[2], e->d_name) < 512);
        n++;
    }
    assert(closedir(d) == 0);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(files[j - 1], files[j]) > 0; j--) {
            char *t = files[j];
            files[j] = files[j - 1];
            files[j - 1] = t;
        }
    return n;
}

static void free_list(char *files[], int n)
{
    for (int i = 0; i < n; i++)
        free(files[i]);
}

static long file_size(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return (long)st.st_size;
}

/* Read the first len bytes of path into a malloc'd buffer. */
static char *slurp(const char *path, long len)
{
    char *buf = malloc((size_t)len + 1);
    assert(buf != NULL);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    long got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, (size_t)(len - got));
        assert(n > 0);
        got += n;
    }
    assert(close(fd) == 0);
    buf[len] = '\0';
    return buf;
}

/* A running system: the supervisor and its children, each a group leader. */
struct sys {
    pid_t sup;
    long pids[CHILDREN];
    FILE *err;
};

/* Boot: start the supervisor in its own process group and read its log until
 * every child is up and both sensors have connected. */
static void boot(struct sys *s)
{
    memset(&obs, 0, sizeof obs);
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t parent = getpid();
    s->sup = fork();
    assert(s->sup >= 0);
    if (s->sup == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent)
            _exit(127);
        if (setpgid(0, 0) < 0 || dup2(pfd[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execl(prog, "supervisor", "--backend=fake", (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    s->err = fdopen(pfd[0], "r");
    assert(s->err != NULL);

    char line[1024];
    int started = 0, connected = 0;
    while (started < CHILDREN || connected < 2) {
        next_line(s->err, line, sizeof line);
        const char *ev = strstr(line, "] CHILD_STARTED ");
        if (ev != NULL) {
            char name[32];
            assert(started < CHILDREN);
            assert(sscanf(ev, "] CHILD_STARTED name=%31s pid=%ld", name,
                          &s->pids[started]) == 2);
            assert(strcmp(name, names[started]) == 0);
            started++;
        }
        if (strstr(line, "_proc[") != NULL && strstr(line, "] START ") != NULL)
            connected++;
    }
}

/* Where each of the hub's threads is: 2 if one is in fsync/fdatasync, else 1
 * if one is in write, else 0; -1 if that cannot be read. */
static int hub_flush_state(long hub)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/task", hub);
    DIR *d = opendir(path);
    if (d == NULL)
        return -1;
    int state = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char sp[320], buf[64];
        snprintf(sp, sizeof sp, "/proc/%ld/task/%s/syscall", hub, e->d_name);
        int fd = open(sp, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            state = -1;
            break;
        }
        ssize_t n = read(fd, buf, sizeof buf - 1);
        (void)close(fd);
        if (n <= 0)
            continue;
        buf[n] = '\0';
        long nr;
        if (sscanf(buf, "%ld", &nr) != 1)
            continue; /* "running" */
        if (nr == SYS_fsync || nr == SYS_fdatasync)
            state = 2;
        else if (nr == SYS_write && state < 1)
            state = 1;
    }
    (void)closedir(d);
    return state;
}

/* The CSV being written now (the last daily file) and its size. */
static void current_csv(char *path, size_t size, long *len)
{
    char *files[16];
    int n = list_csvs(files, 16);
    if (n == 0)
        FAIL("no CSV after boot");
    assert(snprintf(path, size, "%s", files[n - 1]) < (int)size);
    free_list(files, n);
    *len = file_size(path);
    if (*len < (long)sizeof HEADER - 1)
        FAIL("%s holds no header after boot (%ld bytes)", path, *len);
}

/* Wait for the next flush to start on path (a write past `durable`). */
static void wait_flush(const char *path, long durable)
{
    int ifd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    assert(ifd >= 0);
    assert(inotify_add_watch(ifd, dirs[2], IN_MODIFY) >= 0);
    /* The flush may have begun between the caller's stat and the watch. */
    for (time_t end = time(NULL) + FLUSH_WAIT_S; file_size(path) <= durable;) {
        int left = (int)(end - time(NULL));
        if (left <= 0)
            FAIL("no flush to %s within %d s", path, FLUSH_WAIT_S);
        struct pollfd p = { .fd = ifd, .events = POLLIN };
        int rc = poll(&p, 1, left * 1000);
        assert(rc >= 0 || errno == EINTR);
        char buf[4096];
        while (read(ifd, buf, sizeof buf) > 0)
            ; /* only the size matters */
    }
    assert(close(ifd) == 0);
}

/* Power off: freeze every process group of the tree, then kill them all, and
 * reap each one (orphans come to us: we are a subreaper). Returns
 * hub_flush_state() at the moment of the freeze. */
static int power_off(struct sys *s)
{
    long delay = random() % (MAX_DELAY_US + 1);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = delay * 1000 };
    while (nanosleep(&ts, &ts) < 0)
        assert(errno == EINTR);

    const long groups[] = { s->pids[HUB], s->pids[LIGHT], s->pids[SOIL], s->sup };
    int state = hub_flush_state(s->pids[HUB]);
    for (size_t i = 0; i < 4; i++)
        assert(kill(-(pid_t)groups[i], SIGSTOP) == 0);
    for (size_t i = 0; i < 4; i++)
        assert(kill(-(pid_t)groups[i], SIGKILL) == 0);

    int status;
    assert(waitpid(s->sup, &status, 0) == s->sup); /* its children are ours now */
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    for (int i = 0; i < CHILDREN; i++) {
        assert(waitpid((pid_t)s->pids[i], &status, 0) == (pid_t)s->pids[i]);
        if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
            FAIL("%s did not die of the power loss (status %#x)", names[i], status);
    }
    char line[1024];
    while (fgets(line, sizeof line, s->err) != NULL) /* every writer is gone */
        scan(line);
    assert(fclose(s->err) == 0);
    return state;
}

/* Stop cleanly: every child exits code=0, the hub last, then the supervisor. */
static void stop(struct sys *s)
{
    obs.stopping = true;
    assert(kill(s->sup, SIGTERM) == 0);
    char line[1024];
    while (fgets(line, sizeof line, s->err) != NULL)
        scan(line);
    assert(fclose(s->err) == 0);
    if (obs.clean_exits != CHILDREN || !obs.hub_exited || obs.system_stopped != 1 ||
        obs.stop != 1)
        FAIL("unclean stop: %d clean exits, hub last %d, SYSTEM_STOPPED %d, STOP %d",
             obs.clean_exits, obs.hub_exited, obs.system_stopped, obs.stop);
    int status;
    assert(waitpid(s->sup, &status, 0) == s->sup);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* What the last power loss left, for the next boot to check. */
static struct kept {
    char path[512];
    char *bytes;     /* the file up to its last whole row */
    long len;
    long partial;    /* bytes of the partial row after it; STORE_RECOVERED expects these */
} kept;

/* After a boot: recovery cut exactly the partial row, and kept the rest. */
static void check_recovery(int boot_no)
{
    if (kept.bytes == NULL)
        return;
    if (kept.partial > 0) {
        if (obs.store_recovered != 1 || obs.recovered_bytes != kept.partial)
            FAIL("boot %d: expected STORE_RECOVERED bytes=%ld, got %d lines, bytes=%ld",
                 boot_no, kept.partial, obs.store_recovered, obs.recovered_bytes);
    } else if (obs.store_recovered != 0) {
        FAIL("boot %d: STORE_RECOVERED bytes=%ld, but the file ended in a whole row",
             boot_no, obs.recovered_bytes);
    }
    long len = file_size(kept.path);
    if (len < kept.len)
        FAIL("boot %d: %s shrank to %ld bytes, %ld were kept", boot_no, kept.path, len,
             kept.len);
    char *now = slurp(kept.path, kept.len);
    if (memcmp(now, kept.bytes, (size_t)kept.len) != 0)
        FAIL("boot %d: %s no longer begins with the %ld bytes kept", boot_no, kept.path,
             kept.len);
    free(now);
}

/* Per-sensor shape of the CSV. */
struct csv_sensor {
    long rows, runs, last_run, next_seq;
    long long last_mono;
};

static void check_csv_file(const char *path, struct csv_sensor cs[2])
{
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    if (fgets(line, sizeof line, f) == NULL || strcmp(line, HEADER) != 0)
        FAIL("%s does not begin with the header", path);
    while (fgets(line, sizeof line, f) != NULL) {
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n')
            fail_line("partial row", line);
        int commas = 0;
        for (size_t i = 0; i < len; i++)
            commas += line[i] == ',';
        if (commas != 5)
            fail_line("not 6 fields", line);
        long long mono;
        char kind[16];
        long seq;
        if (sscanf(line, "%*[^,],%lld,%15[^,],%ld,", &mono, kind, &seq) != 3)
            fail_line("bad row", line);
        int k = kind_index(kind);
        if (k < 0 || seq < 0)
            fail_line("bad sensor or seq", line);
        struct csv_sensor *c = &cs[k];
        if (mono <= c->last_mono)
            fail_line("mono_ns not increasing", line);
        c->last_mono = mono;
        if (seq == 0) {
            c->runs++;
            c->last_run = 0;
        } else if (c->runs == 0 || seq != c->next_seq) {
            fail_line("seq out of sequence", line);
        }
        c->next_seq = seq + 1;
        c->last_run++;
        c->rows++;
    }
    assert(!ferror(f) && fclose(f) == 0);
}

static void remove_tree(void)
{
    char *files[16];
    int n = list_csvs(files, 16);
    for (int i = 0; i < n; i++)
        assert(unlink(files[i]) == 0);
    free_list(files, n);
    if (unlink("hub.sock") < 0)
        assert(errno == ENOENT);
    for (int i = 2; i >= 0; i--)
        if (rmdir(dirs[i]) < 0)
            assert(errno == ENOENT);
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(TIMEOUT_S); /* a missing log line must fail the test, not hang it */
    const char *env = getenv("FAULT_SEED");
    seed = env != NULL ? (unsigned)strtoul(env, NULL, 10)
                       : (unsigned)time(NULL) ^ (unsigned)getpid();
    srandom(seed);
    fprintf(stderr, "fault_power_loss: seed=%u\n", seed);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);

    /* build/bin/tests/fault_power_loss -> build/bin/supervisor; work next to it. */
    char *self = realpath(argv[0], NULL);
    assert(self != NULL);
    *strrchr(self, '/') = '\0';
    assert(snprintf(prog, sizeof prog, "%s/../supervisor", self) < (int)sizeof prog);
    assert(access(prog, X_OK) == 0);
    assert(snprintf(workdir, sizeof workdir, "%s/fault_power_loss-XXXXXX", self)
           < (int)sizeof workdir);
    free(self);
    assert(mkdtemp(workdir) != NULL);
    assert(chdir(workdir) == 0);
    for (int i = 0; i < 2; i++) /* the hub creates the last one */
        assert(mkdir(dirs[i], 0755) == 0);

    int in_fsync = 0, in_write = 0, unknown = 0, mid_row = 0;
    long cut_bytes = 0;
    struct sys s;
    for (int round = 1; round <= ROUNDS; round++) {
        boot(&s);
        check_recovery(round);

        char path[512];
        long durable;
        current_csv(path, sizeof path, &durable);
        wait_flush(path, durable);
        int state = power_off(&s);
        in_fsync += state == 2;
        in_write += state == 1;
        unknown += state < 0;

        /* Drop the page cache's share of the in-flight flush. */
        long size = file_size(path);
        long cut = durable + random() % (size - durable + 1);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        assert(fd >= 0 && ftruncate(fd, cut) == 0 && fsync(fd) == 0 && close(fd) == 0);
        cut_bytes += size - cut;

        free(kept.bytes);
        kept.bytes = slurp(path, cut);
        if (kept.bytes[durable - 1] != '\n')
            FAIL("round %d: the flush did not start after a whole row", round);
        long whole = cut;
        while (whole > durable && kept.bytes[whole - 1] != '\n')
            whole--;
        kept.len = whole;
        kept.partial = cut - whole;
        mid_row += kept.partial > 0;
        assert(snprintf(kept.path, sizeof kept.path, "%s", path) < (int)sizeof kept.path);
        fprintf(stderr, "fault_power_loss: round %d: flush %ld..%ld bytes, cut at %ld "
                "(partial row %ld bytes), hub was in %s\n", round, durable, size, cut,
                kept.partial, state == 2 ? "fsync" : state == 1 ? "write" :
                state == 0 ? "neither" : "unknown");
    }

    /* Last boot: recover, flush once more, stop cleanly. */
    boot(&s);
    check_recovery(BOOTS);
    char path[512];
    long durable;
    current_csv(path, sizeof path, &durable);
    wait_flush(path, durable);
    stop(&s);

    struct csv_sensor cs[2];
    memset(cs, 0, sizeof cs);
    cs[0].last_mono = cs[1].last_mono = -1;
    char *files[16];
    int n = list_csvs(files, 16);
    for (int i = 0; i < n; i++)
        check_csv_file(files[i], cs);
    free_list(files, n);
    char *now = slurp(kept.path, kept.len);
    if (memcmp(now, kept.bytes, (size_t)kept.len) != 0)
        FAIL("%s no longer begins with the bytes kept after the last power loss", kept.path);
    free(now);
    free(kept.bytes);
    for (int k = 0; k < 2; k++) {
        if (cs[k].runs < 1 || cs[k].runs > BOOTS)
            FAIL("%s has %ld runs of seqs for %d boots", kinds[k], cs[k].runs, BOOTS);
        if (cs[k].last_run != obs.stop_readings[k])
            FAIL("%s's last run has %ld rows, its last process took %ld readings",
                 kinds[k], cs[k].last_run, obs.stop_readings[k]);
    }

    remove_tree();
    assert(chdir("/") == 0);
    assert(rmdir(workdir) == 0);

    printf("fault_power_loss: seed=%u, %d power losses during a flush (hub frozen in fsync %d, "
           "in write %d, just after %d%s), %ld unsynced bytes dropped, %d cut mid-row and "
           "recovered as expected; light %ld rows in %ld runs, soil %ld rows in %ld runs: "
           "CSV valid\n", seed, ROUNDS, in_fsync, in_write, ROUNDS - in_fsync - in_write -
           unknown, unknown ? ", some unknown" : "", cut_bytes, mid_row, cs[0].rows,
           cs[0].runs, cs[1].rows, cs[1].runs);
    return 0;
}
