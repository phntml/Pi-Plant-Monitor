#define _GNU_SOURCE /* accept4, SOCK_CLOEXEC, MSG_NOSIGNAL */

#include "sock.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int log_err(const char *func, const char *call, const char *detail, int err)
{
    if (detail != NULL)
        fprintf(stderr, "%s: %s(%s): %s\n", func, call, detail, strerror(err));
    else
        fprintf(stderr, "%s: %s: %s\n", func, call, strerror(err));
    return -err;
}

static int fill_addr(const char *func, const char *path, struct sockaddr_un *addr)
{
    if (path == NULL || path[0] == '\0')
        return log_err(func, "path", "(empty)", EINVAL);

    size_t n = strlen(path);
    memset(addr, 0, sizeof *addr);
    if (n >= sizeof addr->sun_path)
        return log_err(func, "path", path, ENAMETOOLONG);

    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, path, n + 1);
    return 0;
}

int sock_listen(const char *path, int backlog)
{
    struct sockaddr_un addr;
    int rc = fill_addr(__func__, path, &addr);
    if (rc < 0)
        return rc;

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return log_err(__func__, "socket", NULL, errno);

    if (unlink(path) < 0 && errno != ENOENT) {
        rc = log_err(__func__, "unlink", path, errno);
        goto cleanup;
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        rc = log_err(__func__, "bind", path, errno);
        goto cleanup;
    }
    if (listen(fd, backlog) < 0) {
        rc = log_err(__func__, "listen", path, errno);
        goto cleanup_unlink;
    }
    return fd;

cleanup_unlink:
    if (unlink(path) < 0)
        log_err(__func__, "unlink", path, errno);
cleanup:
    sock_close(fd);
    return rc;
}

int sock_accept(int listen_fd)
{
    int fd;
    do {
        fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0)
        return log_err(__func__, "accept4", NULL, errno);
    return fd;
}

int sock_connect(const char *path)
{
    struct sockaddr_un addr;
    int rc = fill_addr(__func__, path, &addr);
    if (rc < 0)
        return rc;

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return log_err(__func__, "socket", NULL, errno);

    /* An interrupted connect may still complete in the background, so
     * EINTR is reported rather than retried. */
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        rc = log_err(__func__, "connect", path, errno);
        sock_close(fd);
        return rc;
    }
    return fd;
}

int sock_send(int fd, const struct msg *m)
{
    ssize_t n;
    do {
        n = send(fd, m, sizeof *m, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == EPIPE || errno == ECONNRESET)
            return SOCK_DISCONNECTED;
        return log_err(__func__, "send", NULL, errno);
    }
    /* SEQPACKET sends are all-or-nothing; anything else is a kernel bug. */
    if ((size_t)n != sizeof *m)
        return log_err(__func__, "send", "short write", EIO);
    return 0;
}

int sock_recv(int fd, struct msg *m)
{
    struct iovec iov = { .iov_base = m, .iov_len = sizeof *m };
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
    ssize_t n;
    do {
        n = recvmsg(fd, &mh, 0);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == ECONNRESET)
            return SOCK_DISCONNECTED;
        return log_err(__func__, "recvmsg", NULL, errno);
    }
    if (n == 0)
        return SOCK_DISCONNECTED;
    if (mh.msg_flags & MSG_TRUNC)
        return log_err(__func__, "recvmsg", "message too long", EMSGSIZE);
    if ((size_t)n != sizeof *m)
        return log_err(__func__, "recvmsg", "message too short", EBADMSG);
    return 0;
}

int sock_heartbeat_fd(const char *arg)
{
    if (arg == NULL || arg[0] < '0' || arg[0] > '9')
        return -EINVAL;
    errno = 0;
    char *end;
    long v = strtol(arg, &end, 10);
    if (errno != 0 || *end != '\0' || v < 3 || v > INT_MAX)
        return -EINVAL;
    int fd = (int)v;
    /* Look in /proc first rather than probe a possibly closed fd with
     * fcntl(), which fd checkers (valgrind --track-fds) report as an error. */
    char path[32];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    if (access(path, F_OK) < 0)
        return -EBADF;
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0)
        return -EBADF;
    return fd;
}

/* Send one heartbeat datagram of len bytes; see sock_heartbeat(). */
static int send_beat(int fd, const void *buf, size_t len)
{
    ssize_t n;
    do {
        n = send(fd, buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        return -errno;
    return 0;
}

int sock_heartbeat(int fd)
{
    static const char beat = 'h';
    return send_beat(fd, &beat, 1);
}

int sock_heartbeat_stats(int fd, const struct sock_hub_stats *s)
{
    unsigned char buf[SOCK_HUB_BEAT_SIZE];
    buf[0] = 'h';
    memcpy(buf + 1, s, sizeof *s);
    return send_beat(fd, buf, sizeof buf);
}

int sock_close(int fd)
{
    /* On Linux the fd is released even when close() fails, so never retry. */
    if (close(fd) < 0)
        return log_err(__func__, "close", NULL, errno);
    return 0;
}
