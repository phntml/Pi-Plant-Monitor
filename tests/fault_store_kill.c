#define _GNU_SOURCE /* syscall, mkdtemp, MAP_ANONYMOUS */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "msg.h"
#include "sensor_loop.h"
#include "store.h"

/*
 * Fault test: kill -9 in the middle of a flush, KILLS times in a row on the
 * same CSV. After each kill the store is restarted, and then
 *
 *   - the CSV must be valid: the header, then rows 0..n-1, byte for byte, with
 *     nothing partial, missing, repeated or out of order;
 *   - it must still hold everything up to the last successful flush.
 *
 * The process killed is a child running the real store. Only its write() and
 * fsync() are replaced (below): they do the real calls, but slowly and in small
 * pieces, so that a kill can land inside a flush and leave a partial row, and
 * they tell the parent how far the flush got.
 *
 * This is process death, not power loss: the page cache survives a SIGKILL.
 */

#define KILLS        50
#define MAX_ROUNDS   500  /* kills that land between flushes don't count */
#define MAX_PIECE    32   /* bytes per real write(), less than a row */
#define MAX_PAUSE_US 100
#define WAIT_MS      10000

enum { IDLE, WRITING, SYNCING };

/* Shared with the child; outlives it. */
static struct shared {
    atomic_int phase;
    atomic_int flushes;       /* started in this round */
    atomic_long durable_size; /* file size covered by the last successful fsync */
    atomic_long flush_us;     /* how long the last whole flush took */
} *sh;

static bool slow_io; /* set in the child only */
static int64_t flush_start_us;

static int round_no;
static long raw_size = -1, recovered_size = -1;
static char tmpdir[] = "/tmp/fault_store_kill-XXXXXX";

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: round %d: failed: %s\n"                      \
                    "  durable=%ld after_kill=%ld after_restart=%ld phase=%d, "  \
                    "files kept in %s\n", __FILE__, __LINE__, round_no, #cond,   \
                    atomic_load(&sh->durable_size), raw_size, recovered_size,    \
                    atomic_load(&sh->phase), tmpdir);                            \
            abort();                                                             \
        }                                                                        \
    } while (0)

static int64_t now_us(void)
{
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_us(long us)
{
    struct timespec ts = { .tv_sec = us / 1000000, .tv_nsec = (us % 1000000) * 1000 };
    while (nanosleep(&ts, &ts) < 0)
        assert(errno == EINTR);
}

/* Replaces libc's write(). In the child, writes to the CSV (anything but the
 * log on stderr) go out in small pieces. */
ssize_t write(int fd, const void *buf, size_t len)
{
    if (!slow_io || fd == STDERR_FILENO)
        return syscall(SYS_write, fd, buf, len);

    flush_start_us = now_us();
    atomic_store(&sh->phase, WRITING);
    atomic_fetch_add(&sh->flushes, 1);
    size_t done = 0;
    while (done < len) {
        size_t piece = 1 + (size_t)random() % MAX_PIECE;
        if (piece > len - done)
            piece = len - done;
        ssize_t n = syscall(SYS_write, fd, (const char *)buf + done, piece);
        if (n < 0)
            return done > 0 ? (ssize_t)done : -1;
        done += (size_t)n;
        sleep_us(random() % MAX_PAUSE_US);
    }
    return (ssize_t)done;
}

/* Replaces libc's fsync(). In the child, a successful one ends the flush and
 * makes everything in the file so far count as durable. */
int fsync(int fd)
{
    if (!slow_io)
        return (int)syscall(SYS_fsync, fd);

    atomic_store(&sh->phase, SYNCING);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    sleep_us(random() % (10 * MAX_PAUSE_US));
    int rc = (int)syscall(SYS_fsync, fd);
    if (rc == 0) {
        atomic_store(&sh->durable_size, (long)st.st_size);
        atomic_store(&sh->flush_us, (long)(now_us() - flush_start_us));
        atomic_store(&sh->phase, IDLE);
    }
    return rc;
}

/* The i-th reading ever taken: every fifth is soil, the rest light. */
static struct msg_reading reading(uint32_t i)
{
    struct msg_reading r;
    memset(&r, 0, sizeof r);
    bool soil = i % 5 == 4;
    r.sensor_id = soil ? SENSOR_SOIL : SENSOR_LIGHT;
    r.seq = soil ? i / 5 : i - i / 5;
    r.timestamp_ns = INT64_C(1795629787412000000) + (int64_t)i * 1000000;
    r.mono_ns = ((int64_t)i + 1) * 1000; /* always in the past: same boot */
    r.value = i;
    r.flags = MSG_FLAG_SIMULATED;
    return r;
}

/* The process to be killed: store readings from the i-th on, forever. */
static _Noreturn void child_main(const char *csv, uint32_t i, unsigned seed, pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent)
        _exit(3);
    srandom(seed);

    static struct store s;
    if (store_init(&s, csv) < 0)
        _exit(4);
    store_set_policy(&s, STORE_FLUSH_ROWS, STORE_FLUSH_MS);
    slow_io = true; /* before the first put, so before the writer does any I/O */
    for (;; i++) {
        struct msg_reading r = reading(i);
        int rc;
        while ((rc = store_put(&s, &r)) == -ENOBUFS)
            sleep_us(1000);
        if (rc < 0)
            _exit(5);
        sleep_us(1000);
    }
}

/* Let the child start a few flushes, then kill it at a random point of the
 * last one. */
static void kill_mid_flush(pid_t pid)
{
    int target = 1 + (int)(random() % 4);
    int64_t deadline = now_us() + WAIT_MS * INT64_C(1000);
    int status;
    while (atomic_load(&sh->flushes) < target) {
        CHECK(waitpid(pid, &status, WNOHANG) == 0); /* must not exit by itself */
        CHECK(now_us() < deadline);
        sleep_us(50);
    }
    sleep_us(random() % (atomic_load(&sh->flush_us) + 1));
    CHECK(kill(pid, SIGKILL) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

/* Read the whole file into a malloc'd, NUL-terminated buffer. */
static char *slurp(const char *path, long *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    char *buf = malloc((size_t)st.st_size + 1);
    assert(buf != NULL);
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    assert(n == st.st_size);
    buf[n] = '\0';
    assert(close(fd) == 0);
    *size = (long)n;
    return buf;
}

/* Check that the file is the header and then rows 0..n-1 exactly; returns n. */
static uint32_t check_csv(const char *csv)
{
    char *buf = slurp(csv, &recovered_size);
    size_t size = (size_t)recovered_size, pos = sizeof STORE_HEADER - 1;
    CHECK(size >= pos && memcmp(buf, STORE_HEADER, pos) == 0);
    uint32_t n = 0;
    while (pos < size) {
        struct msg_reading r = reading(n);
        char row[STORE_ROW_MAX];
        int len = store_format_row(row, sizeof row, &r);
        assert(len > 0);
        CHECK(size - pos >= (size_t)len && memcmp(buf + pos, row, (size_t)len) == 0);
        pos += (size_t)len;
        n++;
    }
    free(buf);
    return n;
}

int main(void)
{
    sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(sh != MAP_FAILED);
    atomic_store(&sh->flush_us, 5000); /* a guess, until one has been timed */
    srandom((unsigned)time(NULL) ^ (unsigned)getpid());
    assert(log_open(NULL, "fault_store") == 0);
    assert(mkdtemp(tmpdir) != NULL);
    char csv[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", tmpdir) < (int)sizeof csv);

    int writing = 0, syncing = 0, missed = 0, torn = 0;
    uint32_t rows = 0;
    while (writing + syncing < KILLS) {
        round_no++;
        CHECK(round_no <= MAX_ROUNDS);
        atomic_store(&sh->phase, IDLE);
        atomic_store(&sh->flushes, 0);

        /* Like sensors after a hub restart, replay some rows already stored. */
        uint32_t replay = (uint32_t)(random() % (SENSOR_RING_LEN + 1));
        uint32_t start = rows > replay ? rows - replay : 0;
        unsigned seed = (unsigned)random();
        pid_t parent = getpid(), pid = fork();
        assert(pid >= 0);
        if (pid == 0)
            child_main(csv, start, seed, parent);
        kill_mid_flush(pid);

        int phase = atomic_load(&sh->phase);
        writing += phase == WRITING;
        syncing += phase == SYNCING;
        missed += phase == IDLE;

        long durable = atomic_load(&sh->durable_size);
        char *raw = slurp(csv, &raw_size);
        CHECK(raw_size >= durable);
        torn += raw_size > 0 && raw[raw_size - 1] != '\n';
        free(raw);

        /* Restart. */
        static struct store s;
        CHECK(store_init(&s, csv) == 0);
        CHECK(store_shutdown(&s) == 0);
        uint32_t n = check_csv(csv);
        CHECK(recovered_size >= durable);
        CHECK(n >= rows);
        rows = n;
    }
    CHECK(torn > 0); /* or recovery was never put to the test */
    CHECK(rows > 0);

    assert(unlink(csv) == 0);
    assert(rmdir(tmpdir) == 0);
    assert(munmap(sh, sizeof *sh) == 0);
    printf("fault_store_kill: %d kills mid-flush (%d in write, %d in fsync; %d more between"
           " flushes), %d left a partial row, %u rows intact\n",
           writing + syncing, writing, syncing, missed, torn, rows);
    return 0;
}
