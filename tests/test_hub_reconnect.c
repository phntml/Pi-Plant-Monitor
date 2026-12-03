#define _GNU_SOURCE /* realpath, nanosleep */
#undef NDEBUG
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * A sensor survives the hub being killed and restarted:
 *
 *   1. hub + light_proc (fake backend, 100 ms period); wait until the CSV
 *      holds some light rows;
 *   2. SIGKILL the hub (its socket file is left behind): the sensor logs
 *      HUB_LOST and keeps sampling;
 *   3. after ~400 ms (so the 100/200/400 ms backoff fails more than once)
 *      append a partial row to the CSV, as if the hub had died mid-write, and
 *      start a new hub on the same socket path and CSV; it must log
 *      STORE_RECOVERED and bind over the stale socket;
 *   4. the sensor logs HUB_RECONNECTED attempts>=2 dropped=0;
 *   5. SIGTERM the sensor: exit 0; the new hub logs no SEQ_GAP or BAD_MSG,
 *      and SENSOR_DISCONNECTED reports seq_gaps=0 seq_missed=0; SIGTERM the
 *      hub: exit 0;
 *   6. the CSV has one header and only complete rows, and every light seq from
 *      0 to the last one appears exactly once: replayed readings that were
 *      already stored are dropped.
 */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_reconnect-XXXXXX";

/* Start bin/<prog> in tmpdir with up to 3 args; stderr to a FILE *. */
static pid_t spawn(const char *prog, const char *const args[3], FILE **err)
{
    char path[600];
    int n = snprintf(path, sizeof path, "%s/%s", bindir, prog);
    assert(n > 0 && (size_t)n < sizeof path);
    assert(access(path, X_OK) == 0);

    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        if (dup2(pfd[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        if (chdir(tmpdir) < 0)
            _exit(127);
        execl(path, prog, args[0], args[1], args[2], (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err = fdopen(pfd[0], "r");
    assert(*err != NULL);
    return pid;
}

/*
 * Read lines from `err` until one contains `needle`; copy it to out (may be
 * NULL). Fails on EOF or on any line on the way containing `bad1`/`bad2`.
 */
static void wait_for(FILE *err, const char *needle, const char *bad1, const char *bad2,
                     char *out, size_t outsz)
{
    char line[1024];
    for (;;) {
        assert(fgets(line, sizeof line, err) != NULL); /* process must not exit */
        fputs(line, stderr);
        assert(bad1 == NULL || strstr(line, bad1) == NULL);
        assert(bad2 == NULL || strstr(line, bad2) == NULL);
        if (strstr(line, needle) != NULL) {
            if (out != NULL)
                assert(snprintf(out, outsz, "%s", line) < (int)outsz);
            return;
        }
    }
}

static int wait_exit(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

#define MAX_SEQ 4096

struct csv_scan {
    int headers;
    int rows;
    unsigned max_seq;
    unsigned char seen[MAX_SEQ];
};

static void scan_csv(struct csv_scan *cs)
{
    memset(cs, 0, sizeof *cs);
    char path[64];
    assert(snprintf(path, sizeof path, "%s/r.csv", tmpdir) < (int)sizeof path);
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    while (fgets(line, sizeof line, f) != NULL) {
        assert(strchr(line, '\n') != NULL);
        if (strncmp(line, "wall_time,", 10) == 0) {
            cs->headers++;
            continue;
        }
        char sensor[16];
        unsigned seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%u,", sensor, &seq) == 2);
        assert(strcmp(sensor, "light") == 0);
        assert(seq < MAX_SEQ);
        cs->seen[seq] = 1;
        if (seq > cs->max_seq)
            cs->max_seq = seq;
        cs->rows++;
    }
    assert(fclose(f) == 0);
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(120); /* never hang the suite */

    /* build/bin/tests/test_hub_reconnect -> build/bin */
    const char *slash = strrchr(argv[0], '/');
    assert(slash != NULL);
    int n = snprintf(bindir, sizeof bindir, "%.*s/..", (int)(slash - argv[0]), argv[0]);
    assert(n > 0 && (size_t)n < sizeof bindir);
    char *abs = realpath(bindir, NULL);
    assert(abs != NULL);
    n = snprintf(bindir, sizeof bindir, "%s", abs);
    assert(n > 0 && (size_t)n < sizeof bindir);
    free(abs);
    assert(mkdtemp(tmpdir) != NULL);

    static struct csv_scan cs;
    const char *hub_args[3] = { "--socket=h.sock", "--csv=r.csv", NULL };
    const char *sensor_args[3] = { "--backend=fake", "--socket=h.sock", "--period-ms=100" };

    /* 1. Hub and sensor running; some rows reach the CSV. */
    FILE *hub_err;
    pid_t hub = spawn("hub", hub_args, &hub_err);
    wait_for(hub_err, "] START ", NULL, NULL, NULL, 0);
    FILE *sens_err;
    pid_t sensor = spawn("light_proc", sensor_args, &sens_err);
    wait_for(hub_err, "] CONNECT ", NULL, NULL, NULL, 0);
    for (int i = 0;; i++) {
        assert(i < 1000); /* 10 s */
        scan_csv(&cs);
        if (cs.rows >= 5)
            break;
        sleep_ms(10);
    }

    /* 2. Kill the hub outright: no cleanup, stale socket file left. */
    assert(kill(hub, SIGKILL) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFSIGNALED(status));
    assert(fclose(hub_err) == 0);
    wait_for(sens_err, "] HUB_LOST socket=h.sock ", NULL, NULL, NULL, 0);

    /* 3. Restart after a few failed attempts, over the stale socket. */
    sleep_ms(400);
    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    FILE *f = fopen(csv, "a");
    assert(f != NULL);
    assert(fputs("2026-11-25T18:03", f) >= 0);
    assert(fclose(f) == 0);
    hub = spawn("hub", hub_args, &hub_err);
    wait_for(hub_err, "] STORE_RECOVERED bytes=16 csv=r.csv\n", "] START ", NULL, NULL, 0);
    wait_for(hub_err, "] START ", "STORE_RECOVERED", NULL, NULL, 0);

    /* 4. Reconnected after backing off, nothing lost from the ring. */
    char line[1024];
    wait_for(sens_err, "] HUB_RECONNECTED ", NULL, NULL, line, sizeof line);
    const char *p = strstr(line, " attempts=");
    assert(p != NULL);
    assert(atoi(p + 10) >= 2);
    assert(strstr(line, " dropped=0\n") != NULL);

    /* 5. Run a while, then stop both cleanly; the new hub saw no gaps. */
    sleep_ms(1000);
    assert(kill(sensor, SIGTERM) == 0);
    wait_for(sens_err, "] STOP ", NULL, NULL, NULL, 0);
    assert(fclose(sens_err) == 0);
    assert(wait_exit(sensor) == 0);

    wait_for(hub_err, "] SENSOR_DISCONNECTED sensor=light ", "SEQ_GAP", "BAD_MSG",
             line, sizeof line);
    assert(strstr(line, " seq_gaps=0 seq_missed=0\n") != NULL);
    assert(kill(hub, SIGTERM) == 0);
    wait_for(hub_err, "] STOP", "SEQ_GAP", "BAD_MSG", NULL, 0);
    assert(fclose(hub_err) == 0);
    assert(wait_exit(hub) == 0);

    /* 6. One header, and no seq missing or repeated across the kill. */
    scan_csv(&cs);
    assert(cs.headers == 1);
    assert(cs.max_seq >= 20); /* readings from both hubs */
    for (unsigned s = 0; s <= cs.max_seq; s++) {
        if (!cs.seen[s])
            fprintf(stderr, "missing light seq %u\n", s);
        assert(cs.seen[s]);
    }
    assert(cs.rows == (int)cs.max_seq + 1);

    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_reconnect: all asserts passed (seq 0..%u, %d rows)\n", cs.max_seq,
           cs.rows);
    return 0;
}
