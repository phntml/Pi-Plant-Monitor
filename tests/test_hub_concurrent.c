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
 * The hub serves several clients from one epoll loop without blocking on any
 * of them. The test plays two sensors itself (A = light, B = soil):
 *
 *   1. both connect and stay connected;
 *   2. A sends once and goes quiet; B's readings must still reach the CSV;
 *   3. A and B send interleaved;
 *   4. A stays silent past --stale-ms while B keeps sending: the hub's timer
 *      flags A (HEARTBEAT_MISSED) and never B; A speaks again -> recovered=1.
 *      The CSV is written in batches, up to one tick behind (--flush-ms=1),
 *      so while the test waits for rows here B sends heartbeats like a real
 *      sensor;
 *   5. both disconnect, SIGTERM -> clean STOP, exit 0, socket removed;
 *   6. the CSV holds every reading from both, in seq order per sensor.
 */

#define STALE_MS   500
#define B_BURST    10 /* step 2 */
#define INTERLEAVE 10 /* step 3, per sensor */
#define B_KEEPALIVE 20 /* step 4, one per 50 ms = 1 s of silence from A */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_concurrent-XXXXXX";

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
        char stale[32];
        snprintf(stale, sizeof stale, "--stale-ms=%d", STALE_MS);
        execl(path, "hub", "--socket=h.sock", "--csv=r.csv", stale, "--flush-ms=1",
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
    m.u.reading.value = sensor == SENSOR_LIGHT ? 100.0 + seq : 40.0 + seq;
    m.u.reading.flags = MSG_FLAG_SIMULATED;
    assert(sock_send(fd, &m) == 0);
}

static void send_heartbeat(int fd, uint32_t sensor)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_HEARTBEAT;
    m.u.heartbeat.pid = (int32_t)getpid();
    m.u.heartbeat.sensor_id = sensor;
    assert(sock_send(fd, &m) == 0);
}

/* Count CSV rows for each sensor, asserting seq is in order with no gaps. */
static void count_rows(int *light, int *soil)
{
    char path[64];
    assert(snprintf(path, sizeof path, "%s/r.csv", tmpdir) < (int)sizeof path);
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[256];
    assert(fgets(line, sizeof line, f) != NULL); /* header */
    *light = *soil = 0;
    while (fgets(line, sizeof line, f) != NULL) {
        if (strchr(line, '\n') == NULL)
            break; /* row still being written; count it next time */
        char sensor[16];
        unsigned seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%u,", sensor, &seq) == 2);
        int *k = strcmp(sensor, "light") == 0 ? light : soil;
        if (k == soil)
            assert(strcmp(sensor, "soil") == 0);
        assert(seq == (unsigned)*k);
        (*k)++;
    }
    assert(fclose(f) == 0);
}

/* Poll the CSV until it holds exactly these counts (5 s timeout). If
 * keepalive_fd >= 0, send a soil heartbeat on it every 100 ms meanwhile. */
static void wait_rows(int want_light, int want_soil, int keepalive_fd)
{
    int light = 0, soil = 0;
    for (int i = 0; i < 500; i++) {
        if (keepalive_fd >= 0 && i % 10 == 0)
            send_heartbeat(keepalive_fd, SENSOR_SOIL);
        count_rows(&light, &soil);
        if (light == want_light && soil == want_soil)
            return;
        assert(light <= want_light && soil <= want_soil);
        sleep_ms(10);
    }
    fprintf(stderr, "rows: light=%d/%d soil=%d/%d\n", light, want_light, soil, want_soil);
    assert(!"timed out waiting for rows");
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_hub_concurrent -> build/bin */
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

    /* 1. Two simultaneous connections. */
    int a = sock_connect(sock);
    int b = sock_connect(sock);
    assert(a >= 0 && b >= 0);
    wait_for(hub_err, "] CONNECT ", 2, NULL);

    /* 2. A sends once, then idles while B sends a burst. */
    uint32_t a_seq = 0, b_seq = 0;
    send_reading(a, SENSOR_LIGHT, a_seq++);
    for (int i = 0; i < B_BURST; i++)
        send_reading(b, SENSOR_SOIL, b_seq++);
    wait_rows((int)a_seq, (int)b_seq, -1);

    /* 3. Interleaved sends. */
    for (int i = 0; i < INTERLEAVE; i++) {
        send_reading(a, SENSOR_LIGHT, a_seq++);
        send_reading(b, SENSOR_SOIL, b_seq++);
    }
    wait_rows((int)a_seq, (int)b_seq, -1);

    /* 4. A goes silent past the stale threshold; B keeps talking. */
    for (int i = 0; i < B_KEEPALIVE; i++) {
        send_reading(b, SENSOR_SOIL, b_seq++);
        sleep_ms(50);
    }
    wait_rows((int)a_seq, (int)b_seq, b);
    wait_for(hub_err, "] HEARTBEAT_MISSED sensor=light ", 1, "HEARTBEAT_MISSED sensor=soil");
    send_reading(a, SENSOR_LIGHT, a_seq++);
    wait_for(hub_err, "recovered=1", 1, "HEARTBEAT_MISSED sensor=soil");
    wait_rows((int)a_seq, (int)b_seq, b);

    /* 5. Disconnect both, stop the hub. */
    assert(close(a) == 0);
    assert(close(b) == 0);
    wait_for(hub_err, "] SENSOR_DISCONNECTED ", 2, "HEARTBEAT_MISSED sensor=soil");
    assert(kill(hub, SIGTERM) == 0);
    wait_for(hub_err, "] STOP", 1, NULL);
    assert(fclose(hub_err) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(access(sock, F_OK) != 0); /* hub removed its socket */

    /* 6. Every reading from both sensors, in order. */
    int light, soil;
    count_rows(&light, &soil);
    assert(light == (int)a_seq && soil == (int)b_seq);

    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_concurrent: all asserts passed\n");
    return 0;
}
