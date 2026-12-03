#ifndef STORE_H
#define STORE_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "msg.h"

/*
 * Minimal reading store: one CSV row per reading, appended with a single
 * write() to a file opened O_APPEND.
 *
 *   wall_time,mono_ns,sensor,seq,value,flags
 *   2026-11-25T18:03:07.412Z,5123456789,light,42,1234.56,SYNTHETIC
 *
 *   wall_time  reading's CLOCK_REALTIME, UTC, ISO 8601, millisecond precision
 *   mono_ns    reading's CLOCK_MONOTONIC in nanoseconds (for intervals,
 *              jitter and gaps; unaffected by wall-clock changes)
 *   sensor     light | soil
 *   seq        per-sensor sequence number
 *   value      two decimals
 *   flags      '|'-separated, always in this order, empty if none:
 *                SYNTHETIC     MSG_FLAG_SIMULATED (no real hardware)
 *                ERROR         MSG_FLAG_SENSOR_ERROR
 *                OUT_OF_RANGE  MSG_FLAG_OUT_OF_RANGE
 *
 * Daily files (store_init_daily): rows go to DIR/YYYY-MM-DD.csv, named by the
 * UTC date in the row's own wall_time, so a row flushed or replayed after
 * midnight still lands in the day it was taken. The header is written only
 * to an empty file, so reopening a day's file never repeats it.
 *
 * Batching (struct store): rows are formatted into one of two fixed buffers
 * that live inside struct store, so nothing is allocated after store_init()
 * and memory never grows. A writer thread owns the disk write: the caller
 * only copies rows into the active buffer and swaps buffers, never waiting
 * on I/O. Hand-offs follow the flush policy below; one forced because the
 * active buffer has no room for a row is logged as STORE_FLUSH reason=full.
 * If that happens while the writer is still busy with the other buffer, the
 * new row is dropped (-ENOBUFS) rather than blocking; each such episode is
 * logged as STORE_ERROR reason=backpressure, and again with recovered=1 and
 * the drop count once a hand-off succeeds.
 *
 * Flush policy (store_set_policy): a buffer is handed off once it holds a set
 * number of rows or its oldest row reaches a set age, whichever is first. Each
 * flush is write() then one fsync(), both on the writer thread. A flush whose
 * rows span two days goes to two files and so needs one fsync() for each.
 * While the writer is busy a due flush waits, and rows keep collecting in the
 * active buffer. A failed fsync() is logged as STORE_ERROR op=fsync and not
 * retried: the kernel may have dropped the data, and a second fsync() would
 * then wrongly succeed.
 *
 * Startup recovery (store_init, store_init_daily), before anything is appended:
 *
 *   - Partial last row: a hub killed mid-write can leave a file that does not
 *     end in '\n'. It is truncated to its last complete row, fsynced, and
 *     logged as STORE_RECOVERED bytes=<removed> csv=<path>. A file that ends in
 *     '\n' is only read, and nothing is logged.
 *   - Replayed readings: after a hub restart, sensors resend their recent
 *     readings. The last row of each sensor is read from the CSV, and
 *     store_put() drops a reading whose seq and mono_ns are both at or below
 *     that row's. seq alone is not enough: it restarts at 0 with the sensor
 *     process, whose readings are new and have a later mono_ns. A row with a
 *     mono_ns still in the future is from an earlier boot (CLOCK_MONOTONIC
 *     restarted), so it cannot be replayed and is ignored. Not covered: if the
 *     hub starts later into this boot than that row was into its own, readings
 *     taken earlier in this boot than that mono_ns can be dropped.
 *
 * Daily mode recovers yesterday's file (if there is one) and then today's, as
 * readings replayed just after midnight belong to yesterday.
 *
 * Not yet: retention.
 */

#define STORE_HEADER  "wall_time,mono_ns,sensor,seq,value,flags\n"
#define STORE_ROW_MAX 128 /* bytes, including '\n' */

/*
 * Open (creating, mode 0644) the CSV at path for appending; write the header
 * if the file is empty. Close-on-exec. Returns the fd or -errno. A header
 * that could only be partly written is removed again, so a retry starts clean.
 */
int store_open(const char *path);

/*
 * Format one row, '\n'-terminated and NUL-terminated, into buf.
 * Returns the row length (without the NUL), -EINVAL for an unknown
 * sensor_id, or -ENOSPC if buf is too small.
 */
int store_format_row(char *buf, size_t size, const struct msg_reading *r);

/* Append one row to fd with a single write(). Returns 0 or -errno. */
int store_append(int fd, const struct msg_reading *r);

/* Close fd. Returns 0 or -errno. */
int store_close(int fd);

#define STORE_DAY_LEN 10 /* "YYYY-MM-DD", also the start of every row */

#define STORE_BATCH_ROWS  64
#define STORE_BATCH_BYTES (STORE_BATCH_ROWS * STORE_ROW_MAX) /* per buffer */

/*
 * The hub's flush policy. PLACEHOLDERS until the sensors are calibrated on real
 * hardware. At the default sample rates (light 1/s, soil 1 per 10 s) the row
 * limit is reached about every 9 s; the age limit covers light being down,
 * when soil alone would need 100 s. Keep the row limit below the sensors'
 * replay ring (SENSOR_RING_LEN), so a killed hub's unflushed rows are resent.
 */
#define STORE_FLUSH_ROWS 10
#define STORE_FLUSH_MS   15000L
_Static_assert(STORE_FLUSH_ROWS <= STORE_BATCH_ROWS, "row limit must fit in a buffer");

struct store_buf {
    char data[STORE_BATCH_BYTES];
    size_t len;
    uint32_t rows;
    int64_t first_ns; /* CLOCK_MONOTONIC when the first row was added */
};

/* Fields are private to store.c. */
struct store {
    /* fd and day belong to the writer thread while it runs. */
    int fd;                      /* -1: daily file could not be opened */
    const char *dir;             /* daily files' directory; NULL = one fixed file */
    char day[STORE_DAY_LEN + 1]; /* date of the open daily file */
    pthread_t writer;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct store_buf bufs[2];
    struct store_buf *active;  /* caller's thread fills this one */
    struct store_buf *pending; /* being written; NULL while the writer is idle */
    bool stopping;
    bool dropping;             /* in a backpressure episode */
    uint64_t dropped;          /* rows dropped in the current episode */
    int write_err;             /* first failed open, write or fsync's -errno, else 0 */
    uint32_t flush_rows;       /* policy: 0 = no row limit */
    int64_t flush_ns;          /* policy: 0 = any age is due */
    /* Each sensor's last stored row at startup, by sensor_id; [0] unused. Set
     * during init, then only read. */
    struct {
        bool valid;
        uint32_t seq;
        int64_t mono_ns;
    } last[SENSOR_SOIL + 1];
};

/*
 * Recover path (see above), store_open() it and start the writer thread. The
 * thread inherits the caller's signal mask, so block any signals it must not
 * receive first.
 * s must stay valid until store_shutdown(). Returns 0 or -errno.
 */
int store_init(struct store *s, const char *path);

/*
 * Like store_init(), but write daily files in dir (see above). Creates dir if
 * missing (not its parents) and opens today's file, so a bad dir fails here.
 * Failing to recover yesterday's file is only logged (STORE_ERROR op=recover).
 * dir is not copied; it must stay valid until store_shutdown().
 *
 * If a later day's file can't be opened, that is logged as STORE_ERROR
 * op=open, the rows for it are lost, and the next batch tries again.
 */
int store_init_daily(struct store *s, const char *dir);

/*
 * Set the flush policy: flush at `rows` rows (0 = no row limit) or once the
 * oldest buffered row is `ms` old (0 = at every store_flush_due()). Call after
 * init and before the first store_put(). Until then both are 0.
 */
void store_set_policy(struct store *s, uint32_t rows, long ms);

/*
 * Format r and copy it into the active buffer, handing the buffer to the
 * writer if that reaches the row limit. Never waits on I/O. Returns 0 (also
 * for a replayed reading that is already stored, which is dropped),
 * -EINVAL for an unknown sensor_id, or -ENOBUFS if the row was dropped
 * because both buffers are full (already logged).
 */
int store_put(struct store *s, const struct msg_reading *r);

/* Hand buffered rows to the writer if the policy says they are due and it is
 * idle; otherwise leave them for the next call. Call periodically: the age
 * limit is only checked here. Never waits on I/O. */
void store_flush_due(struct store *s);

/*
 * Write and fsync everything buffered, stop the writer thread and close the file.
 * Blocks until done. Returns 0 or -errno (a failed open, write, fsync or
 * close).
 */
int store_shutdown(struct store *s);

#endif /* STORE_H */
