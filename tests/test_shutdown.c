#define _XOPEN_SOURCE 700 /* realpath */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "msg.h"
#include "sock.h"

/*
 * Clean shutdown of the sensor processes: a running light_proc / soil_proc
 * sent SIGTERM must stop sampling, close its hub socket and backend, log
 * SIGNAL, SENSOR_EXIT and finally STOP, and exit 0.
 *
 * The test plays the hub itself. While the sensor runs, /proc/<pid>/fd must
 * hold only stdin/stdout/stderr and the hub socket. Leaks at exit are caught
 * by the sanitizers (make asan) and by valgrind --track-fds (make memcheck),
 * both of which make the sensor exit nonzero.
 */

#define MIN_READINGS 3

static char bindir[512];
static char tmpdir[] = "/tmp/test_shutdown-XXXXXX";

/* Start bin/<prog> in tmpdir; its stderr goes to a pipe returned in *err_fd. */
static pid_t spawn(const char *prog, const char *const args[3], int *err_fd)
{
    char path[600];
    int n = snprintf(path, sizeof path, "%s/%s", bindir, prog);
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
        execl(path, prog, args[0], args[1], args[2], (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err_fd = pfd[0];
    return pid;
}

/*
 * Descriptors open in pid, other than 0, 1 and 2; *sockets counts sockets.
 * Under valgrind the process also holds valgrind's own descriptors, which
 * sit at or above the RLIMIT_NOFILE valgrind reports to its client; the
 * sensor inherits this test's limit, so those are skipped.
 */
static int count_fds(pid_t pid, int *sockets)
{
    struct rlimit rl;
    assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
    char dir[64];
    assert(snprintf(dir, sizeof dir, "/proc/%ld/fd", (long)pid) < (int)sizeof dir);
    DIR *d = opendir(dir);
    assert(d != NULL);
    int extra = 0;
    *sockets = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        long fd = atol(e->d_name);
        if (fd <= 2 || (rl.rlim_cur != RLIM_INFINITY && (rlim_t)fd >= rl.rlim_cur))
            continue;
        extra++;
        char link[128], target[256];
        assert(snprintf(link, sizeof link, "%s/%s", dir, e->d_name) < (int)sizeof link);
        ssize_t n = readlink(link, target, sizeof target - 1);
        assert(n > 0);
        target[n] = '\0';
        if (strncmp(target, "socket:", 7) == 0)
            (*sockets)++;
    }
    assert(closedir(d) == 0);
    return extra;
}

static void test_sigterm(int lfd, const char *prog)
{
    const char *args[3] = { "--backend=fake", "--socket=h.sock", "--period-ms=10" };
    int err_fd;
    pid_t pid = spawn(prog, args, &err_fd);

    int fd = sock_accept(lfd);
    assert(fd >= 0);

    /* Readings are flowing, so the signal handlers are installed. */
    int readings = 0, heartbeats = 0;
    while (readings < MIN_READINGS || heartbeats < 1) {
        struct msg m;
        assert(sock_recv(fd, &m) == 0);
        if (m.type == MSG_READING)
            readings++;
        else if (m.type == MSG_HEARTBEAT)
            heartbeats++;
    }

    int sockets;
    assert(count_fds(pid, &sockets) == 1);
    assert(sockets == 1);

    assert(kill(pid, SIGTERM) == 0);

    /* The sensor stops sending and closes its end. */
    for (;;) {
        struct msg m;
        int rc = sock_recv(fd, &m);
        if (rc == SOCK_DISCONNECTED)
            break;
        assert(rc == 0);
    }
    assert(sock_close(fd) == 0);

    char err[8192];
    size_t len = 0;
    ssize_t n;
    while ((n = read(err_fd, err + len, sizeof err - 1 - len)) > 0)
        len += (size_t)n;
    assert(n == 0);
    err[len] = '\0';
    assert(close(err_fd) == 0);
    fputs(err, stderr);

    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0);

    assert(strstr(err, "] SIGNAL sig=TERM ") != NULL);
    assert(strstr(err, "] SENSOR_EXIT code=0 reason=signal sig=TERM ") != NULL);
    assert(strstr(err, "Z ERROR ") == NULL); /* no ERROR-level log lines */

    /* SIGNAL, then SENSOR_EXIT (logged once resources are closed), then
     * STOP as the last log line. Other text (e.g. valgrind's summary under
     * make memcheck) may follow, but no further log line may. */
    const char *sig = strstr(err, "] SIGNAL ");
    const char *exit_line = strstr(err, "] SENSOR_EXIT ");
    const char *stop = strstr(err, "] STOP ");
    assert(stop != NULL);
    assert(sig < exit_line && exit_line < stop);
    assert(strstr(stop, "Z INFO ") == NULL && strstr(stop, "Z WARN ") == NULL);
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_shutdown -> build/bin */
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
    char sock[64];
    assert(snprintf(sock, sizeof sock, "%s/h.sock", tmpdir) < (int)sizeof sock);
    int lfd = sock_listen(sock, 4);
    assert(lfd >= 0);

    test_sigterm(lfd, "light_proc");
    test_sigterm(lfd, "soil_proc");

    assert(sock_close(lfd) == 0);
    assert(unlink(sock) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_shutdown: all asserts passed\n");
    return 0;
}
