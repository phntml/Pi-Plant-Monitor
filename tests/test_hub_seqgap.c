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

#include "msg.h"
#include "sock.h"

/*
 * The hub checks each reading's seq against the last one from that sensor,
 * logs SEQ_GAP with the missing range for a skip, and reports totals when the
 * sensor disconnects. The test plays the sensors itself:
 *
 *   1. client A (soil) sends seq 0..9 with no gaps: no SEQ_GAP line, and
 *      SENSOR_DISCONNECTED reports seq_gaps=0 seq_missed=0;
 *   2. client B (light) sends 0,1,2,6 -> SEQ_GAP missing=3-5; then 7 (no gap),
 *      9 -> SEQ_GAP missing=8-8; then 5 -> BAD_MSG reason=seq_regress;
 *      on close, SENSOR_DISCONNECTED reports seq_gaps=2 seq_missed=4;
 *   3. client C (light, a restarted sensor) starts again at 0: no gap;
 *   4. client D (light, a sensor reconnecting after a hub restart) starts
 *      mid-sequence at 40, 41, 42: the first reading sets the start, no gap;
 *   5. SIGTERM -> clean STOP, exit 0;
 *   6. the CSV holds every reading except the regressed one.
 */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_seqgap-XXXXXX";

static pid_t spawn_hub(int *err_fd)
{
    char path[600];
    int n = snprintf(path, sizeof path, "%s/hub", bindir);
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
        execl(path, "hub", "--socket=h.sock", "--csv=r.csv", "--flush-ms=1",
              (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err_fd = pfd[0];
    return pid;
}

/* Read the hub's stderr until a line contains `needle` `times` times.
 * Fails if any line read on the way contains `forbidden` (may be NULL). */
static void wait_for(FILE *hub_err, const char *needle, int times, const char *forbidden)
{
    char line[1024];
    int seen = 0;
    while (seen < times) {
        assert(fgets(line, sizeof line, hub_err) != NULL); /* hub must not exit */
        fputs(line, stderr);
        if (forbidden != NULL)
            assert(strstr(line, forbidden) == NULL);
        if (strstr(line, needle) != NULL)
            seen++;
    }
}

/* Wait for the SENSOR_DISCONNECTED line for `sensor` and check its totals.
 * Fails on any SEQ_GAP line read on the way. */
static void wait_disconnect(FILE *hub_err, const char *sensor, unsigned gaps, unsigned missed)
{
    char needle[64], totals[64], line[1024];
    assert(snprintf(needle, sizeof needle, "] SENSOR_DISCONNECTED sensor=%s ", sensor)
           < (int)sizeof needle);
    assert(snprintf(totals, sizeof totals, " seq_gaps=%u seq_missed=%u\n", gaps, missed)
           < (int)sizeof totals);
    for (;;) {
        assert(fgets(line, sizeof line, hub_err) != NULL);
        fputs(line, stderr);
        assert(strstr(line, "SEQ_GAP") == NULL);
        if (strstr(line, needle) != NULL) {
            assert(strstr(line, totals) != NULL);
            return;
        }
    }
}

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

static void send_reading(int fd, uint32_t sensor, uint32_t seq)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_READING;
    m.u.reading.sensor_id = sensor;
    m.u.reading.seq = seq;
    struct timespec rt, mt;
    assert(clock_gettime(CLOCK_REALTIME, &rt) == 0);
    assert(clock_gettime(CLOCK_MONOTONIC, &mt) == 0);
    m.u.reading.timestamp_ns = (int64_t)rt.tv_sec * 1000000000 + rt.tv_nsec;
    m.u.reading.mono_ns = (int64_t)mt.tv_sec * 1000000000 + mt.tv_nsec;
    m.u.reading.value = 50.0;
    m.u.reading.flags = MSG_FLAG_SIMULATED;
    assert(sock_send(fd, &m) == 0);
}

#define MAX_ROWS 32

/* Read the CSV (header excluded): soil row count and light seqs in order. */
static void read_rows(int *soil, unsigned *light_seqs, int *nlight)
{
    char path[64];
    assert(snprintf(path, sizeof path, "%s/r.csv", tmpdir) < (int)sizeof path);
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    assert(fgets(line, sizeof line, f) != NULL); /* header */
    *soil = *nlight = 0;
    while (fgets(line, sizeof line, f) != NULL) {
        if (strchr(line, '\n') == NULL)
            break; /* row still being written */
        char sensor[16];
        unsigned seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%u,", sensor, &seq) == 2);
        if (strcmp(sensor, "soil") == 0) {
            assert(seq == (unsigned)*soil); /* soil was sent with no gaps */
            (*soil)++;
        } else if (strcmp(sensor, "light") == 0) {
            assert(*nlight < MAX_ROWS);
            light_seqs[(*nlight)++] = seq;
        } else {
            assert(!"unexpected sensor in CSV");
        }
    }
    assert(fclose(f) == 0);
}

/* Poll the CSV until it holds exactly these rows (5 s timeout). */
static void wait_rows(int want_soil, const unsigned *want_light, int want_nlight)
{
    int soil = 0, nlight = 0;
    unsigned light[MAX_ROWS];
    for (int i = 0; i < 500; i++) {
        read_rows(&soil, light, &nlight);
        if (soil == want_soil && nlight == want_nlight) {
            for (int k = 0; k < nlight; k++)
                assert(light[k] == want_light[k]);
            return;
        }
        assert(soil <= want_soil && nlight <= want_nlight);
        sleep_ms(10);
    }
    fprintf(stderr, "rows: soil=%d/%d light=%d/%d\n", soil, want_soil, nlight, want_nlight);
    assert(!"timed out waiting for rows");
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_hub_seqgap -> build/bin */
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
    char sock[64];
    assert(snprintf(sock, sizeof sock, "%s/h.sock", tmpdir) < (int)sizeof sock);

    int hub_err_fd;
    pid_t hub = spawn_hub(&hub_err_fd);
    FILE *hub_err = fdopen(hub_err_fd, "r");
    assert(hub_err != NULL);
    wait_for(hub_err, "] START ", 1, NULL);

    /* 1. Normal operation: contiguous seqs, zero gaps. */
    int a = sock_connect(sock);
    assert(a >= 0);
    wait_for(hub_err, "] CONNECT ", 1, NULL);
    for (uint32_t s = 0; s < 10; s++)
        send_reading(a, SENSOR_SOIL, s);
    wait_rows(10, NULL, 0);
    assert(close(a) == 0);
    wait_disconnect(hub_err, "soil", 0, 0);

    /* 2. Gaps and a regression from one light client. */
    int b = sock_connect(sock);
    assert(b >= 0);
    wait_for(hub_err, "] CONNECT ", 1, "SEQ_GAP");
    for (uint32_t s = 0; s < 3; s++)
        send_reading(b, SENSOR_LIGHT, s);
    const unsigned l1[] = { 0, 1, 2 };
    wait_rows(10, l1, 3);

    send_reading(b, SENSOR_LIGHT, 6);
    wait_for(hub_err,
             "] SEQ_GAP sensor=light expected=3 got=6 missing=3-5 count=3 total=3",
             1, NULL);

    send_reading(b, SENSOR_LIGHT, 7); /* back in step: no gap */
    send_reading(b, SENSOR_LIGHT, 9);
    wait_for(hub_err,
             "] SEQ_GAP sensor=light expected=8 got=9 missing=8-8 count=1 total=4",
             1, "got=7");

    send_reading(b, SENSOR_LIGHT, 5);
    wait_for(hub_err, "] BAD_MSG from=light reason=seq_regress expected=10 got=5", 1, NULL);
    const unsigned l2[] = { 0, 1, 2, 6, 7, 9 };
    wait_rows(10, l2, 6);

    assert(close(b) == 0);
    wait_disconnect(hub_err, "light", 2, 4);

    /* 3. A restarted light sensor starts again at 0: no gap. */
    int c = sock_connect(sock);
    assert(c >= 0);
    wait_for(hub_err, "] CONNECT ", 1, "SEQ_GAP");
    send_reading(c, SENSOR_LIGHT, 0);
    send_reading(c, SENSOR_LIGHT, 1);
    const unsigned l3[] = { 0, 1, 2, 6, 7, 9, 0, 1 };
    wait_rows(10, l3, 8);
    assert(close(c) == 0);
    wait_disconnect(hub_err, "light", 0, 0);

    /* 4. A reconnecting sensor continues its sequence: no gap. */
    int d = sock_connect(sock);
    assert(d >= 0);
    wait_for(hub_err, "] CONNECT ", 1, "SEQ_GAP");
    for (uint32_t s = 40; s < 43; s++)
        send_reading(d, SENSOR_LIGHT, s);
    const unsigned l4[] = { 0, 1, 2, 6, 7, 9, 0, 1, 40, 41, 42 };
    wait_rows(10, l4, 11);
    assert(close(d) == 0);
    wait_disconnect(hub_err, "light", 0, 0);

    /* 5. Clean shutdown. */
    assert(kill(hub, SIGTERM) == 0);
    wait_for(hub_err, "] STOP", 1, "SEQ_GAP");
    assert(fclose(hub_err) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(access(sock, F_OK) != 0);

    /* 6. Every reading but the regressed one was stored. */
    wait_rows(10, l4, 11);

    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_seqgap: all asserts passed\n");
    return 0;
}
