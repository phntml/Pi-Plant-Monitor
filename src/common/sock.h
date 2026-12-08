#ifndef SOCK_H
#define SOCK_H

#include "msg.h"

/*
 * Helpers for Unix-domain SOCK_SEQPACKET sockets carrying struct msg.
 *
 * SOCK_SEQPACKET keeps message boundaries, so one sock_send() arrives as
 * exactly one sock_recv().
 *
 * Return values:
 *   >= 0               success (a file descriptor for listen/accept/connect)
 *   SOCK_DISCONNECTED  the peer closed the connection (send/recv only)
 *   < 0                -errno; the error has already been logged to stderr
 *
 * All descriptors are created close-on-exec, and sending never raises
 * SIGPIPE, so a closed peer cannot kill the process.
 */

#define SOCK_DISCONNECTED 1

/* Create a listening socket at path, removing a stale socket file first. */
int sock_listen(const char *path, int backlog);

/* Accept one connection on a listening socket. Retries on EINTR. */
int sock_accept(int listen_fd);

/* Connect to the listening socket at path. */
int sock_connect(const char *path);

/* Send one message. */
int sock_send(int fd, const struct msg *m);

/*
 * Receive one message into m. A packet that is not exactly sizeof(struct msg)
 * is consumed and reported as -EMSGSIZE (too long) or -EBADMSG (too short),
 * so the connection stays usable.
 */
int sock_recv(int fd, struct msg *m);

/*
 * Supervisor heartbeats. A supervised child is given one end of a SOCK_DGRAM
 * socketpair as an inherited fd (--heartbeat-fd=N) and sends a 1-byte
 * datagram on it every couple of seconds to say "my main loop is running".
 * This is pure liveness: it must not depend on the hub or on sensor reads.
 */

/*
 * Validate a --heartbeat-fd value: a decimal fd >= 3 that is open. Marks it
 * close-on-exec. Returns the fd, or -EINVAL (not a number >= 3) or -EBADF
 * (not open). Logs nothing; the caller reports a usage error.
 */
int sock_heartbeat_fd(const char *arg);

/*
 * Send one heartbeat without blocking and without SIGPIPE. A full buffer
 * (EAGAIN) counts as success: the supervisor already has unread beats.
 * Returns 0 or -errno, not logged: callers log the first failure only.
 */
int sock_heartbeat(int fd);

/*
 * The hub's heartbeat also carries its running totals, so the supervisor can
 * report them: one datagram of the 'h' byte then this struct, in host byte
 * order (both ends are on the same machine). Counts are since the hub started.
 */
struct sock_hub_stats {
    uint64_t readings;   /* readings accepted (passed the seq check) */
    uint64_t seq_gaps;   /* SEQ_GAP events */
    uint64_t seq_missed; /* readings skipped over, summed across gaps */
};

#define SOCK_HUB_BEAT_SIZE (1 + sizeof(struct sock_hub_stats))

/* sock_heartbeat(), with s appended. Same return values. */
int sock_heartbeat_stats(int fd, const struct sock_hub_stats *s);

/* Close fd, logging any error. Returns 0 or -errno. */
int sock_close(int fd);

#endif /* SOCK_H */
