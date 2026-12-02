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
 * The hub logs SENSOR_STALE when a sensor has had no good reading for its
 * timeout (3 sample periods, at least 3 s), and SENSOR_RECOVERED when good
 * readings return. Light is the real light_proc (fake backend, default 1 s
 * period, so a 3 s timeout):
 *
 *   1. it has not been started: STALE; start it: RECOVERED;
 *   2. it runs normally for longer than its timeout: never STALE;
 *   3. SIGSTOP: STALE reason=silent within the timeout; SIGCONT: RECOVERED;
 *   4. SIGKILL: STALE; start a new one: RECOVERED.
 *
 * Then the test plays soil, announcing a 1 s period in its heartbeats, so its
 * timeout must be 3 s and not the 30 s of soil's default period:
 *
 *   5. good readings, then only ERROR readings (what a sensor sends when its
 *      hardware is unplugged): STALE reason=error within the timeout, once;
 *      more ERROR readings and an old good one change nothing; a fresh good
 *      reading: RECOVERED.
 */

#define TIMEOUT_MS 3000
#define SLACK_MS   250 /* scheduling and log delivery */

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_stale-XXXXXX";

/* Start bin/<prog> in tmpdir with 2 args; stderr to *err, or to the test's
 * own stderr if err is NULL. */
static pid_t spawn(const char *prog, const char *arg1, const char *arg2, FILE **err)
{
    char path[600];
    int n = snprintf(path, sizeof path, "%s/%s", bindir, prog);
    assert(n > 0 && (size_t)n < sizeof path);
    assert(access(path, X_OK) == 0);

    int pfd[2] = { -1, -1 };
    if (err != NULL)
        assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        if (err != NULL) {
            if (dup2(pfd[1], STDERR_FILENO) < 0)
                _exit(127);
            close(pfd[0]);
            close(pfd[1]);
        }
        if (chdir(tmpdir) < 0)
            _exit(127);
        execl(path, prog, arg1, arg2, (char *)NULL);
        _exit(127);
    }
    if (err != NULL) {
        assert(close(pfd[1]) == 0);
        *err = fdopen(pfd[0], "r");
        assert(*err != NULL);
    }
    return pid;
}

static pid_t spawn_light(void)
{
    return spawn("light_proc", "--backend=fake", "--socket=h.sock", NULL);
}

/*
 * Read the hub's log until a line contains `needle`; copy it to out (may be
 * NULL). Any other SENSOR_STALE or SENSOR_RECOVERED on the way is a failure,
 * so each wait also checks that nothing was logged twice or out of turn.
 */
static void wait_for(FILE *err, const char *needle, char *out, size_t outsz)
{
    char line[1024];
    for (;;) {
        assert(fgets(line, sizeof line, err) != NULL); /* hub must not exit */
        fputs(line, stderr);
        if (strstr(line, needle) != NULL) {
            if (out != NULL)
                assert(snprintf(out, outsz, "%s", line) < (int)outsz);
            return;
        }
        assert(strstr(line, "] SENSOR_STALE ") == NULL);
        assert(strstr(line, "] SENSOR_RECOVERED ") == NULL);
    }
}

static int64_t mono_ns(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void check_within_timeout(int64_t since_ns)
{
    long ms = (long)((mono_ns() - since_ns) / 1000000);
    fprintf(stderr, "SENSOR_STALE after %ld ms\n", ms);
    assert(ms <= TIMEOUT_MS + SLACK_MS);
}

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

static void send_soil_heartbeat(int fd)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_HEARTBEAT;
    m.u.heartbeat.pid = (int32_t)getpid();
    m.u.heartbeat.sensor_id = SENSOR_SOIL;
    m.u.heartbeat.period_ms = 1000;
    assert(sock_send(fd, &m) == 0);
}

static void send_soil(int fd, uint32_t seq, uint32_t flags, int64_t sampled_ns)
{
    struct msg m;
    memset(&m, 0, sizeof m);
    m.type = MSG_READING;
    m.u.reading.sensor_id = SENSOR_SOIL;
    m.u.reading.seq = seq;
    struct timespec rt;
    assert(clock_gettime(CLOCK_REALTIME, &rt) == 0);
    m.u.reading.timestamp_ns = (int64_t)rt.tv_sec * 1000000000 + rt.tv_nsec;
    m.u.reading.mono_ns = sampled_ns;
    m.u.reading.value = 50.0;
    m.u.reading.flags = MSG_FLAG_SIMULATED | flags;
    assert(sock_send(fd, &m) == 0);
}

static void stop_light(pid_t pid)
{
    int status;
    assert(kill(pid, SIGTERM) == 0);
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv)
{
    (void)argc;
    alarm(120); /* never hang the suite */

    /* build/bin/tests/test_hub_stale -> build/bin */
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

    char line[1024];
    FILE *hub_err;
    pid_t hub = spawn("hub", "--socket=h.sock", "--csv=r.csv", &hub_err);
    wait_for(hub_err, "] START ", NULL, 0);
    int64_t t = mono_ns();

    /* 1. Never connected. */
    wait_for(hub_err, "] SENSOR_STALE sensor=light reason=silent timeout_ms=3000 "
                      "reading_age_ms=-1 heartbeat_age_ms=-1\n", NULL, 0);
    check_within_timeout(t);
    pid_t light = spawn_light();
    wait_for(hub_err, "] SENSOR_RECOVERED sensor=light down_ms=", NULL, 0);

    /* 2. Healthy for longer than the timeout. A STALE logged meanwhile would
     * be read at once by the wait in step 3, which checks for that. */
    sleep_ms(TIMEOUT_MS + 1500);

    /* 3. Hung, then resumed. */
    t = mono_ns();
    assert(kill(light, SIGSTOP) == 0);
    wait_for(hub_err, "] SENSOR_STALE sensor=light reason=silent timeout_ms=3000 ",
             line, sizeof line);
    assert(mono_ns() - t > 500 * INT64_C(1000000)); /* not left over from step 2 */
    check_within_timeout(t);
    assert(kill(light, SIGCONT) == 0);
    wait_for(hub_err, "] SENSOR_RECOVERED sensor=light down_ms=", line, sizeof line);
    assert(atol(strstr(line, "down_ms=") + 8) >= TIMEOUT_MS - 1000);

    /* 4. Crashed, then restarted: the state outlives the connection. */
    t = mono_ns();
    int status;
    assert(kill(light, SIGKILL) == 0);
    assert(waitpid(light, &status, 0) == light);
    wait_for(hub_err, "] SENSOR_DISCONNECTED sensor=light ", NULL, 0);
    wait_for(hub_err, "] SENSOR_STALE sensor=light reason=silent ", NULL, 0);
    check_within_timeout(t);
    light = spawn_light();
    wait_for(hub_err, "] SENSOR_RECOVERED sensor=light down_ms=", NULL, 0);

    /* 5. Unplugged: alive and reporting, but every reading is an ERROR. */
    char sock[64];
    assert(snprintf(sock, sizeof sock, "%s/h.sock", tmpdir) < (int)sizeof sock);
    int soil = sock_connect(sock);
    assert(soil >= 0);
    uint32_t seq = 0;
    send_soil_heartbeat(soil);
    send_soil(soil, seq++, 0, mono_ns());
    t = mono_ns();
    for (int i = 0; i < 20; i++) { /* 4 s: past the timeout */
        sleep_ms(200);
        send_soil_heartbeat(soil);
        send_soil(soil, seq++, MSG_FLAG_SENSOR_ERROR, mono_ns());
    }
    wait_for(hub_err, "] SENSOR_STALE sensor=soil reason=error timeout_ms=3000 ",
             line, sizeof line);
    /* The test was busy sending, so check the time the hub recorded: ERROR
     * readings never stopped, and the line came before the last of them. */
    assert(atol(strstr(line, "reading_age_ms=") + 15) < 1000);
    assert(atol(strstr(line, "heartbeat_age_ms=") + 17) < 1000);

    send_soil(soil, seq++, 0, t - 60 * INT64_C(1000000000)); /* replayed */
    sleep_ms(1500);
    int64_t fresh = mono_ns();
    send_soil(soil, seq++, 0, fresh);
    wait_for(hub_err, "] SENSOR_RECOVERED sensor=soil down_ms=", line, sizeof line);
    /* Down since the last good reading at t, so the old one didn't count. */
    assert(atol(strstr(line, "down_ms=") + 8) >= (fresh - t) / 1000000);

    /* Clean shutdown, with nothing further logged as stale or recovered. */
    assert(close(soil) == 0);
    stop_light(light);
    assert(kill(hub, SIGTERM) == 0);
    wait_for(hub_err, "] STOP", NULL, 0);
    assert(fclose(hub_err) == 0);
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);
    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_stale: all asserts passed\n");
    return 0;
}
