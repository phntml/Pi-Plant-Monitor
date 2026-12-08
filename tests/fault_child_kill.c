#define _XOPEN_SOURCE 700 /* realpath, mkdtemp */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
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
 * Fault test: kill -9 each child of a running `supervisor --backend=fake`,
 * one fresh system per child, and check that the system notices, restarts
 * and recovers, and that the CSV stays valid.
 *
 * Sensor (light, then soil): every kill must be logged as CHILD_EXITED with
 * its pid and sig=KILL (already reaped), then CHILD_RESTART with the backoff
 * attempt and delay, then CHILD_STARTED with a new pid that is again the
 * supervisor's child. A single kill is restarted after 1 s, which is shorter
 * than the hub's SENSOR_STALE timeout (3 sample periods, less one 1 s tick:
 * > 2 s for light, > 29 s for soil), so each restarted sensor is killed again
 * as soon as it starts, KILLS_* times in all, until the backoff (1+2+... s)
 * keeps it down past that timeout. The hub must then log SENSOR_STALE for it,
 * and SENSOR_RECOVERED once the last one is up. The other sensor must not be
 * restarted or go stale, and its rows must be complete.
 *
 * Hub: one kill, with the same CHILD_EXITED / CHILD_RESTART / CHILD_STARTED.
 * The sensors are not restarted: each must reconnect (HUB_RECONNECTED) and
 * replay what the dead hub had not stored. The new hub counts its sensors as
 * fresh from its own start, so a SENSOR_STALE there is not forced; any that a
 * slow reconnect causes must be followed by SENSOR_RECOVERED, and soil (30 s
 * timeout) must never go stale.
 *
 * Throughout: no SEQ_GAP or BAD_MSG, and every child stops cleanly at the end.
 *
 * CSV, every scenario: the header, then whole rows of 6 fields. Per sensor,
 * mono_ns strictly increases (no duplicate or reordered row), and seqs form
 * runs 0,1,2,... with no hole: a new run starts only at seq 0, when a
 * restarted process starts over. A sensor that was not restarted has exactly
 * one run, of exactly the readings its STOP line reports: nothing missing or
 * repeated across the fault. A sensor's STOP lost= counts HUB_LOST events
 * (one per hub kill); readings it could not keep are HUB_RECONNECTED
 * dropped=, which must be 0. A killed sensor's last run is its last
 * process's readings.
 */

#define CHILDREN    3
#define KILLS_LIGHT 2 /* down >= 1+2 s  > 2 s  */
#define KILLS_SOIL  5 /* down >= 1+...+16 = 31 s > 29 s */
#define SETTLE_MS   1500 /* run before a kill, so every sensor has readings */
#define AFTER_MS    3000  /* run after recovery, before stopping */
#define AFTER_SOIL_MS 11000 /* as long, if soil (10 s period) must read again */
#define TIMEOUT_S   600  /* whole test; valgrind is slow */

enum { HUB, LIGHT, SOIL };
static const char *const names[CHILDREN] = { "hub", "light_proc", "soil_proc" };
static const char *const kinds[2] = { "light", "soil" }; /* sensor= values */

static char tmpdir[] = "/tmp/fault_child_kill-XXXXXX";
static const char *const dirs[] = { "docs", "docs/evidence", "docs/evidence/readings" };
static char prog[512]; /* absolute path of the supervisor */

/* What the log said in one scenario. Sensors are indexed 0 light, 1 soil. */
static struct obs {
    int killed[CHILDREN];   /* CHILD_EXITED ... sig=KILL */
    int restarts[CHILDREN]; /* CHILD_RESTART */
    int stale[2], recovered[2];
    bool is_stale[2];
    int reconnected[2];      /* HUB_RECONNECTED */
    long stop_pid[2], stop_readings[2], stop_lost[2]; /* from STOP; pid 0: none */
    bool stopping;           /* SIGTERM sent to the supervisor */
    bool hub_exited;         /* during stopping */
    int clean_exits;         /* CHILD_EXITED code=0, during stopping */
    int system_stopped, stop;
} obs;

static int child_index(const char *name)
{
    for (int i = 0; i < CHILDREN; i++)
        if (strcmp(name, names[i]) == 0)
            return i;
    return -1;
}

static int kind_index(const char *kind)
{
    return strcmp(kind, "light") == 0 ? 0 : strcmp(kind, "soil") == 0 ? 1 : -1;
}

static long long mono_ms(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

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

    if (strcmp(ev, "SEQ_GAP") == 0 || strcmp(ev, "BAD_MSG") == 0) {
        fprintf(stderr, "fault_child_kill: unexpected %s\n", ev);
        abort();
    }

    if (strcmp(proc, "supervisor") == 0) {
        char name[32];
        if (strcmp(ev, "CHILD_EXITED") == 0) {
            assert(sscanf(a, "name=%31s", name) == 1);
            int i = child_index(name);
            assert(i >= 0);
            if (strstr(a, " sig=KILL") != NULL) {
                assert(!obs.stopping);
                obs.killed[i]++;
            } else { /* only at the end, and cleanly, the hub last */
                assert(obs.stopping && strstr(a, " code=0") != NULL && !obs.hub_exited);
                obs.hub_exited = i == HUB;
                obs.clean_exits++;
            }
        } else if (strcmp(ev, "CHILD_RESTART") == 0) {
            assert(sscanf(a, "name=%31s", name) == 1);
            int i = child_index(name);
            assert(i >= 0 && !obs.stopping);
            obs.restarts[i]++;
        } else if (strcmp(ev, "SYSTEM_STOPPED") == 0) {
            assert(obs.stopping && strstr(a, "sig=TERM code=0") == a && obs.stop == 0);
            obs.system_stopped++;
        } else if (strcmp(ev, "STOP") == 0) {
            obs.stop++;
        }
        return;
    }

    if (strcmp(proc, "hub") == 0) {
        char kind[16];
        bool stale = strcmp(ev, "SENSOR_STALE") == 0;
        if (stale || strcmp(ev, "SENSOR_RECOVERED") == 0) {
            assert(sscanf(a, "sensor=%15s", kind) == 1);
            int k = kind_index(kind);
            assert(k >= 0);
            assert(obs.is_stale[k] != stale); /* alternate, starting with STALE */
            obs.is_stale[k] = stale;
            if (stale)
                obs.stale[k]++;
            else
                obs.recovered[k]++;
        }
        return;
    }

    int k = strcmp(proc, "light_proc") == 0 ? 0 : strcmp(proc, "soil_proc") == 0 ? 1 : -1;
    if (k < 0)
        return;
    if (strcmp(ev, "HUB_RECONNECTED") == 0) {
        assert(strstr(a, " dropped=0") != NULL); /* the ring held the whole outage */
        obs.reconnected[k]++;
    }
    if (strcmp(ev, "STOP") == 0) {
        assert(obs.stopping && obs.stop_pid[k] == 0);
        obs.stop_pid[k] = pid;
        assert(sscanf(a, "readings=%ld heartbeats=%*u missed=%*u lost=%ld",
                      &obs.stop_readings[k], &obs.stop_lost[k]) == 2);
    }
}

static void next_line(FILE *err, char *line, size_t size)
{
    assert(fgets(line, (int)size, err) != NULL); /* supervisor must not exit */
    scan(line);
}

/* Read lines until one contains want; it is left in line. */
static void wait_for(FILE *err, const char *want, char *line, size_t size)
{
    do
        next_line(err, line, size);
    while (strstr(line, want) == NULL);
}

/* Read lines for ms; the supervisor logs a status line every second. */
static void run_for(FILE *err, long long ms)
{
    char line[1024];
    for (long long end = mono_ms() + ms; mono_ms() < end;)
        next_line(err, line, sizeof line);
}

static void remove_csvs(void)
{
    DIR *d = opendir(dirs[2]);
    if (d == NULL) {
        assert(errno == ENOENT); /* the hub has not created it yet */
        return;
    }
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

/* Start the supervisor in tmpdir and wait until both sensors have connected.
 * Its stderr, shared with its children, is returned in *err and the
 * children's pids, in table order, in pids. */
static pid_t start_system(FILE **err, long pids[CHILDREN])
{
    memset(&obs, 0, sizeof obs);
    remove_csvs(); /* only this scenario's readings */

    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t parent = getpid();
    pid_t sup = fork();
    assert(sup >= 0);
    if (sup == 0) {
        /* If a failed assert kills the test, stop the supervisor too. */
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent)
            _exit(127);
        if (dup2(pfd[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execl(prog, "supervisor", "--backend=fake", "--status-ms=1000", (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err = fdopen(pfd[0], "r");
    assert(*err != NULL);

    /* Both sensors log START only after connecting to the hub. */
    char line[1024];
    int started = 0, connected = 0;
    while (started < CHILDREN || connected < 2) {
        next_line(*err, line, sizeof line);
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

/* SIGTERM the supervisor and read its output to EOF: every child must exit
 * code=0, the hub last, then SYSTEM_STOPPED sig=TERM code=0 and STOP. */
static void stop_system(pid_t sup, FILE *err)
{
    obs.stopping = true;
    assert(kill(sup, SIGTERM) == 0);
    char line[1024];
    while (fgets(line, sizeof line, err) != NULL)
        scan(line);
    assert(fclose(err) == 0);
    assert(obs.clean_exits == CHILDREN && obs.hub_exited);
    assert(obs.system_stopped == 1 && obs.stop == 1);
    int status;
    assert(waitpid(sup, &status, 0) == sup);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Kill child i (pid) and check it is reaped and restarted at the given
 * backoff attempt; returns the new pid. */
static long kill_and_restart(FILE *err, pid_t sup, int i, long pid, int attempt)
{
    char want[128], line[1024];
    assert(kill((pid_t)pid, SIGKILL) == 0);

    assert(snprintf(want, sizeof want, "] CHILD_EXITED name=%s pid=%ld sig=KILL\n",
                    names[i], pid) < (int)sizeof want);
    wait_for(err, want, line, sizeof line);
    assert(strstr(line, " WARN supervisor[") != NULL);
    assert(kill((pid_t)pid, 0) < 0 && errno == ESRCH); /* reaped, not a zombie */
    assert(waitpid(sup, NULL, WNOHANG) == 0);          /* supervisor still running */

    assert(snprintf(want, sizeof want, "] CHILD_RESTART name=%s attempt=%d delay_ms=%ld\n",
                    names[i], attempt, 1000L << (attempt - 1)) < (int)sizeof want);
    wait_for(err, want, line, sizeof line);

    assert(snprintf(want, sizeof want, "] CHILD_STARTED name=%s pid=", names[i])
           < (int)sizeof want);
    wait_for(err, want, line, sizeof line);
    long npid;
    assert(sscanf(strstr(line, want) + strlen(want), "%ld", &npid) == 1);
    assert(npid != pid);
    assert(parent_of(npid) == (long)sup);
    return npid;
}

/* Per-sensor shape of the CSV (see the top of this file). */
struct csv_sensor {
    long rows, runs, last_run;
    long next_seq;
    long long last_mono;
};

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void check_csv_file(const char *path, struct csv_sensor cs[2])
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
        long long mono;
        char kind[16];
        long seq;
        assert(sscanf(line, "%*[^,],%lld,%15[^,],%ld,", &mono, kind, &seq) == 3);
        int k = kind_index(kind);
        assert(k >= 0 && seq >= 0);
        struct csv_sensor *c = &cs[k];
        if (mono <= c->last_mono) {
            fprintf(stderr, "fault_child_kill: %s mono_ns not increasing: %s", path, line);
            abort();
        }
        c->last_mono = mono;
        if (seq == 0) { /* a process's first reading starts a run */
            c->runs++;
            c->last_run = 0;
        } else if (c->runs == 0 || seq != c->next_seq) {
            fprintf(stderr, "fault_child_kill: %s %s seq %ld, expected %ld: %s", path,
                    kind, seq, c->runs == 0 ? 0L : c->next_seq, line);
            abort();
        }
        c->next_seq = seq + 1;
        c->last_run++;
        c->rows++;
    }
    assert(!ferror(f) && fclose(f) == 0);
}

/* Check every CSV (daily files in name order) into cs[]. */
static void check_csvs(struct csv_sensor cs[2])
{
    memset(cs, 0, 2 * sizeof *cs);
    cs[0].last_mono = cs[1].last_mono = -1;
    char *files[16];
    int n = 0;
    DIR *d = opendir(dirs[2]);
    assert(d != NULL);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        assert(n < (int)(sizeof files / sizeof files[0]));
        files[n] = malloc(512);
        assert(files[n] != NULL);
        assert(snprintf(files[n], 512, "%s/%s", dirs[2], e->d_name) < 512);
        n++;
    }
    assert(closedir(d) == 0);
    assert(n > 0);
    qsort(files, (size_t)n, sizeof files[0], cmp_str);
    for (int i = 0; i < n; i++) {
        check_csv_file(files[i], cs);
        free(files[i]);
    }
}

/* A sensor that ran throughout: one run of every reading it took. hub_kills
 * is how often it must have lost the hub. */
static void check_untouched(const struct csv_sensor *c, int k, long pid, int hub_kills)
{
    assert(obs.stop_pid[k] == pid); /* the same process all along */
    assert(obs.stop_lost[k] == hub_kills && obs.reconnected[k] == hub_kills);
    assert(obs.stale[k] == 0 || k == 0); /* light may go stale only if it recovers */
    assert(obs.stale[k] == obs.recovered[k]);
    assert(c->runs == 1);
    assert(c->rows >= 2); /* it kept reading across the fault */
    assert(c->rows == obs.stop_readings[k]);
}

/* Kill sensor i `kills` times in a row; see the top of this file. */
static void sensor_scenario(int i, int kills)
{
    int k = i - LIGHT, other = 1 - k;
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    run_for(err, SETTLE_MS);

    long pid = pids[i];
    for (int attempt = 1; attempt <= kills; attempt++)
        pid = kill_and_restart(err, sup, i, pid, attempt); /* the next kill is at once */

    char want[96], line[1024];
    assert(snprintf(want, sizeof want, " %s[%ld] START ", names[i], pid) < (int)sizeof want);
    wait_for(err, want, line, sizeof line);
    assert(snprintf(want, sizeof want, "] SENSOR_RECOVERED sensor=%s ", kinds[k])
           < (int)sizeof want);
    wait_for(err, want, line, sizeof line); /* scan() checked SENSOR_STALE came first */
    run_for(err, i == LIGHT ? AFTER_SOIL_MS : AFTER_MS);
    stop_system(sup, err);

    assert(obs.killed[i] == kills && obs.restarts[i] == kills);
    assert(obs.stale[k] == 1 && obs.recovered[k] == 1);
    for (int j = 0; j < CHILDREN; j++)
        assert(j == i || (obs.killed[j] == 0 && obs.restarts[j] == 0));
    assert(obs.stale[other] == 0);

    struct csv_sensor cs[2];
    check_csvs(cs);
    check_untouched(&cs[other], other, pids[other + LIGHT], 0);
    assert(obs.stop_pid[k] == pid && obs.stop_lost[k] == 0);
    assert(cs[k].runs >= 1 && cs[k].runs <= kills + 1);
    assert(cs[k].last_run == obs.stop_readings[k]);

    printf("fault_child_kill: %s killed %d times: stale+recovered, %ld rows in %ld runs; "
           "%s untouched, %ld rows intact\n", kinds[k], kills, cs[k].rows, cs[k].runs,
           kinds[other], cs[other].rows);
}

static void hub_scenario(void)
{
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    run_for(err, SETTLE_MS);

    long pid = kill_and_restart(err, sup, HUB, pids[HUB], 1);
    char line[1024];
    while (obs.reconnected[0] == 0 || obs.reconnected[1] == 0)
        next_line(err, line, sizeof line);
    run_for(err, AFTER_SOIL_MS);
    while (obs.is_stale[0] || obs.is_stale[1]) /* none left stale */
        next_line(err, line, sizeof line);
    assert(kill((pid_t)pid, 0) == 0);
    stop_system(sup, err);

    assert(obs.killed[HUB] == 1 && obs.restarts[HUB] == 1);
    for (int j = LIGHT; j <= SOIL; j++)
        assert(obs.killed[j] == 0 && obs.restarts[j] == 0);
    assert(obs.stale[1] == 0); /* soil's timeout is 30 s */

    struct csv_sensor cs[2];
    check_csvs(cs);
    for (int k = 0; k < 2; k++)
        check_untouched(&cs[k], k, pids[k + LIGHT], 1);

    printf("fault_child_kill: hub killed once: both sensors reconnected, light stale %d "
           "(recovered %d), light %ld and soil %ld rows intact\n",
           obs.stale[0], obs.recovered[0], cs[0].rows, cs[1].rows);
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(TIMEOUT_S); /* a missing log line must fail the test, not hang it */

    /* build/bin/tests/fault_child_kill -> build/bin/supervisor */
    const char *slash = strrchr(argv[0], '/');
    assert(slash != NULL);
    char rel[512];
    int n = snprintf(rel, sizeof rel, "%.*s/../supervisor", (int)(slash - argv[0]), argv[0]);
    assert(n > 0 && (size_t)n < sizeof rel);
    char *abs = realpath(rel, NULL);
    assert(abs != NULL);
    n = snprintf(prog, sizeof prog, "%s", abs);
    assert(n > 0 && (size_t)n < sizeof prog);
    free(abs);

    assert(mkdtemp(tmpdir) != NULL);
    assert(chdir(tmpdir) == 0);
    for (int i = 0; i < 2; i++) /* the hub creates the last one */
        assert(mkdir(dirs[i], 0755) == 0);

    sensor_scenario(LIGHT, KILLS_LIGHT);
    sensor_scenario(SOIL, KILLS_SOIL);
    hub_scenario();

    remove_csvs();
    for (int i = 2; i >= 0; i--)
        assert(rmdir(dirs[i]) == 0);
    assert(chdir("/") == 0);
    assert(rmdir(tmpdir) == 0);

    printf("fault_child_kill: all asserts passed\n");
    return 0;
}
