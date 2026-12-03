#define _POSIX_C_SOURCE 200809L

#include "store.h"

#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STORE_PATH_MAX 4096

static const struct {
    uint32_t bit;
    const char *name;
} flag_names[] = {
    { MSG_FLAG_SIMULATED,    "SYNTHETIC" },
    { MSG_FLAG_SENSOR_ERROR, "ERROR" },
    { MSG_FLAG_OUT_OF_RANGE, "OUT_OF_RANGE" },
};

static int write_all_once(int fd, const char *buf, size_t len)
{
    ssize_t n;
    do {
        n = write(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    if ((size_t)n != len)
        return -EIO;
    return 0;
}

int store_open(const char *path)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -errno;

    struct stat st;
    int rc;
    if (fstat(fd, &st) < 0) {
        rc = -errno;
        goto fail;
    }
    if (st.st_size == 0) {
        rc = write_all_once(fd, STORE_HEADER, sizeof STORE_HEADER - 1);
        if (rc < 0) {
            /* A partial header would stop the next open from writing one. */
            if (ftruncate(fd, 0) < 0)
                log_warn(EV_SYSCALL_FAIL, "op=ftruncate csv=%s err=%s", path, strerror(errno));
            goto fail;
        }
    }
    return fd;

fail:
    (void)close(fd);
    return rc;
}

int store_format_row(char *buf, size_t size, const struct msg_reading *r)
{
    const char *sensor = sensor_kind_name(r->sensor_id);
    if (sensor == NULL)
        return -EINVAL;

    time_t sec = (time_t)(r->timestamp_ns / 1000000000LL);
    long ms = (long)((r->timestamp_ns % 1000000000LL) / 1000000LL);
    if (ms < 0) { /* before the epoch: keep ms in [0, 999] */
        sec--;
        ms += 1000;
    }
    struct tm tm;
    if (gmtime_r(&sec, &tm) == NULL)
        memset(&tm, 0, sizeof tm);

    int n = snprintf(buf, size, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ,%lld,%s,%u,%.2f,",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, ms,
                     (long long)r->mono_ns, sensor, r->seq, r->value);
    if (n < 0)
        return -EIO;
    size_t len = (size_t)n;
    if (len >= size)
        return -ENOSPC;

    int first = 1;
    for (size_t i = 0; i < sizeof flag_names / sizeof flag_names[0]; i++) {
        if (!(r->flags & flag_names[i].bit))
            continue;
        n = snprintf(buf + len, size - len, "%s%s", first ? "" : "|", flag_names[i].name);
        if (n < 0)
            return -EIO;
        len += (size_t)n;
        if (len >= size)
            return -ENOSPC;
        first = 0;
    }
    if (len + 2 > size) /* '\n' and NUL */
        return -ENOSPC;
    buf[len++] = '\n';
    buf[len] = '\0';
    return (int)len;
}

int store_append(int fd, const struct msg_reading *r)
{
    char row[STORE_ROW_MAX];
    int n = store_format_row(row, sizeof row, r);
    if (n < 0)
        return n;
    return write_all_once(fd, row, (size_t)n);
}

int store_close(int fd)
{
    /* On Linux the fd is released even when close() fails, so never retry. */
    if (close(fd) < 0)
        return -errno;
    return 0;
}

/* ---- Batched store ---------------------------------------------------- */

/* Write all of buf, retrying EINTR and short writes. The store is the file's
 * only writer, so finishing a short write cannot interleave rows. */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Returns 0 or -errno. Only EINTR is retried (see store.h). */
static int sync_fd(int fd)
{
    while (fsync(fd) < 0) {
        if (errno == EINTR)
            continue;
        if (errno == EINVAL)
            return 0; /* not a file that can be synced, e.g. a FIFO */
        return -errno;
    }
    return 0;
}

/* Make day's file ("YYYY-MM-DD", not NUL-terminated) the open one. On failure
 * returns -errno and leaves no file open, so the next call tries again. */
static int open_day(struct store *s, const char *day)
{
    if (s->fd >= 0) {
        if (memcmp(s->day, day, STORE_DAY_LEN) == 0)
            return 0;
        int rc = store_close(s->fd);
        s->fd = -1;
        if (rc < 0)
            log_error(EV_STORE_ERROR, "op=close csv=%s/%s.csv err=%s",
                      s->dir, s->day, strerror(-rc));
    }

    memcpy(s->day, day, STORE_DAY_LEN);
    s->day[STORE_DAY_LEN] = '\0';
    char path[STORE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s.csv", s->dir, s->day);
    if (n < 0)
        return -EIO;
    if ((size_t)n >= sizeof path)
        return -ENAMETOOLONG;
    int fd = store_open(path);
    if (fd < 0)
        return fd;
    s->fd = fd;
    return 0;
}

/* Write and fsync a batch, in daily mode sending each run of same-day rows to its day's
 * file. Failures are logged; returns the first one's -errno, or 0. */
static int write_batch(struct store *s, const struct store_buf *b)
{
    int err = 0;
    const char *p = b->data, *end = b->data + b->len;
    while (p < end) {
        const char *run = p;
        uint32_t rows = 0;
        const char *op = "write";
        int rc = 0;
        if (s->dir == NULL) {
            p = end;
            rows = b->rows;
        } else {
            /* Every buffered row is complete: date first, '\n' last. */
            do {
                p = (const char *)memchr(p, '\n', (size_t)(end - p)) + 1;
                rows++;
            } while (p < end && memcmp(p, run, STORE_DAY_LEN) == 0);
            op = "open";
            rc = open_day(s, run);
        }
        if (rc == 0) {
            op = "write";
            rc = write_all(s->fd, run, (size_t)(p - run));
        }
        if (rc == 0) {
            op = "fsync";
            rc = sync_fd(s->fd);
        }
        if (rc < 0) {
            log_error(EV_STORE_ERROR, "op=%s rows=%u bytes=%zu err=%s",
                      op, rows, (size_t)(p - run), strerror(-rc));
            if (err == 0)
                err = rc;
        }
    }
    return err;
}

static void *writer_main(void *arg)
{
    struct store *s = arg;

    pthread_mutex_lock(&s->mu);
    for (;;) {
        while (s->pending == NULL && !s->stopping)
            pthread_cond_wait(&s->cv, &s->mu);
        if (s->pending == NULL)
            break; /* stopping, nothing left */
        struct store_buf *b = s->pending;
        pthread_mutex_unlock(&s->mu);

        /* The slow part, done without the lock. */
        int rc = write_batch(s, b);

        pthread_mutex_lock(&s->mu);
        if (rc < 0 && s->write_err == 0)
            s->write_err = rc;
        b->len = 0;
        b->rows = 0;
        s->pending = NULL;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* Start the writer thread. On failure closes s->fd and returns -errno. */
static int start_writer(struct store *s)
{
    int rc = pthread_mutex_init(&s->mu, NULL);
    if (rc != 0)
        goto fail_fd;
    rc = pthread_cond_init(&s->cv, NULL);
    if (rc != 0)
        goto fail_mu;
    rc = pthread_create(&s->writer, NULL, writer_main, s);
    if (rc != 0)
        goto fail_cv;
    return 0;

fail_cv:
    pthread_cond_destroy(&s->cv);
fail_mu:
    pthread_mutex_destroy(&s->mu);
fail_fd:
    (void)close(s->fd);
    s->fd = -1;
    return -rc;
}

int store_init(struct store *s, const char *path)
{
    memset(s, 0, sizeof *s);
    s->active = &s->bufs[0];

    s->fd = store_open(path);
    if (s->fd < 0)
        return s->fd;
    return start_writer(s);
}

int store_init_daily(struct store *s, const char *dir)
{
    memset(s, 0, sizeof *s);
    s->active = &s->bufs[0];
    s->fd = -1;
    s->dir = dir;

    if (mkdir(dir, 0755) < 0 && errno != EEXIST)
        return -errno;

    struct timespec now;
    struct tm tm;
    char today[STORE_DAY_LEN + 1];
    if (clock_gettime(CLOCK_REALTIME, &now) < 0)
        return -errno;
    if (gmtime_r(&now.tv_sec, &tm) == NULL
        || strftime(today, sizeof today, "%Y-%m-%d", &tm) != STORE_DAY_LEN)
        return -EOVERFLOW;
    int rc = open_day(s, today);
    if (rc < 0)
        return rc;
    return start_writer(s);
}

/* Under s->mu: give the active buffer to the writer. Caller checked that
 * the writer is idle. */
static void hand_off(struct store *s)
{
    s->pending = s->active;
    s->active = s->active == &s->bufs[0] ? &s->bufs[1] : &s->bufs[0];
    pthread_cond_signal(&s->cv);
}

/* Under s->mu, after a successful hand-off: end a backpressure episode.
 * Returns the episode's drop count (0 if there was none). */
static uint64_t end_drop_episode(struct store *s)
{
    if (!s->dropping)
        return 0;
    uint64_t n = s->dropped;
    s->dropping = false;
    s->dropped = 0;
    return n;
}

static int64_t mono_ns(void)
{
    struct timespec ts;
    /* CLOCK_MONOTONIC cannot fail with a valid pointer. */
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

void store_set_policy(struct store *s, uint32_t rows, long ms)
{
    pthread_mutex_lock(&s->mu);
    s->flush_rows = rows;
    s->flush_ns = (int64_t)ms * 1000000;
    pthread_mutex_unlock(&s->mu);
}

/* Under s->mu: true if the active buffer has reached the row limit. */
static bool rows_due(const struct store *s)
{
    return s->flush_rows != 0 && s->active->rows >= s->flush_rows;
}

int store_put(struct store *s, const struct msg_reading *r)
{
    char row[STORE_ROW_MAX];
    int n = store_format_row(row, sizeof row, r);
    if (n < 0)
        return n;

    /* Decide under the lock; log after dropping it. */
    bool early = false, drop = false, first_drop = false;
    uint32_t early_rows = 0;
    size_t early_bytes = 0;
    uint64_t recovered = 0;

    pthread_mutex_lock(&s->mu);
    if (s->active->len + (size_t)n > sizeof s->active->data) {
        if (s->pending != NULL) {
            drop = true;
            first_drop = !s->dropping;
            s->dropping = true;
            s->dropped++;
        } else {
            early = true;
            early_rows = s->active->rows;
            early_bytes = s->active->len;
            hand_off(s);
            recovered = end_drop_episode(s);
        }
    }
    if (!drop) {
        if (s->active->rows == 0)
            s->active->first_ns = mono_ns();
        memcpy(s->active->data + s->active->len, row, (size_t)n);
        s->active->len += (size_t)n;
        s->active->rows++;
        if (s->pending == NULL && rows_due(s)) {
            hand_off(s);
            recovered = end_drop_episode(s);
        }
    }
    pthread_mutex_unlock(&s->mu);

    if (recovered > 0)
        log_warn(EV_STORE_ERROR, "reason=backpressure recovered=1 dropped=%llu",
                 (unsigned long long)recovered);
    if (early)
        log_warn(EV_STORE_FLUSH, "reason=full rows=%u bytes=%zu", early_rows, early_bytes);
    if (first_drop)
        log_error(EV_STORE_ERROR, "reason=backpressure buffers=2 bytes=%d",
                  (int)sizeof s->bufs);
    return drop ? -ENOBUFS : 0;
}

void store_flush_due(struct store *s)
{
    uint64_t recovered = 0;
    pthread_mutex_lock(&s->mu);
    if (s->pending == NULL && s->active->len > 0
        && (rows_due(s) || mono_ns() - s->active->first_ns >= s->flush_ns)) {
        hand_off(s);
        recovered = end_drop_episode(s);
    }
    pthread_mutex_unlock(&s->mu);
    if (recovered > 0)
        log_warn(EV_STORE_ERROR, "reason=backpressure recovered=1 dropped=%llu",
                 (unsigned long long)recovered);
}

int store_shutdown(struct store *s)
{
    pthread_mutex_lock(&s->mu);
    while (s->pending != NULL)
        pthread_cond_wait(&s->cv, &s->mu);
    if (s->active->len > 0)
        hand_off(s);
    uint64_t lost = end_drop_episode(s);
    s->stopping = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);

    if (lost > 0)
        log_warn(EV_STORE_ERROR, "reason=backpressure recovered=1 dropped=%llu",
                 (unsigned long long)lost);

    int rc = pthread_join(s->writer, NULL);
    if (rc != 0)
        log_error(EV_SYSCALL_FAIL, "op=pthread_join err=%s", strerror(rc));
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);

    int err = s->write_err;
    int crc = s->fd >= 0 ? store_close(s->fd) : 0;
    s->fd = -1;
    if (err == 0 && rc != 0)
        err = -rc;
    if (err == 0)
        err = crc;
    return err;
}
