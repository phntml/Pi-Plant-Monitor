#define _XOPEN_SOURCE 700 /* realpath, mkdtemp */
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Acceptance tests for the supervisor.
 *
 * Startup (both runs): `supervisor --backend=fake` must log CHILD_STARTED with
 * a name and pid for the hub, then light_proc and soil_proc; all three must be
 * its children, and both sensors must reach the hub.
 *
 * Clean shutdown: on SIGTERM every child must exit 0 (CHILD_EXITED code=0),
 * the hub last, then the supervisor, leaving no process or socket behind.
 *
 * Child deaths: kill -9 on each child in turn must produce CHILD_EXITED with
 * its name, pid and sig=KILL, and the child must already be reaped: a zombie
 * still answers kill(pid, 0), a reaped child gives ESRCH. The supervisor keeps
 * running, and afterwards stops cleanly with nothing left to reap.
 */

#define CHILDREN 3

static const char *const names[CHILDREN] = { "hub", "light_proc", "soil_proc" };
static char tmpdir[] = "/tmp/test_supervisor-XXXXXX";

/* The hub's default CSV directory, whose parents must exist. */
static const char *const dirs[] = { "docs", "docs/evidence", "docs/evidence/readings" };

static long parent_of(long pid)
{
    char path[64], line[256];
    assert(snprintf(path, sizeof path, "/proc/%ld/status", pid) < (int)sizeof path);
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    long ppid = -1;
    while (ppid < 0 && fgets(line, sizeof line, f) != NULL)
        (void)sscanf(line, "PPid: %ld", &ppid);
    assert(fclose(f) == 0);
    return ppid;
}

static void remove_csvs(void)
{
    DIR *d = opendir(dirs[2]);
    assert(d != NULL);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char path[512];
        assert(snprintf(path, sizeof path, "%s/%s", dirs[2], e->d_name) < (int)sizeof path);
        assert(unlink(path) == 0);
    }
    assert(closedir(d) == 0);
}

static char prog[512]; /* absolute path of the supervisor */

/* Start the supervisor in tmpdir and wait until the system is up. Its stderr,
 * shared with its children, is returned in *err and the children's pids, in
 * table order, in pids. */
static pid_t start_system(FILE **err, long pids[CHILDREN])
{
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t sup = fork();
    assert(sup >= 0);
    if (sup == 0) {
        if (dup2(pfd[1], STDERR_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execl(prog, "supervisor", "--backend=fake", (char *)NULL);
        _exit(127);
    }
    assert(close(pfd[1]) == 0);
    *err = fdopen(pfd[0], "r");
    assert(*err != NULL);

    /* Both sensors log START only after connecting to the hub. */
    char line[1024];
    int started = 0, connected = 0;
    while (started < CHILDREN || connected < 2) {
        assert(fgets(line, sizeof line, *err) != NULL); /* must not exit */
        fputs(line, stderr);
        assert(strstr(line, "] CHILD_EXITED ") == NULL);
        const char *ev = strstr(line, "] CHILD_STARTED ");
        if (ev != NULL) {
            char name[32];
            assert(started < CHILDREN);
            assert(sscanf(ev, "] CHILD_STARTED name=%31s pid=%ld", name, &pids[started]) == 2);
            assert(strcmp(name, names[started]) == 0); /* hub first */
            started++;
        }
        if (strstr(line, "_proc[") != NULL && strstr(line, "] START ") != NULL)
            connected++;
    }
    for (int i = 0; i < CHILDREN; i++)
        assert(parent_of(pids[i]) == (long)sup);
    return sup;
}

/* SIGTERM the supervisor and read its output to EOF (all processes gone).
 * Returns the number of CHILD_EXITED lines; each must say code=0, and the
 * hub's must come last. */
static int stop_system(pid_t sup, FILE *err)
{
    assert(kill(sup, SIGTERM) == 0);
    char line[1024];
    int exited = 0, stopped = 0;
    while (fgets(line, sizeof line, err) != NULL) {
        fputs(line, stderr);
        const char *ev = strstr(line, "] CHILD_EXITED ");
        if (ev != NULL) {
            char name[32];
            long pid;
            int code;
            assert(sscanf(ev, "] CHILD_EXITED name=%31s pid=%ld code=%d", name, &pid, &code) == 3);
            assert(code == 0);
            exited++;
            assert((strcmp(name, "hub") == 0) == (exited == CHILDREN)); /* hub last */
        }
        if (strstr(line, " supervisor[") != NULL && strstr(line, "] STOP") != NULL)
            stopped++;
    }
    assert(fclose(err) == 0);
    assert(stopped == 1);

    int status;
    assert(waitpid(sup, &status, 0) == sup);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return exited;
}

static void test_clean_shutdown(void)
{
    /* A stale socket file must not be taken for a running hub. */
    FILE *stale = fopen("hub.sock", "w");
    assert(stale != NULL && fclose(stale) == 0);

    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);
    assert(stop_system(sup, err) == CHILDREN);
    for (int i = 0; i < CHILDREN; i++)
        assert(kill((pid_t)pids[i], 0) < 0 && errno == ESRCH);
    assert(access("hub.sock", F_OK) != 0); /* the hub removed it */
}

static void test_kill9_each_child(void)
{
    FILE *err;
    long pids[CHILDREN];
    pid_t sup = start_system(&err, pids);

    /* Sensors first, then the hub. */
    const int order[CHILDREN] = { 1, 2, 0 };
    for (int k = 0; k < CHILDREN; k++) {
        int i = order[k];
        assert(kill((pid_t)pids[i], SIGKILL) == 0);

        char want[96], line[1024];
        assert(snprintf(want, sizeof want, "] CHILD_EXITED name=%s pid=%ld sig=KILL\n",
                        names[i], pids[i]) < (int)sizeof want);
        do {
            assert(fgets(line, sizeof line, err) != NULL); /* supervisor must not exit */
            fputs(line, stderr);
        } while (strstr(line, want) == NULL);
        assert(strstr(line, " WARN supervisor[") != NULL);

        /* Logged only after waitpid, so it must be gone, not a zombie. */
        assert(kill((pid_t)pids[i], 0) < 0 && errno == ESRCH);
        assert(waitpid(sup, NULL, WNOHANG) == 0); /* supervisor still running */
    }

    /* Nothing left to stop or reap. */
    assert(stop_system(sup, err) == 0);
    assert(unlink("hub.sock") == 0); /* the killed hub could not remove it */
}

int main(int argc, char **argv)
{
    (void)argc;
    /* build/bin/tests/test_supervisor -> build/bin/supervisor */
    const char *slash = strrchr(argv[0], '/');
    assert(slash != NULL);
    char rel[512];
    int n = snprintf(rel, sizeof rel, "%.*s/../supervisor", (int)(slash - argv[0]), argv[0]);
    assert(n > 0 && (size_t)n < sizeof rel);
    char *abs = realpath(rel, NULL);
    assert(abs != NULL);
    n = snprintf(prog, sizeof prog, "%s", abs);
    assert(n > 0 && (size_t)n < sizeof prog);
    free(abs);

    assert(mkdtemp(tmpdir) != NULL);
    assert(chdir(tmpdir) == 0);
    for (int i = 0; i < 2; i++) /* the hub creates the last one */
        assert(mkdir(dirs[i], 0755) == 0);

    test_clean_shutdown();
    test_kill9_each_child();

    remove_csvs();
    for (int i = 2; i >= 0; i--)
        assert(rmdir(dirs[i]) == 0);
    assert(chdir("/") == 0);
    assert(rmdir(tmpdir) == 0);

    printf("test_supervisor: all asserts passed\n");
    return 0;
}
