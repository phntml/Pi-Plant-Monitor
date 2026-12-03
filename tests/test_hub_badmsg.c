#define _GNU_SOURCE /* realpath, nanosleep */
#undef NDEBUG
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "msg.h"
#include "sock.h"

/*
 * The hub validates every message's size, type and sensor ID, logs and drops
 * malformed ones without dropping the connection, and cleans up a client
 * that closes. The test plays the sensors itself:
 *
 *   1. client A connects and sends one malformed message of each kind; each
 *      must produce a BAD_MSG line with the matching reason;
 *   2. A sends one valid light reading, then a reading claiming to be soil
 *      (sensor_id_mismatch);
 *   3. A closes: the hub logs SENSOR_DISCONNECTED and keeps running;
 *   4. client B connects and its reading is stored, proving the hub is alive;
 *   5. SIGTERM -> clean STOP, exit 0, socket removed;
 *   6. the CSV holds exactly the two valid readings.
 */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_badmsg-XXXXXX";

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

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

static void fill_reading(struct msg *m, uint32_t sensor, uint32_t seq)
{
    memset(m, 0, sizeof *m);
    m->type = MSG_READING;
    m->u.reading.sensor_id = sensor;
    m->u.reading.seq = seq;
    struct timespec rt, mt;
    assert(clock_gettime(CLOCK_REALTIME, &rt) == 0);
    assert(clock_gettime(CLOCK_MONOTONIC, &mt) == 0);
    m->u.reading.timestamp_ns = (int64_t)rt.tv_sec * 1000000000 + rt.tv_nsec;
    m->u.reading.mono_ns = (int64_t)mt.tv_sec * 1000000000 + mt.tv_nsec;
    m->u.reading.value = 50.0;
    m->u.reading.flags = MSG_FLAG_SIMULATED;
}

/* Send a raw packet of any length, bypassing sock_send's fixed size. */
static void send_raw(int fd, const void *buf, size_t len)
{
    assert(send(fd, buf, len, MSG_NOSIGNAL) == (ssize_t)len);
}

/* Count CSV rows per sensor (header excluded). */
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
            break; /* row still being written */
        char sensor[16];
        unsigned seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%u,", sensor, &seq) == 2);
        assert(seq == 0);
        if (strcmp(sensor, "light") == 0)
            (*light)++;
        else if (strcmp(sensor, "soil") == 0)
            (*soil)++;
        else
            assert(!"unexpected sensor in CSV");
    }
    assert(fclose(f) == 0);
}

/* Poll the CSV until it holds exactly these counts (5 s timeout). */
static void wait_rows(int want_light, int want_soil)
{
    int light = 0, soil = 0;
    for (int i = 0; i < 500; i++) {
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
    /* build/bin/tests/test_hub_badmsg -> build/bin */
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

    int a = sock_connect(sock);
    assert(a >= 0);
    wait_for(hub_err, "] CONNECT ", 1, NULL);

    /* 1. One malformed message of each kind; no disconnect allowed. */
    const char *no_drop = "SENSOR_DISCONNECTED";
    struct msg m;
    unsigned char big[100];

    memset(big, 0xAB, sizeof big);
    send_raw(a, big, 8); /* too short */
    wait_for(hub_err, "] BAD_MSG from=unknown reason=size", 1, no_drop);
    send_raw(a, big, sizeof big); /* too long */
    wait_for(hub_err, "] BAD_MSG from=unknown reason=size", 1, no_drop);

    memset(&m, 0, sizeof m); /* MSG_INVALID */
    assert(sock_send(a, &m) == 0);
    wait_for(hub_err, "] BAD_MSG from=unknown reason=type type=0", 1, no_drop);
    m.type = 99;
    assert(sock_send(a, &m) == 0);
    wait_for(hub_err, "] BAD_MSG from=unknown reason=type type=99", 1, no_drop);

    fill_reading(&m, 7, 0); /* unknown sensor */
    assert(sock_send(a, &m) == 0);
    wait_for(hub_err, "] BAD_MSG from=unknown reason=sensor_id sensor_id=7", 1, no_drop);

    memset(&m, 0, sizeof m);
    m.type = MSG_HEARTBEAT;
    m.u.heartbeat.pid = 1;
    m.u.heartbeat.sensor_id = 0;
    assert(sock_send(a, &m) == 0);
    wait_for(hub_err, "] BAD_MSG from=unknown reason=sensor_id sensor_id=0", 1, no_drop);

    /* 2. A valid reading latches A as light; a soil claim is then rejected. */
    fill_reading(&m, SENSOR_LIGHT, 0);
    assert(sock_send(a, &m) == 0);
    wait_rows(1, 0);
    fill_reading(&m, SENSOR_SOIL, 0);
    assert(sock_send(a, &m) == 0);
    wait_for(hub_err, "] BAD_MSG from=light reason=sensor_id_mismatch sensor_id=2", 1, no_drop);

    /* 3. A closes: clean disconnect, hub keeps running. */
    assert(close(a) == 0);
    wait_for(hub_err, "] SENSOR_DISCONNECTED sensor=light ", 1, NULL);
    assert(kill(hub, 0) == 0);
    assert(waitpid(hub, NULL, WNOHANG) == 0);

    /* 4. A new client is still served. */
    int b = sock_connect(sock);
    assert(b >= 0);
    wait_for(hub_err, "] CONNECT ", 1, NULL);
    fill_reading(&m, SENSOR_SOIL, 0);
    assert(sock_send(b, &m) == 0);
    wait_rows(1, 1);
    assert(close(b) == 0);
    wait_for(hub_err, "] SENSOR_DISCONNECTED sensor=soil ", 1, NULL);

    /* 5. Clean shutdown. */
    assert(kill(hub, SIGTERM) == 0);
    wait_for(hub_err, "] STOP", 1, NULL);
    assert(fclose(hub_err) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(access(sock, F_OK) != 0);

    /* 6. Only the two valid readings were stored. */
    int light, soil;
    count_rows(&light, &soil);
    assert(light == 1 && soil == 1);

    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_badmsg: all asserts passed\n");
    return 0;
}
