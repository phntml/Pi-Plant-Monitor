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
 * Fault test: kill -9 the hub of a running `supervisor --backend=fake`
 * HUB_KILLS times and let the supervisor restart it; both sensors must ride
 * it out by reconnecting, and the stored seqs must stay valid.
 *
 * Each kill: the supervisor logs CHILD_EXITED name=hub sig=KILL (already
 * reaped), CHILD_RESTART name=hub with the backoff attempt and delay (1, 2,
 * 4 s), and CHILD_STARTED with a new pid. Each sensor, never restarted, logs
 * HUB_LOST then HUB_RECONNECTED with dropped=0, alternating, once per kill.
 *
 * The dead hub may have held rows it had not flushed (it flushes every
 * STORE_FLUSH_ROWS rows or STORE_FLUSH_MS), which only the sensors' replay can
 * bring back. So right after each kill, while nothing writes, the test counts
 * the rows stored per sensor, and the replay must start at or before the first
 * one missing: first_seq <= stored. How many it brought back (taken before
 * HUB_LOST but not stored) is reported.
 *
 * No SEQ_GAP or BAD_MSG may be logged. A new hub counts its sensors as fresh
 * from its own start, so light (3 s timeout) may go SENSOR_STALE while it
 * reconnects after the longer outages, but only if SENSOR_RECOVERED follows;
 * soil (30 s) never may.
 *
 * At the end every child stops cleanly, each sensor's STOP reports lost= and
 * reconnects= equal to HUB_KILLS, and the CSV holds, per sensor, exactly one
 * run of seqs 0..N-1, N being its STOP readings=, with mono_ns strictly
 * increasing and every row whole: every reading once, none missing.
 */

#define CHILDREN    3
#define HUB_KILLS   3
#define FIRST_MS    12000 /* before the first kill: some rows flushed, some not */
#define BETWEEN_MS  4000  /* after the sensors reconnect, before the next kill */
#define AFTER_MS    11000 /* at the end, so soil (10 s period) reads again */
#define TIMEOUT_S   600   /* whole test; valgrind is slow */

enum { HUB, LIGHT, SOIL };
static const char *const names[CHILDREN] = { "hub", "light_proc", "soil_proc" };
static const char *const kinds[2] = { "light", "soil" }; /* sensor= values */

static char tmpdir[] = "/tmp/fault_hub_reconnect-XXXXXX";
static const char *const dirs[] = { "docs", "docs/evidence", "docs/evidence/readings" };
static char prog[512]; /* absolute path of the supervisor */

/* What the log said. Sensors are indexed 0 light, 1 soil. */
static struct obs {
    int killed[CHILDREN];   /* CHILD_EXITED ... sig=KILL */
    int restarts[CHILDREN]; /* CHILD_RESTART */
    int stale[2], recovered[2];
    bool is_stale[2];
    int hub_lost[2], reconnected[2]; /* HUB_LOST, HUB_RECONNECTED */
    long lost_seq[2];        /* seq= of the last HUB_LOST: readings taken */
    long first_seq[2];       /* first_seq= of the last HUB_RECONNECTED */
    long replayed[2];        /* replayed= summed */
    int store_recovered;     /* STORE_RECOVERED from a new hub */
    long stop_pid[2], stop_readings[2], stop_lost[2], stop_reconnects[2];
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

static _Noreturn void fail_line(const char *why, const char *line)
{
    fprintf(stderr, "fault_hub_reconnect: %s: %s", why, line);
    abort();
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
        char name[32];
        if (strcmp(ev, "CHILD_EXITED") == 0) {
            assert(sscanf(a, "name=%31s", name) == 1);
            int i = child_index(name);
            assert(i >= 0);
            if (strstr(a, " sig=KILL") != NULL) {
                if (obs.stopping || i != HUB)
                    fail_line("only the hub may be killed", line);
                obs.killed[i]++;
            } else { /* only at the end, and cleanly, the hub last */
                if (!obs.stopping || strstr(a, " code=0") == NULL || obs.hub_exited)
                    fail_line("unclean exit", line);
                obs.hub_exited = i == HUB;
                obs.clean_exits++;
            }
        } else if (strcmp(ev, "CHILD_RESTART") == 0) {
            assert(sscanf(a, "name=%31s", name) == 1);
            int i = child_index(name);
            if (i != HUB || obs.stopping)
                fail_line("only the hub may be restarted", line);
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
            if (obs.is_stale[k] == stale) /* alternate, starting with STALE */
                fail_line("SENSOR_STALE/RECOVERED out of order", line);
            obs.is_stale[k] = stale;
            if (stale)
                obs.stale[k]++;
            else
                obs.recovered[k]++;
        }
        if (strcmp(ev, "STORE_RECOVERED") == 0)
            obs.store_recovered++;
        return;
    }

    int k = strcmp(proc, "light_proc") == 0 ? 0 : strcmp(proc, "soil_proc") == 0 ? 1 : -1;
    if (k < 0)
        return;
    if (strcmp(ev, "HUB_LOST") == 0) {
        if (obs.hub_lost[k] != obs.reconnected[k])
            fail_line("HUB_LOST twice without HUB_RECONNECTED", line);
        if (obs.hub_lost[k] >= obs.killed[HUB])
            fail_line("HUB_LOST without a hub kill", line);
        assert(sscanf(a, "socket=%*s seq=%ld", &obs.lost_seq[k]) == 1);
        obs.hub_lost[k]++;
    } else if (strcmp(ev, "HUB_RECONNECTED") == 0) {
        if (obs.reconnected[k] + 1 != obs.hub_lost[k])
            fail_line("HUB_RECONNECTED without HUB_LOST", line);
        long replayed, dropped;
        assert(sscanf(a, "socket=%*s attempts=%*u down_ms=%*d replayed=%ld first_seq=%ld "
                      "dropped=%ld", &replayed, &obs.first_seq[k], &dropped) == 3);
        if (dropped != 0) /* the ring held the whole outage */
            fail_line("readings dropped", line);
        obs.replayed[k] += replayed;
        obs.reconnected[k]++;
    } else if (strcmp(ev, "STOP") == 0) {
        assert(obs.stopping && obs.stop_pid[k] == 0);
        obs.stop_pid[k] = pid;
        assert(sscanf(a, "readings=%ld heartbeats=%*u missed=%*u lost=%ld reconnects=%ld",
                      &obs.stop_readings[k], &obs.stop_lost[k], &obs.stop_reconnects[k]) == 3);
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

/* The CSVs, daily files in name order, as a malloc'd array; returns the count. */
static int list_csvs(char *files[], int max)
{
    int n = 0;
    DIR *d = opendir(dirs[2]);
    if (d == NULL) {
        assert(errno == ENOENT); /* the hub has not created it yet */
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
    for (int i = 1; i < n; i++) /* insertion sort: a handful of names */
        for (int j = i; j > 0 && strcmp(files[j - 1], files[j]) > 0; j--) {
            char *t = files[j];
            files[j] = files[j - 1];
            files[j - 1] = t;
        }
    return n;
}

static void remove_csvs(void)
{
    char *files[16];
    int n = list_csvs(files, 16);
    for (int i = 0; i < n; i++) {
        assert(unlink(files[i]) == 0);
        free(files[i]);
    }
}

/* Rows stored per sensor, by a dead hub: one past the highest seq in a whole
 * row (seqs are checked to be contiguous at the end). A partial last row, cut
 * off by the kill, does not count; the next hub removes it. */
static void count_stored(long stored[2])
{
    stored[0] = stored[1] = 0;
    char *files[16];
    int n = list_csvs(files, 16);
    for (int i = 0; i < n; i++) {
        FILE *f = fopen(files[i], "r");
        assert(f != NULL);
        char line[256], kind[16];
        long seq;
        while (fgets(line, sizeof line, f) != NULL) {
            size_t len = strlen(line);
            if (len == 0 || line[len - 1] != '\n')
                continue; /* partial */
            if (sscanf(line, "%*[^,],%*[^,],%15[^,],%ld,", kind, &seq) != 2)
                continue; /* header */
            int k = kind_index(kind);
            assert(k >= 0);
            if (seq + 1 > stored[k])
                stored[k] = seq + 1;
        }
        assert(!ferror(f) && fclose(f) == 0);
        free(files[i]);
    }
}

/* Start the supervisor in tmpdir and wait until both sensors have connected.
 * Its stderr, shared with its children, is returned in *err and the
 * children's pids, in table order, in pids. */
static pid_t start_system(FILE **err, long pids[CHILDREN])
{
    memset(&obs, 0, sizeof obs);
    remove_csvs();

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

/* Kill the hub (pid); once it is reaped, count what it stored into stored[];
 * then check it is restarted at the given backoff attempt. Returns the new
 * pid. */
static long kill_hub(FILE *err, pid_t sup, long pid, int attempt, long stored[2])
{
    char want[128], line[1024];
    assert(kill((pid_t)pid, SIGKILL) == 0);

    assert(snprintf(want, sizeof want, "] CHILD_EXITED name=hub pid=%ld sig=KILL\n", pid)
           < (int)sizeof want);
    wait_for(err, want, line, sizeof line);
    assert(strstr(line, " WARN supervisor[") != NULL);
    assert(kill((pid_t)pid, 0) < 0 && errno == ESRCH); /* reaped, not a zombie */
    assert(waitpid(sup, NULL, WNOHANG) == 0);          /* supervisor still running */
    count_stored(stored); /* the next hub starts no sooner than 1 s from now */

    assert(snprintf(want, sizeof want, "] CHILD_RESTART name=hub attempt=%d delay_ms=%ld\n",
                    attempt, 1000L << (attempt - 1)) < (int)sizeof want);
    wait_for(err, want, line, sizeof line);

    const char *started = "] CHILD_STARTED name=hub pid=";
    wait_for(err, started, line, sizeof line);
    long npid;
    assert(sscanf(strstr(line, started) + strlen(started), "%ld", &npid) == 1);
    assert(npid != pid);
    assert(parent_of(npid) == (long)sup);
    return npid;
}

/* Per-sensor shape of the CSV. */
struct csv_sensor {
    long rows, runs, next_seq;
    long long last_mono;
};

static void check_csv_file(const char *path, struct csv_sensor cs[2])
{
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    assert(fgets(line, sizeof line, f) != NULL);
    assert(strcmp(line, "wall_time,mono_ns,sensor,seq,value,flags\n") == 0);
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
        assert(sscanf(line, "%*[^,],%lld,%15[^,],%ld,", &mono, kind, &seq) == 3);
        int k = kind_index(kind);
        assert(k >= 0 && seq >= 0);
        struct csv_sensor *c = &cs[k];
        if (mono <= c->last_mono)
            fail_line("mono_ns not increasing", line);
        c->last_mono = mono;
        if (seq == 0)
            c->runs++;
        else if (c->runs == 0 || seq != c->next_seq)
            fail_line("seq out of sequence", line);
        c->next_seq = seq + 1;
        c->rows++;
    }
    assert(!ferror(f) && fclose(f) == 0);
}

static void check_csvs(struct csv_sensor cs[2])
{
    memset(cs, 0, 2 * sizeof *cs);
    cs[0].last_mono = cs[1].last_mono = -1;
    char *files[16];
    int n = list_csvs(files, 16);
    assert(n > 0);
    for (int i = 0; i < n; i++) {
        check_csv_file(files[i], cs);
        free(files[i]);
    }
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(TIMEOUT_S); /* a missing log line must fail the test, not hang it */

    /* build/bin/tests/fault_hub_reconnect -> build/bin/supervisor */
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

    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    run_for(err, FIRST_MS);

    long hub = pids[HUB], restored[2] = { 0, 0 };
    char line[1024];
    for (int kill_no = 1; kill_no <= HUB_KILLS; kill_no++) {
        long stored[2];
        hub = kill_hub(err, sup, hub, kill_no, stored);
        while (obs.reconnected[0] < kill_no || obs.reconnected[1] < kill_no)
            next_line(err, line, sizeof line);
        for (int k = 0; k < 2; k++) {
            assert(obs.hub_lost[k] == kill_no);
            fprintf(stderr, "fault_hub_reconnect: kill %d %s: stored=%ld lost_seq=%ld "
                    "first_seq=%ld\n", kill_no, kinds[k], stored[k], obs.lost_seq[k],
                    obs.first_seq[k]);
            /* The replay starts at or before the first reading not stored. */
            assert(obs.first_seq[k] <= stored[k]);
            assert(obs.lost_seq[k] >= stored[k]);
            restored[k] += obs.lost_seq[k] - stored[k];
        }
        run_for(err, kill_no < HUB_KILLS ? BETWEEN_MS : AFTER_MS);
    }
    while (obs.is_stale[0] || obs.is_stale[1]) /* none left stale */
        next_line(err, line, sizeof line);
    assert(kill((pid_t)hub, 0) == 0);
    stop_system(sup, err);

    assert(obs.killed[HUB] == HUB_KILLS && obs.restarts[HUB] == HUB_KILLS);
    assert(obs.stale[1] == 0); /* soil's timeout is 30 s */
    struct csv_sensor cs[2];
    check_csvs(cs);
    for (int k = 0; k < 2; k++) {
        assert(obs.stop_pid[k] == pids[k + LIGHT]); /* never restarted */
        assert(obs.hub_lost[k] == HUB_KILLS && obs.reconnected[k] == HUB_KILLS);
        assert(obs.stop_lost[k] == HUB_KILLS && obs.stop_reconnects[k] == HUB_KILLS);
        assert(obs.stale[k] == obs.recovered[k]);
        assert(cs[k].runs == 1);
        assert(cs[k].rows >= 2);
        assert(cs[k].rows == obs.stop_readings[k]); /* seqs 0..N-1, each once */
    }

    printf("fault_hub_reconnect: hub killed %d times, %d partial rows repaired\n",
           HUB_KILLS, obs.store_recovered);
    for (int k = 0; k < 2; k++)
        printf("fault_hub_reconnect: %s: %d HUB_LOST / %d HUB_RECONNECTED, %ld replayed, "
               "%ld unstored rows restored by replay, stale %d (recovered %d), "
               "rows 0..%ld intact\n", kinds[k], obs.hub_lost[k], obs.reconnected[k],
               obs.replayed[k], restored[k], obs.stale[k], obs.recovered[k], cs[k].rows - 1);

    remove_csvs();
    for (int i = 2; i >= 0; i--)
        assert(rmdir(dirs[i]) == 0);
    assert(chdir("/") == 0);
    assert(rmdir(tmpdir) == 0);

    printf("fault_hub_reconnect: no SEQ_GAP; all asserts passed\n");
    return 0;
}
