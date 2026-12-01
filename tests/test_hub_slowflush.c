#define _GNU_SOURCE /* realpath, nanosleep, F_SETPIPE_SZ */
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "msg.h"
#include "sock.h"

/*
 * A slow store flush must not hold up the hub's epoll loop. The hub's CSV is
 * a FIFO with a small pipe that the test leaves unread, so the store's writer
 * thread gets stuck in write() - a disk that has stopped responding. Then:
 *
 *   1. sensor A (light) sends more readings than the pipe holds; wait until
 *      a hub thread is blocked in pipe_write (per /proc/<pid>/task/<tid>/wchan),
 *      then let several ticks pass with it stuck;
 *   2. sensor B (soil) sends seq 0 then seq 5: the hub must log SEQ_GAP for
 *      soil promptly, proving it is still receiving from the other sensor;
 *   3. the test drains the FIFO; SIGTERM -> clean STOP, exit 0;
 *   4. the stream holds one header and every reading from both sensors.
 */

#define A_COUNT     100  /* light rows: well over the 4 KiB pipe */
#define PIPE_BYTES  4096
#define GAP_MAX_MS  500

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_slowflush-XXXXXX";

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
        execl(path, "hub", "--socket=h.sock", "--csv=r.csv", "--stale-ms=500", (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err_fd = pfd[0];
    return pid;
}

/* Read the hub's stderr until a line contains `needle` `times` times. */
static void wait_for(FILE *hub_err, const char *needle, int times)
{
    char line[1024];
    int seen = 0;
    while (seen < times) {
        assert(fgets(line, sizeof line, hub_err) != NULL); /* hub must not exit */
        fputs(line, stderr);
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

static long now_ms(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* True if any thread of pid is asleep in the kernel's pipe write path.
 * (Pipe capacity is counted in page slots, not bytes, so the reader's
 * FIONREAD can't tell us the writer is blocked.) */
static bool blocked_in_pipe_write(pid_t pid)
{
    char dir[64];
    assert(snprintf(dir, sizeof dir, "/proc/%d/task", (int)pid) < (int)sizeof dir);
    DIR *d = opendir(dir);
    assert(d != NULL);
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char path[384], wchan[64] = "";
        assert(snprintf(path, sizeof path, "%s/%s/wchan", dir, e->d_name) < (int)sizeof path);
        FILE *f = fopen(path, "r");
        if (f == NULL)
            continue; /* thread exited */
        if (fgets(wchan, sizeof wchan, f) != NULL && strstr(wchan, "pipe_write") != NULL)
            found = true;
        assert(fclose(f) == 0);
    }
    assert(closedir(d) == 0);
    return found;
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

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_hub_slowflush -> build/bin */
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
    char sock[64], fifo[64];
    assert(snprintf(sock, sizeof sock, "%s/h.sock", tmpdir) < (int)sizeof sock);
    assert(snprintf(fifo, sizeof fifo, "%s/r.csv", tmpdir) < (int)sizeof fifo);

    /* The CSV is a small pipe nobody reads yet. A reader must exist before
     * the hub opens it for writing, or its open() would block. */
    assert(mkfifo(fifo, 0600) == 0);
    int rd = open(fifo, O_RDONLY | O_NONBLOCK | O_CLOEXEC); /* not inherited by the hub */
    assert(rd >= 0);
    int pipe_sz = fcntl(rd, F_SETPIPE_SZ, PIPE_BYTES);
    assert(pipe_sz >= PIPE_BYTES);

    int hub_err_fd;
    pid_t hub = spawn_hub(&hub_err_fd);
    FILE *hub_err = fdopen(hub_err_fd, "r");
    assert(hub_err != NULL);
    wait_for(hub_err, "] START ", 1);

    int a = sock_connect(sock);
    int b = sock_connect(sock);
    assert(a >= 0 && b >= 0);
    wait_for(hub_err, "] CONNECT ", 2);

    /* 1. Fill the pipe so the writer thread blocks in write(). */
    for (uint32_t i = 0; i < A_COUNT; i++)
        send_reading(a, SENSOR_LIGHT, i);
    bool stuck = false;
    for (int i = 0; i < 500 && !stuck; i++) {
        stuck = blocked_in_pipe_write(hub);
        if (!stuck)
            sleep_ms(10);
    }
    assert(stuck);
    sleep_ms(1500);            /* several ticks try to flush meanwhile */

    /* 2. The other sensor is still received promptly. */
    long t0 = now_ms();
    send_reading(b, SENSOR_SOIL, 0);
    send_reading(b, SENSOR_SOIL, 5);
    wait_for(hub_err, "] SEQ_GAP sensor=soil expected=1 got=5 ", 1);
    long took = now_ms() - t0;
    fprintf(stderr, "SEQ_GAP for soil after %ld ms with the flush stuck\n", took);
    assert(took < GAP_MAX_MS);

    /* 3. Unstick the writer, stop the hub, and read the stream to EOF. */
    assert(close(a) == 0);
    assert(close(b) == 0);
    wait_for(hub_err, "] SENSOR_DISCONNECTED ", 2);
    int fl = fcntl(rd, F_GETFL);
    assert(fl >= 0 && fcntl(rd, F_SETFL, fl & ~O_NONBLOCK) == 0);
    assert(kill(hub, SIGTERM) == 0);

    size_t cap = 1 << 16, len = 0;
    char *buf = malloc(cap);
    assert(buf != NULL);
    for (;;) {
        assert(cap - len > 1);
        ssize_t k = read(rd, buf + len, cap - len - 1);
        assert(k >= 0);
        if (k == 0)
            break; /* hub closed the CSV */
        len += (size_t)k;
    }
    buf[len] = '\0';
    assert(close(rd) == 0);

    wait_for(hub_err, "] STOP", 1);
    assert(fclose(hub_err) == 0);
    int status;
    assert(waitpid(hub, &status, 0) == hub);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* 4. One stream, one header, every reading from both sensors. */
    const char *header = "wall_time,mono_ns,sensor,seq,value,flags\n";
    assert(strncmp(buf, header, strlen(header)) == 0);
    unsigned light = 0, soil_rows = 0, soil_seq[2] = { 0, 0 };
    char *save = NULL;
    for (char *line = strtok_r(buf + strlen(header), "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        char sensor[16];
        unsigned seq;
        assert(sscanf(line, "%*[^,],%*[^,],%15[^,],%u,", sensor, &seq) == 2);
        if (strcmp(sensor, "light") == 0) {
            assert(seq == light);
            light++;
        } else {
            assert(strcmp(sensor, "soil") == 0);
            assert(soil_rows < 2);
            soil_seq[soil_rows++] = seq;
        }
    }
    assert(light == A_COUNT);
    assert(soil_rows == 2 && soil_seq[0] == 0 && soil_seq[1] == 5);
    free(buf);

    assert(access(sock, F_OK) != 0); /* hub removed its socket */
    assert(unlink(fifo) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_hub_slowflush: all asserts passed\n");
    return 0;
}
