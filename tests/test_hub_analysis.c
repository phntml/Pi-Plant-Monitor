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
 * The analysis engine running inside the real hub. The test plays both
 * sensors (real, not SIMULATED, readings; heartbeats announce a 1 s period,
 * so the hub's stale timeout is 3 s) and reads the hub's log:
 *
 *   1. soil jumps from 30 % to 61 %: WATERING_DETECTED with its size;
 *   2. soil sends only ERROR readings: both diagnoses go UNKNOWN with
 *      reason=soil_offline; a good reading: recovered=1 for both;
 *   3. light goes silent: once the hub calls it stale, only over_watered is
 *      UNKNOWN, reason=light_offline; light back: recovered=1;
 *   4. SIMULATED readings (the fake backend's) never count: a synthetic jump
 *      logs no watering.
 */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_analysis-XXXXXX";
static FILE *hub_err;

static pid_t spawn_hub(void)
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
        if (dup2(pfd[1], STDERR_FILENO) < 0 || chdir(tmpdir) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execl(path, "hub", "--socket=h.sock", "--csv=r.csv", (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    hub_err = fdopen(pfd[0], "r");
    assert(hub_err != NULL);
    return pid;
}

/* Read the hub's log until a line contains needle; copy it to out (may be
 * NULL). A line containing `never` (may be NULL) on the way is a failure. */
static void wait_for(const char *needle, const char *never, char *out, size_t outsz)
{
    char line[1024];
    for (;;) {
        assert(fgets(line, sizeof line, hub_err) != NULL); /* hub must not exit */
        fputs(line, stderr);
        if (strstr(line, needle) != NULL) {
            if (out != NULL)
                assert(snprintf(out, outsz, "%s", line) < (int)outsz);
            return;
        }
        assert(never == NULL || strstr(line, never) == NULL);
    }
}

static int64_t clock_ns(clockid_t id)
{
    struct timespec ts;
    assert(clock_gettime(id, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

struct fake {
    int fd;
    uint32_t id;
    uint32_t seq;
};

static void heartbeat(struct fake *f)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_HEARTBEAT;
    m.u.heartbeat.pid = (int32_t)getpid();
    m.u.heartbeat.sensor_id = f->id;
    m.u.heartbeat.period_ms = 1000;
    assert(sock_send(f->fd, &m) == 0);
}

static void reading(struct fake *f, double value, uint32_t flags)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_READING;
    m.u.reading.sensor_id = f->id;
    m.u.reading.seq = f->seq++;
    m.u.reading.timestamp_ns = clock_ns(CLOCK_REALTIME);
    m.u.reading.mono_ns = clock_ns(CLOCK_MONOTONIC);
    m.u.reading.value = value;
    m.u.reading.flags = flags;
    assert(sock_send(f->fd, &m) == 0);
}

/* A child that keeps f alive (heartbeat and a reading of v every 200 ms)
 * until killed. f's fd must not be used by the parent afterwards. */
static pid_t keep_alive(struct fake *f, double v)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        for (;;) {
            heartbeat(f);
            reading(f, v, 0);
            sleep_ms(200);
        }
    }
    return pid;
}

static void stop_child(pid_t pid)
{
    int status;
    assert(kill(pid, SIGKILL) == 0);
    assert(waitpid(pid, &status, 0) == pid);
}

static void connect_fake(struct fake *f, uint32_t id)
{
    char sock[64];
    assert(snprintf(sock, sizeof sock, "%s/h.sock", tmpdir) < (int)sizeof sock);
    *f = (struct fake){ .fd = sock_connect(sock), .id = id };
    assert(f->fd >= 0);
    heartbeat(f);
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(60); /* never hang the suite */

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

    pid_t hub = spawn_hub();
    wait_for("] START ", NULL, NULL, 0);
    struct fake soil, light;
    connect_fake(&soil, SENSOR_SOIL);
    connect_fake(&light, SENSOR_LIGHT);
    pid_t light_child = keep_alive(&light, 400.0);

    /* 1. Watering: 30 % for a second, then 45, 61, 61.1 (levelled off). */
    for (int i = 0; i < 5; i++) {
        reading(&soil, 30.0, 0);
        sleep_ms(200);
    }
    reading(&soil, 45.0, 0);
    reading(&soil, 61.0, 0);
    reading(&soil, 61.1, 0);
    char line[1024];
    wait_for("] WATERING_DETECTED ", "] DIAG_", line, sizeof line);
    assert(strstr(line, " INFO hub[") != NULL);
    assert(strstr(line, "sensor=soil at=") != NULL);
    assert(strstr(line, " rise_pct=31.0 from_pct=30.0 to_pct=61.0 over_s=") != NULL);

    /* 2. Soil unplugged: ERROR readings. */
    heartbeat(&soil);
    reading(&soil, 0.0, MSG_FLAG_SENSOR_ERROR);
    wait_for("] DIAG_UNKNOWN diag=too_dry reason=soil_offline\n", NULL, line, sizeof line);
    assert(strstr(line, " WARN hub[") != NULL);
    wait_for("] DIAG_UNKNOWN diag=over_watered reason=soil_offline\n", NULL, NULL, 0);
    reading(&soil, 61.0, 0);
    wait_for("] DIAG_UNKNOWN diag=too_dry recovered=1\n", NULL, NULL, 0);
    wait_for("] DIAG_UNKNOWN diag=over_watered recovered=1\n", NULL, NULL, 0);

    /* 3. Light goes silent; soil keeps going. too_dry must stay known. */
    pid_t soil_child = keep_alive(&soil, 61.0);
    stop_child(light_child);
    wait_for("] SENSOR_STALE sensor=light ", "diag=", NULL, 0);
    wait_for("] DIAG_UNKNOWN diag=over_watered reason=light_offline\n", "diag=too_dry",
             line, sizeof line);
    assert(strstr(line, " WARN hub[") != NULL);
    assert(close(light.fd) == 0);
    connect_fake(&light, SENSOR_LIGHT); /* a restarted light sensor */
    reading(&light, 400.0, 0);
    wait_for("] DIAG_UNKNOWN diag=over_watered recovered=1\n", "diag=too_dry", NULL, 0);
    stop_child(soil_child);
    assert(close(soil.fd) == 0);
    connect_fake(&soil, SENSOR_SOIL);

    /* 4. A synthetic jump is not a watering. Then a real reading after the
     * settle time would have ended any rise; stop the hub and check the rest
     * of its log. */
    for (int i = 0; i < 3; i++)
        reading(&soil, 10.0, MSG_FLAG_SIMULATED);
    reading(&soil, 95.0, MSG_FLAG_SIMULATED);
    reading(&soil, 95.0, MSG_FLAG_SIMULATED);

    assert(close(soil.fd) == 0);
    assert(close(light.fd) == 0);
    assert(kill(hub, SIGTERM) == 0);
    wait_for("] STOP", "] WATERING_DETECTED ", NULL, 0);
    assert(fclose(hub_err) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_analysis: all asserts passed\n");
    return 0;
}
