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
 * Batching (struct store): rows are formatted into one of two fixed buffers
 * that live inside struct store, so nothing is allocated after store_init()
 * and memory never grows. A writer thread owns the disk write: the caller
 * only copies rows into the active buffer and swaps buffers, never waiting
 * on I/O. Hand-offs happen on store_flush() (periodic) or early, logged as
 * STORE_FLUSH reason=full, when the active buffer has no room for a row.
 * If that happens while the writer is still busy with the other buffer, the
 * new row is dropped (-ENOBUFS) rather than blocking; each such episode is
 * logged as STORE_ERROR reason=backpressure, and again with recovered=1 and
 * the drop count once a hand-off succeeds.
 *
 * Row identity: (sensor, seq). After a hub restart, sensors replay their
 * recent readings, so the same (sensor, seq) can appear twice; readers must
 * treat later copies as duplicates. Startup recovery (not yet implemented)
 * will drop replayed readings that are already stored.
 *
 * Not yet: fsync policy, daily files, retention, recovery.
 */

#define STORE_HEADER  "wall_time,mono_ns,sensor,seq,value,flags\n"
#define STORE_ROW_MAX 128 /* bytes, including '\n' */

/*
 * Open (creating, mode 0644) the CSV at path for appending; write the header
 * if the file is empty. Close-on-exec. Returns the fd or -errno.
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

#define STORE_BATCH_ROWS  64
#define STORE_BATCH_BYTES (STORE_BATCH_ROWS * STORE_ROW_MAX) /* per buffer */

struct store_buf {
    char data[STORE_BATCH_BYTES];
    size_t len;
    uint32_t rows;
};

/* Fields are private to store.c. */
struct store {
    int fd;
    pthread_t writer;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct store_buf bufs[2];
    struct store_buf *active;  /* caller's thread fills this one */
    struct store_buf *pending; /* being written; NULL while the writer is idle */
    bool stopping;
    bool dropping;             /* in a backpressure episode */
    uint64_t dropped;          /* rows dropped in the current episode */
    int write_err;             /* first failed write's -errno, else 0 */
};

/*
 * store_open(path) and start the writer thread. The thread inherits the
 * caller's signal mask, so block any signals it must not receive first.
 * s must stay valid until store_shutdown(). Returns 0 or -errno.
 */
int store_init(struct store *s, const char *path);

/*
 * Format r and copy it into the active buffer. Never waits on I/O. Returns 0,
 * -EINVAL for an unknown sensor_id, or -ENOBUFS if the row was dropped
 * because both buffers are full (already logged).
 */
int store_put(struct store *s, const struct msg_reading *r);

/* Hand buffered rows to the writer if it is idle; otherwise leave them for
 * the next call. Never waits on I/O. */
void store_flush(struct store *s);

/*
 * Write out everything buffered, stop the writer thread and close the file.
 * Blocks until done. Returns 0 or -errno (a failed write or close).
 */
int store_shutdown(struct store *s);

#endif /* STORE_H */
