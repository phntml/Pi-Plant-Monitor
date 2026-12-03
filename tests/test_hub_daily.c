#define _XOPEN_SOURCE 700 /* realpath, mkdtemp */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "store.h"

/*
 * Acceptance test for daily CSV files: restarting the hub never adds a second
 * header.
 *
 * The hub runs three times on the same --csv-dir, each time storing COUNT
 * readings from a fake light sensor, and is stopped with SIGTERM, SIGKILL and
 * SIGTERM. Every file must then be named YYYY-MM-DD.csv, start with the header,
 * never repeat it, and hold only rows of its own date. (Normally that is one
 * file; two if the test runs across midnight UTC.)
 */

#define RUNS  3
#define COUNT 5

static char bindir[512];
static char tmpdir[] = "/tmp/test_hub_daily-XXXXXX";

/* Start bin/<prog> in tmpdir. If err is not NULL, it gets the child's stderr. */
static pid_t spawn(const char *prog, const char *const args[4], FILE **err)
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
        execl(path, prog, args[0], args[1], args[2], args[3], (char *)NULL);
        _exit(127);
    }
    if (err != NULL) {
        assert(close(pfd[1]) == 0);
        *err = fdopen(pfd[0], "r");
        assert(*err != NULL);
    }
    return pid;
}

static int wait_exit(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));
    return WEXITSTATUS(status);
}

static void wait_for(FILE *err, const char *needle)
{
    char line[1024];
    do {
        assert(fgets(line, sizeof line, err) != NULL); /* hub must not exit */
        fputs(line, stderr);
    } while (strstr(line, needle) == NULL);
}

/* Check every file in the CSV directory; returns the total number of rows. */
static int check_files(bool remove)
{
    char dir[64];
    assert(snprintf(dir, sizeof dir, "%s/readings", tmpdir) < (int)sizeof dir);
    DIR *d = opendir(dir);
    assert(d != NULL);

    int files = 0, rows = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        files++;
        int y, m, day, end = 0;
        assert(sscanf(e->d_name, "%4d-%2d-%2d.csv%n", &y, &m, &day, &end) == 3);
        assert(end == STORE_DAY_LEN + 4 && e->d_name[end] == '\0');

        char path[400];
        assert(snprintf(path, sizeof path, "%s/%s", dir, e->d_name) < (int)sizeof path);
        FILE *f = fopen(path, "r");
        assert(f != NULL);
        char line[256];
        assert(fgets(line, sizeof line, f) != NULL);
        assert(strcmp(line, STORE_HEADER) == 0);
        while (fgets(line, sizeof line, f) != NULL) {
            /* Also rules out a second header. */
            assert(strncmp(line, e->d_name, STORE_DAY_LEN) == 0);
            assert(strchr(line, '\n') != NULL);
            rows++;
        }
        assert(fclose(f) == 0);
        if (remove)
            assert(unlink(path) == 0);
    }
    assert(closedir(d) == 0);
    assert(files >= 1);
    if (remove)
        assert(rmdir(dir) == 0);
    return rows;
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_hub_daily -> build/bin */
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

    const char *both[4] = { "--csv=r.csv", "--csv-dir=readings", NULL, NULL };
    assert(wait_exit(spawn("hub", both, NULL)) == 2);

    const char *hub_args[4] = { "--socket=h.sock", "--csv-dir=readings",
                                "--flush-ms=1", NULL };
    const char *light_args[4] = { "--backend=fake", "--socket=h.sock",
                                  "--count=5", "--period-ms=10" };
    for (int run = 1; run <= RUNS; run++) {
        FILE *err;
        pid_t hub = spawn("hub", hub_args, &err);
        wait_for(err, "] START ");
        assert(wait_exit(spawn("light_proc", light_args, NULL)) == 0);
        wait_for(err, "] SENSOR_DISCONNECTED ");

        if (run == 2) {
            /* Killed, the hub can't flush: wait until the rows are on disk. */
            for (int i = 0; i < 100 && check_files(false) != run * COUNT; i++) {
                struct timespec ts = { .tv_nsec = 50000000L };
                (void)nanosleep(&ts, NULL);
            }
            assert(kill(hub, SIGKILL) == 0);
            int status;
            assert(waitpid(hub, &status, 0) == hub);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        } else {
            assert(kill(hub, SIGTERM) == 0);
            wait_for(err, "] STOP");
            assert(wait_exit(hub) == 0);
        }
        assert(fclose(err) == 0);
        assert(check_files(run == RUNS) == run * COUNT);
    }

    assert(rmdir(tmpdir) == 0);
    printf("test_hub_daily: all asserts passed\n");
    return 0;
}
