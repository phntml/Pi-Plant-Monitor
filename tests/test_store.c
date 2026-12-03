#define _GNU_SOURCE /* F_SETPIPE_SZ, syscall */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "msg.h"
#include "store.h"

/* Replaces libc's fsync() for the store: counts calls, notes the file's size
 * at the time of the call, and can fail with a chosen errno. */
static atomic_int fsync_calls, fsync_fail;
static atomic_long fsync_size;

int fsync(int fd)
{
    struct stat st;
    assert(fstat(fd, &st) == 0);
    atomic_store(&fsync_size, (long)st.st_size);
    int err = atomic_load(&fsync_fail);
    int rc = err != 0 ? -1 : (int)syscall(SYS_fsync, fd);
    if (err != 0)
        errno = err;
    int saved = errno;
    atomic_fetch_add(&fsync_calls, 1);
    errno = saved;
    return rc;
}

static struct msg_reading reading(uint32_t sensor, uint32_t seq, double v, uint32_t flags)
{
    struct msg_reading r;
    memset(&r, 0, sizeof r);
    r.sensor_id = sensor;
    r.seq = seq;
    r.timestamp_ns = 1795629787412000000LL; /* 2026-11-25T18:03:07.412Z */
    r.mono_ns = 5123456789LL;
    r.value = v;
    r.flags = flags;
    return r;
}

static void expect_row(const struct msg_reading *r, const char *want)
{
    char buf[STORE_ROW_MAX];
    int n = store_format_row(buf, sizeof buf, r);
    assert(n == (int)strlen(want));
    assert(strcmp(buf, want) == 0);
}

static void test_format(void)
{
    struct msg_reading r;

    r = reading(SENSOR_LIGHT, 42, 1234.564, MSG_FLAG_SIMULATED);
    expect_row(&r, "2026-11-25T18:03:07.412Z,5123456789,light,42,1234.56,SYNTHETIC\n");

    r = reading(SENSOR_SOIL, 0, 0, MSG_FLAG_SIMULATED | MSG_FLAG_SENSOR_ERROR);
    expect_row(&r, "2026-11-25T18:03:07.412Z,5123456789,soil,0,0.00,SYNTHETIC|ERROR\n");

    r = reading(SENSOR_SOIL, 7, 101.5,
                MSG_FLAG_OUT_OF_RANGE | MSG_FLAG_SENSOR_ERROR | MSG_FLAG_SIMULATED);
    expect_row(&r, "2026-11-25T18:03:07.412Z,5123456789,soil,7,101.50,SYNTHETIC|ERROR|OUT_OF_RANGE\n");

    /* Column order is fixed: wall_time,mono_ns,sensor,seq,value,flags. */
    assert(strcmp(STORE_HEADER, "wall_time,mono_ns,sensor,seq,value,flags\n") == 0);

    /* mono_ns is printed in full, not truncated or rounded. */
    r = reading(SENSOR_LIGHT, 2, 1.0, MSG_FLAG_SIMULATED);
    r.mono_ns = INT64_C(9223372036854775807);
    expect_row(&r, "2026-11-25T18:03:07.412Z,9223372036854775807,light,2,1.00,SYNTHETIC\n");

    r = reading(SENSOR_LIGHT, 1, 3.0, 0); /* real reading: no flags */
    expect_row(&r, "2026-11-25T18:03:07.412Z,5123456789,light,1,3.00,\n");

    char buf[STORE_ROW_MAX];
    r = reading(0, 0, 0, 0);
    assert(store_format_row(buf, sizeof buf, &r) == -EINVAL);
    r = reading(3, 0, 0, 0);
    assert(store_format_row(buf, sizeof buf, &r) == -EINVAL);

    /* Too small at every possible cut point, including inside the flags. */
    r = reading(SENSOR_SOIL, 7, 1.0, MSG_FLAG_SIMULATED | MSG_FLAG_SENSOR_ERROR);
    int full = store_format_row(buf, sizeof buf, &r);
    assert(full > 0);
    for (size_t size = 0; size <= (size_t)full; size++) {
        char small[STORE_ROW_MAX];
        assert(store_format_row(small, size, &r) == -ENOSPC);
    }
    assert(store_format_row(buf, (size_t)full + 1, &r) == full);
}

static void read_file(const char *path, char *out, size_t size)
{
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t n = read(fd, out, size - 1);
    assert(n >= 0);
    out[n] = '\0';
    assert(close(fd) == 0);
}

static void test_open_append(void)
{
    char dir[] = "/tmp/test_store-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char path[64];
    assert(snprintf(path, sizeof path, "%s/r.csv", dir) < (int)sizeof path);

    int fd = store_open(path);
    assert(fd >= 0);
    struct msg_reading r = reading(SENSOR_LIGHT, 0, 5.0, MSG_FLAG_SIMULATED);
    assert(store_append(fd, &r) == 0);
    assert(store_close(fd) == 0);

    /* Reopening an existing file must not write the header again. */
    fd = store_open(path);
    assert(fd >= 0);
    r = reading(SENSOR_SOIL, 0, 6.0, MSG_FLAG_SIMULATED);
    assert(store_append(fd, &r) == 0);
    r = reading(9, 0, 6.0, MSG_FLAG_SIMULATED);
    assert(store_append(fd, &r) == -EINVAL); /* nothing written */
    assert(store_close(fd) == 0);

    char got[512];
    read_file(path, got, sizeof got);
    assert(strcmp(got, STORE_HEADER
                       "2026-11-25T18:03:07.412Z,5123456789,light,0,5.00,SYNTHETIC\n"
                       "2026-11-25T18:03:07.412Z,5123456789,soil,0,6.00,SYNTHETIC\n") == 0);

    assert(store_open("/nonexistent/dir/r.csv") == -ENOENT);

    assert(unlink(path) == 0);
    assert(rmdir(dir) == 0);
}

static void sleep_ms(long ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0)
        ;
}

static off_t file_size(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return st.st_size;
}

/* Read the whole file into a malloc'd, NUL-terminated buffer. */
static char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    assert(buf != NULL);
    size_t n;
    while ((n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (cap - len - 1 == 0) {
            cap *= 2;
            buf = realloc(buf, cap);
            assert(buf != NULL);
        }
    }
    assert(!ferror(f));
    assert(fclose(f) == 0);
    buf[len] = '\0';
    return buf;
}

/* Expected file contents: header + rows light 0..n-1. */
static char *expected_rows(uint32_t n)
{
    size_t cap = sizeof STORE_HEADER + (size_t)n * STORE_ROW_MAX;
    char *buf = malloc(cap);
    assert(buf != NULL);
    size_t len = sizeof STORE_HEADER - 1;
    memcpy(buf, STORE_HEADER, len);
    for (uint32_t i = 0; i < n; i++) {
        struct msg_reading r = reading(SENSOR_LIGHT, i, i, MSG_FLAG_SIMULATED);
        int k = store_format_row(buf + len, cap - len, &r);
        assert(k > 0);
        len += (size_t)k;
    }
    return buf;
}

/*
 * Rows stay in the fixed buffer until it has no room for the next one; that
 * row triggers an early flush, logged as STORE_FLUSH reason=full. Shutdown
 * writes the rest.
 */
static void test_batch(void)
{
    char dir[] = "/tmp/test_store_batch-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char csv[64], logp[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", dir) < (int)sizeof csv);
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);
    assert(log_open(logp, "test_store") == 0);

    static struct store s;
    assert(store_init(&s, csv) == 0);

    /* Fill the buffer exactly as far as it goes. */
    size_t used = 0;
    uint32_t seq = 0;
    for (;;) {
        struct msg_reading r = reading(SENSOR_LIGHT, seq, seq, MSG_FLAG_SIMULATED);
        char row[STORE_ROW_MAX];
        int n = store_format_row(row, sizeof row, &r);
        assert(n > 0);
        if (used + (size_t)n > STORE_BATCH_BYTES)
            break;
        assert(store_put(&s, &r) == 0);
        used += (size_t)n;
        seq++;
    }
    assert(seq >= STORE_BATCH_ROWS);
    sleep_ms(50);
    assert(file_size(csv) == (off_t)(sizeof STORE_HEADER - 1)); /* nothing flushed yet */

    /* One more row: no room, so the full buffer is flushed early. */
    struct msg_reading r = reading(SENSOR_LIGHT, seq, seq, MSG_FLAG_SIMULATED);
    assert(store_put(&s, &r) == 0);
    seq++;
    off_t want = (off_t)(sizeof STORE_HEADER - 1 + used);
    for (int i = 0; i < 200 && file_size(csv) != want; i++)
        sleep_ms(10);
    assert(file_size(csv) == want);

    char *log = slurp(logp);
    assert(strstr(log, " STORE_FLUSH reason=full ") != NULL);
    free(log);

    /* Shutdown writes the row still buffered. */
    assert(store_shutdown(&s) == 0);
    assert(log_close() == 0);

    char *got = slurp(csv), *exp = expected_rows(seq);
    assert(strcmp(got, exp) == 0);
    free(got);
    free(exp);

    assert(unlink(csv) == 0);
    assert(unlink(logp) == 0);
    assert(rmdir(dir) == 0);
}

struct drain {
    int fd;
    char *buf;
    size_t len, cap;
};

/* Read the FIFO until EOF (the store closed its end). */
static void *drain_main(void *arg)
{
    struct drain *d = arg;
    for (;;) {
        if (d->cap - d->len < 4096) {
            d->cap *= 2;
            d->buf = realloc(d->buf, d->cap);
            assert(d->buf != NULL);
        }
        ssize_t n = read(d->fd, d->buf + d->len, d->cap - d->len - 1);
        assert(n >= 0);
        if (n == 0)
            break;
        d->len += (size_t)n;
    }
    d->buf[d->len] = '\0';
    return NULL;
}

/*
 * With the writer stuck on a full pipe, filling the second buffer makes
 * store_put drop the row and return -ENOBUFS right away instead of
 * blocking; the episode is logged. Once the pipe drains, every row that was
 * accepted is written, in order.
 */
static void test_backpressure(void)
{
    char dir[] = "/tmp/test_store_bp-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char fifo[64], logp[64];
    assert(snprintf(fifo, sizeof fifo, "%s/r.csv", dir) < (int)sizeof fifo);
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);
    assert(mkfifo(fifo, 0600) == 0);
    int rd = open(fifo, O_RDONLY | O_NONBLOCK); /* so store_open doesn't block */
    assert(rd >= 0);
    assert(fcntl(rd, F_SETPIPE_SZ, 4096) >= 0);
    assert(log_open(logp, "test_store") == 0);

    static struct store s;
    assert(store_init(&s, fifo) == 0);

    uint32_t accepted = 0;
    int rc = 0;
    for (int i = 0; i < 10000; i++) {
        struct msg_reading r = reading(SENSOR_LIGHT, accepted, accepted, MSG_FLAG_SIMULATED);
        struct timespec t0, t1;
        assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
        rc = store_put(&s, &r);
        assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
        assert(ms < 100); /* never waits on the stuck writer */
        if (rc != 0)
            break;
        accepted++;
    }
    assert(rc == -ENOBUFS);
    /* More than one buffer's worth was accepted, at most two. */
    assert(accepted > STORE_BATCH_BYTES / STORE_ROW_MAX);
    assert(accepted <= 2 * STORE_BATCH_BYTES / 40);

    /* Further rows are dropped too, and the episode is logged once. */
    struct msg_reading r = reading(SENSOR_LIGHT, accepted, accepted, MSG_FLAG_SIMULATED);
    assert(store_put(&s, &r) == -ENOBUFS);
    char *log = slurp(logp);
    char *first = strstr(log, " STORE_ERROR reason=backpressure ");
    assert(first != NULL);
    assert(strstr(first + 1, " STORE_ERROR reason=backpressure ") == NULL);
    assert(strstr(log, " STORE_FLUSH reason=full ") != NULL);
    free(log);

    /* Drain the pipe and shut down: every accepted row arrives, in order. */
    int fl = fcntl(rd, F_GETFL);
    assert(fl >= 0 && fcntl(rd, F_SETFL, fl & ~O_NONBLOCK) == 0);
    struct drain d = { .fd = rd, .cap = 8192 };
    d.buf = malloc(d.cap);
    assert(d.buf != NULL);
    pthread_t t;
    assert(pthread_create(&t, NULL, drain_main, &d) == 0);
    assert(store_shutdown(&s) == 0);
    assert(pthread_join(t, NULL) == 0);
    assert(log_close() == 0);

    char *exp = expected_rows(accepted);
    assert(strcmp(d.buf, exp) == 0);
    free(exp);
    free(d.buf);

    log = slurp(logp);
    assert(strstr(log, "reason=backpressure recovered=1 dropped=2") != NULL);
    free(log);

    assert(close(rd) == 0);
    assert(unlink(fifo) == 0);
    assert(unlink(logp) == 0);
    assert(rmdir(dir) == 0);
}

#define DAY1_LAST  INT64_C(1795651199999000000) /* 2026-11-25T23:59:59.999Z */
#define DAY2_FIRST INT64_C(1795651200000000000) /* 2026-11-26T00:00:00.000Z */

static void put_at(struct store *s, uint32_t seq, int64_t ts)
{
    struct msg_reading r = reading(SENSOR_LIGHT, seq, 1.0, 0);
    r.timestamp_ns = ts;
    assert(store_put(s, &r) == 0);
}

static void expect_file(const char *dir, const char *name, const char *want)
{
    char path[128];
    assert(snprintf(path, sizeof path, "%s/%s", dir, name) < (int)sizeof path);
    char *got = slurp(path);
    assert(strcmp(got, want) == 0);
    free(got);
}

/*
 * Daily files: each row goes to the file of its own UTC date, even when one
 * batch spans midnight and goes back again, and neither going back to a file
 * nor restarting the store adds a second header.
 */
static void test_daily(void)
{
    char tmp[] = "/tmp/test_store_daily-XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    char dir[64], bad[64];
    assert(snprintf(dir, sizeof dir, "%s/readings", tmp) < (int)sizeof dir);
    assert(snprintf(bad, sizeof bad, "%s/no/readings", tmp) < (int)sizeof bad);

    static struct store s;
    assert(store_init_daily(&s, bad) == -ENOENT); /* parents are not created */

    assert(store_init_daily(&s, dir) == 0); /* creates dir */
    put_at(&s, 0, DAY1_LAST);
    put_at(&s, 1, DAY2_FIRST);
    put_at(&s, 2, DAY1_LAST); /* e.g. replayed */
    assert(store_shutdown(&s) == 0);

    assert(store_init_daily(&s, dir) == 0); /* restart: files exist */
    put_at(&s, 3, DAY1_LAST);
    put_at(&s, 4, DAY2_FIRST);
    assert(store_shutdown(&s) == 0);

    expect_file(dir, "2026-11-25.csv", STORE_HEADER
                "2026-11-25T23:59:59.999Z,5123456789,light,0,1.00,\n"
                "2026-11-25T23:59:59.999Z,5123456789,light,2,1.00,\n"
                "2026-11-25T23:59:59.999Z,5123456789,light,3,1.00,\n");
    expect_file(dir, "2026-11-26.csv", STORE_HEADER
                "2026-11-26T00:00:00.000Z,5123456789,light,1,1.00,\n"
                "2026-11-26T00:00:00.000Z,5123456789,light,4,1.00,\n");

    /* A day whose file can't be opened loses only its own rows. */
    char blocked[128];
    assert(snprintf(blocked, sizeof blocked, "%s/2026-11-26.csv", dir) < (int)sizeof blocked);
    assert(unlink(blocked) == 0);
    assert(mkdir(blocked, 0755) == 0);
    assert(store_init_daily(&s, dir) == 0);
    put_at(&s, 5, DAY2_FIRST);
    put_at(&s, 6, DAY1_LAST);
    put_at(&s, 7, DAY2_FIRST); /* no file open at shutdown */
    assert(store_shutdown(&s) == -EISDIR);
    assert(rmdir(blocked) == 0);
    expect_file(dir, "2026-11-25.csv", STORE_HEADER
                "2026-11-25T23:59:59.999Z,5123456789,light,0,1.00,\n"
                "2026-11-25T23:59:59.999Z,5123456789,light,2,1.00,\n"
                "2026-11-25T23:59:59.999Z,5123456789,light,3,1.00,\n"
                "2026-11-25T23:59:59.999Z,5123456789,light,6,1.00,\n");

    /* What's left, besides day 1, is today's file (two if midnight passed):
     * opened at startup, header only. */
    DIR *d = opendir(dir);
    assert(d != NULL);
    int today = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        if (strcmp(e->d_name, "2026-11-25.csv") != 0) {
            expect_file(dir, e->d_name, STORE_HEADER);
            today++;
        }
        assert(unlinkat(dirfd(d), e->d_name, 0) == 0);
    }
    assert(today >= 1);
    assert(closedir(d) == 0);
    assert(rmdir(dir) == 0);
    assert(rmdir(tmp) == 0);
}

static void put_rows(struct store *s, uint32_t *seq, int n)
{
    for (int i = 0; i < n; i++, (*seq)++) {
        struct msg_reading r = reading(SENSOR_LIGHT, *seq, *seq, MSG_FLAG_SIMULATED);
        assert(store_put(s, &r) == 0);
    }
}

/* Wait for the want-th fsync; it must come after all `rows` rows were written,
 * and no further one may follow. */
static void expect_fsync(int want, uint32_t rows)
{
    for (int i = 0; i < 500 && atomic_load(&fsync_calls) < want; i++)
        sleep_ms(10);
    sleep_ms(50);
    assert(atomic_load(&fsync_calls) == want);
    char *exp = expected_rows(rows);
    assert(atomic_load(&fsync_size) == (long)strlen(exp));
    free(exp);
}

/*
 * Flush policy: a flush happens at the row limit or the age limit, not before,
 * and at shutdown if rows are left. Each is a write followed by one fsync.
 */
static void test_policy(void)
{
    char dir[] = "/tmp/test_store_policy-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char csv[64], logp[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", dir) < (int)sizeof csv);
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);
    assert(log_open(logp, "test_store") == 0);

    static struct store s;
    uint32_t seq = 0;
    atomic_store(&fsync_calls, 0);

    /* Row limit, with the age limit out of reach. */
    assert(store_init(&s, csv) == 0);
    store_set_policy(&s, STORE_FLUSH_ROWS, 3600 * 1000L);
    for (int flush = 1; flush <= 3; flush++) {
        put_rows(&s, &seq, STORE_FLUSH_ROWS - 1);
        store_flush_due(&s);
        sleep_ms(50);
        assert(atomic_load(&fsync_calls) == flush - 1);
        put_rows(&s, &seq, 1);
        expect_fsync(flush, seq);
    }
    assert(store_shutdown(&s) == 0); /* nothing buffered: no flush */
    assert(atomic_load(&fsync_calls) == 3);

    /* Age limit, counted from the oldest row; then leftovers at shutdown. */
    assert(store_init(&s, csv) == 0);
    store_set_policy(&s, STORE_FLUSH_ROWS, 1000);
    sleep_ms(1100); /* time with nothing buffered does not count */
    put_rows(&s, &seq, 1);
    store_flush_due(&s);
    sleep_ms(50);
    assert(atomic_load(&fsync_calls) == 3);
    sleep_ms(1000);
    put_rows(&s, &seq, 1); /* a newer row does not restart the clock */
    store_flush_due(&s);
    expect_fsync(4, seq);
    store_flush_due(&s); /* nothing buffered: no flush */
    put_rows(&s, &seq, 3);
    assert(store_shutdown(&s) == 0);
    expect_fsync(5, seq);

    /* A failed fsync is logged, not retried, and reported at shutdown. */
    assert(store_init(&s, csv) == 0);
    store_set_policy(&s, STORE_FLUSH_ROWS, 3600 * 1000L);
    atomic_store(&fsync_fail, EIO);
    put_rows(&s, &seq, STORE_FLUSH_ROWS);
    expect_fsync(6, seq);
    atomic_store(&fsync_fail, 0);
    assert(store_shutdown(&s) == -EIO);
    assert(atomic_load(&fsync_calls) == 6);
    assert(log_close() == 0);

    char *log = slurp(logp);
    assert(strstr(log, " STORE_ERROR op=fsync rows=") != NULL);
    free(log);
    char *got = slurp(csv), *exp = expected_rows(seq);
    assert(strcmp(got, exp) == 0);
    free(got);
    free(exp);

    assert(unlink(csv) == 0);
    assert(unlink(logp) == 0);
    assert(rmdir(dir) == 0);
}

static void write_file(const char *path, const char *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(write(fd, data, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

static void put(struct store *s, uint32_t sensor, uint32_t seq, int64_t mono)
{
    struct msg_reading r = reading(sensor, seq, 1.0, 0);
    r.mono_ns = mono;
    assert(store_put(s, &r) == 0);
}

#define WALL "2026-11-25T18:03:07.412Z,"
#define ROWS STORE_HEADER                 \
             WALL "1000,light,6,1.00,\n"  \
             WALL "1000,soil,2,1.00,\n"   \
             WALL "2000,light,7,1.00,\n"

/* Write `len` bytes of data to the CSV, then start and stop a store on it: the
 * file must end up as `want`, with `bytes` logged as removed (0: no log at all,
 * and the file not touched). */
static void expect_recovery(const char *dir, const char *data, size_t len,
                            const char *want, int bytes)
{
    char csv[64], logp[64], line[160];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", dir) < (int)sizeof csv);
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);
    write_file(csv, data, len);
    struct stat before, after;
    assert(stat(csv, &before) == 0);
    sleep_ms(20); /* so that any write would change the mtime */
    assert(log_open(logp, "test_store") == 0);
    atomic_store(&fsync_calls, 0);

    static struct store s;
    assert(store_init(&s, csv) == 0);
    assert(store_shutdown(&s) == 0);
    assert(log_close() == 0);

    assert(file_size(csv) == (off_t)strlen(want));
    expect_file(dir, "r.csv", want);
    char *log = slurp(logp);
    if (bytes == 0) {
        assert(log[0] == '\0');
        assert(atomic_load(&fsync_calls) == 0);
        assert(stat(csv, &after) == 0);
        assert(after.st_mtim.tv_sec == before.st_mtim.tv_sec
               && after.st_mtim.tv_nsec == before.st_mtim.tv_nsec);
    } else {
        assert(snprintf(line, sizeof line, " STORE_RECOVERED bytes=%d csv=%s\n", bytes, csv)
               < (int)sizeof line);
        char *p = strstr(log, line);
        assert(p != NULL);
        assert(strchr(log, '\n') == p + strlen(line) - 1 && p[strlen(line)] == '\0');
        assert(atomic_load(&fsync_calls) == 1);
    }
    free(log);
    assert(unlink(logp) == 0);
}

/* Startup recovery: partial last rows are cut off, clean files are left alone,
 * and replayed readings that are already stored are dropped. */
static void test_recovery(void)
{
    char dir[] = "/tmp/test_store_rec-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char csv[64], logp[64];
    assert(snprintf(csv, sizeof csv, "%s/r.csv", dir) < (int)sizeof csv);
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);

    expect_recovery(dir, ROWS, strlen(ROWS), ROWS, 0);
    expect_recovery(dir, STORE_HEADER, strlen(STORE_HEADER), STORE_HEADER, 0);

    /* Cut at every point of the last row; only its '\n' missing counts too. */
    const char *row = WALL "3000,light,8,1.00,";
    for (size_t n = 1; n <= strlen(row); n++) {
        char data[512];
        int len = snprintf(data, sizeof data, "%s%.*s", ROWS, (int)n, row);
        assert(len > 0 && len < (int)sizeof data);
        expect_recovery(dir, data, (size_t)len, ROWS, (int)n);
    }

    expect_recovery(dir, "wall_ti", 7, STORE_HEADER, 7); /* partial header */

    /* NUL bytes, as a power cut can leave; more than one read's worth. */
    static char big[20000];
    memcpy(big, ROWS, strlen(ROWS));
    expect_recovery(dir, big, sizeof big, ROWS, (int)(sizeof big - strlen(ROWS)));

    /* A file of many reads, with the cut far from the start. */
    char *many = expected_rows(1000);
    size_t full = strlen(many);
    char *cut = malloc(full + 4);
    assert(cut != NULL);
    memcpy(cut, many, full);
    memcpy(cut + full, "2026", 4);
    expect_recovery(dir, many, full, many, 0);
    expect_recovery(dir, cut, full + 4, many, 4);
    free(cut);
    /* Its last row was found as well. */
    static struct store s;
    assert(store_init(&s, csv) == 0);
    put_rows(&s, &(uint32_t){ 990 }, 10);
    assert(store_shutdown(&s) == 0);
    expect_file(dir, "r.csv", many);
    free(many);

    /* Replays, per sensor, after a partial row whose own seq must not count. */
    write_file(csv, ROWS WALL "3000,light,8,", strlen(ROWS WALL "3000,light,8,"));
    assert(log_open(logp, "test_store") == 0);
    assert(store_init(&s, csv) == 0);
    put(&s, SENSOR_LIGHT, 6, 1000);
    put(&s, SENSOR_LIGHT, 7, 2000);
    put(&s, SENSOR_LIGHT, 8, 3000);
    put(&s, SENSOR_SOIL, 2, 1000);
    put(&s, SENSOR_SOIL, 3, 2000);
    put(&s, SENSOR_LIGHT, 0, 4000); /* sensor restarted: new, not a replay */
    assert(store_shutdown(&s) == 0);
    expect_file(dir, "r.csv", ROWS
                WALL "3000,light,8,1.00,\n"
                WALL "2000,soil,3,1.00,\n"
                WALL "4000,light,0,1.00,\n");

    /* The last row counts, not the highest seq. */
    assert(store_init(&s, csv) == 0);
    put(&s, SENSOR_LIGHT, 0, 4000);
    put(&s, SENSOR_LIGHT, 1, 5000);
    assert(store_shutdown(&s) == 0);
    expect_file(dir, "r.csv", ROWS
                WALL "3000,light,8,1.00,\n"
                WALL "2000,soil,3,1.00,\n"
                WALL "4000,light,0,1.00,\n"
                WALL "5000,light,1,1.00,\n");

    /* A row from an earlier boot: the sensor's new seq 0 is not a replay. */
#define OLD_BOOT STORE_HEADER WALL "9223372036854775807,light,500,1.00,\n"
    write_file(csv, OLD_BOOT, strlen(OLD_BOOT));
    assert(store_init(&s, csv) == 0);
    put(&s, SENSOR_LIGHT, 0, 1000);
    assert(store_shutdown(&s) == 0);
    expect_file(dir, "r.csv", OLD_BOOT WALL "1000,light,0,1.00,\n");
    assert(log_close() == 0);

    assert(unlink(csv) == 0);
    assert(unlink(logp) == 0);
    assert(rmdir(dir) == 0);
}

/* Daily mode recovers yesterday's file and today's; today's rows are newer. */
static void test_recovery_daily(void)
{
    char dir[] = "/tmp/test_store_recday-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char logp[64], path[2][64], name[2][32], want[2][512];
    assert(snprintf(logp, sizeof logp, "%s/log", dir) < (int)sizeof logp);

    time_t now = time(NULL);
    if (now % 86400 > 86400 - 5) { /* don't let midnight pass during the test */
        sleep_ms(6000);
        now = time(NULL);
    }
    struct msg_reading r[2][2]; /* [yesterday, today][light, soil or next light] */
    for (int d = 0; d < 2; d++) {
        time_t t = now - (1 - d) * 86400;
        struct tm tm;
        assert(gmtime_r(&t, &tm) != NULL);
        assert(strftime(name[d], sizeof name[d], "%Y-%m-%d.csv", &tm) == 14);
        assert(snprintf(path[d], sizeof path[d], "%s/%s", dir, name[d]) < (int)sizeof path[d]);
        r[d][0] = reading(SENSOR_LIGHT, 10 + (uint32_t)d, 1.0, 0);
        r[d][1] = reading(SENSOR_SOIL, 4 + (uint32_t)d, 1.0, 0);
        char a[STORE_ROW_MAX], b[STORE_ROW_MAX];
        for (int i = 0; i < 2; i++) {
            r[d][i].timestamp_ns = (int64_t)t * 1000000000;
            r[d][i].mono_ns = 1000 + d;
        }
        assert(store_format_row(a, sizeof a, &r[d][0]) > 0);
        assert(store_format_row(b, sizeof b, &r[d][1]) > 0);
        assert(snprintf(want[d], sizeof want[d], "%s%s%s", STORE_HEADER, a, b)
               < (int)sizeof want[d]);
        /* Yesterday: both rows, then a partial one. Today: light, part of soil. */
        char data[600];
        int n = d == 0 ? snprintf(data, sizeof data, "%s%.9s", want[d], a)
                       : snprintf(data, sizeof data, "%s%s%.30s", STORE_HEADER, a, b);
        assert(n > 0 && n < (int)sizeof data);
        write_file(path[d], data, (size_t)n);
    }

    assert(log_open(logp, "test_store") == 0);
    static struct store s;
    assert(store_init_daily(&s, dir) == 0);
    for (int d = 0; d < 2; d++)
        for (int i = 0; i < 2; i++)
            assert(store_put(&s, &r[d][i]) == 0); /* only today's soil is new */
    assert(store_shutdown(&s) == 0);
    assert(log_close() == 0);

    char *log = slurp(logp);
    char line[128];
    for (int d = 0; d < 2; d++) {
        expect_file(dir, name[d], want[d]);
        assert(snprintf(line, sizeof line, " STORE_RECOVERED bytes=%d csv=%s\n",
                        d == 0 ? 9 : 30, path[d]) < (int)sizeof line);
        assert(strstr(log, line) != NULL);
        assert(unlink(path[d]) == 0);
    }
    free(log);
    assert(unlink(logp) == 0);
    assert(rmdir(dir) == 0);
}

int main(void)
{
    test_format();
    test_open_append();
    test_batch();
    test_backpressure();
    test_daily();
    test_policy();
    test_recovery();
    test_recovery_daily();
    printf("test_store: all asserts passed\n");
    return 0;
}
