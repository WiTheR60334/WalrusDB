#define _POSIX_C_SOURCE 200809L
#include "../../src/common/failpoint.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Runs `hits` failpoint hits named `name` in a forked child with
 * WALRUS_FAILPOINT=env (NULL = unset). The child reports how many hits it
 * survived through a pipe. Returns the child's exit code; *survived gets the
 * number of hits completed before the crash. */
static int run_child(const char *env, const char *name, int hits, int *survived) {
    int p[2];
    if (pipe(p) != 0) return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(p[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        if (env) setenv("WALRUS_FAILPOINT", env, 1);
        else unsetenv("WALRUS_FAILPOINT");
        wdb_failpoint_reset();
        for (int i = 0; i < hits; i++) {
            WDB_FAILPOINT("some_other_point");
            WDB_FAILPOINT(name);
            char c = 1;
            if (write(p[1], &c, 1) != 1) _exit(99);
        }
        _exit(0);
    }
    close(p[1]);
    int count = 0;
    char c;
    while (read(p[0], &c, 1) == 1) count++;
    close(p[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    *survived = count;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_unset_never_crashes(void) {
    int survived = -1;
    CHECK(run_child(NULL, "after_log_append", 5, &survived) == 0);
    CHECK(survived == 5);
}

static void test_named_point_crashes_on_first_hit(void) {
    int survived = -1;
    CHECK(run_child("after_log_append", "after_log_append", 5, &survived) == WDB_EXIT_FAILPOINT);
    CHECK(survived == 0);
}

static void test_other_point_does_not_crash(void) {
    int survived = -1;
    CHECK(run_child("mid_split", "after_log_append", 5, &survived) == 0);
    CHECK(survived == 5);
}

static void test_nth_hit(void) {
    int survived = -1;
    CHECK(run_child("before_commit_sync:3", "before_commit_sync", 10, &survived) ==
          WDB_EXIT_FAILPOINT);
    CHECK(survived == 2);
}

static void test_malformed_is_ignored(void) {
    int survived = -1;
    CHECK(run_child("mid_split:0", "mid_split", 3, &survived) == 0);
    CHECK(survived == 3);
    CHECK(run_child("mid_split:abc", "mid_split", 3, &survived) == 0);
    CHECK(survived == 3);
    CHECK(run_child(":5", "mid_split", 3, &survived) == 0);
    CHECK(survived == 3);
}

/* Many threads passing through failpoints at once, with none armed, is safe
 * (this is the test that matters under TSan). */
static void *hammer(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) WDB_FAILPOINT("during_redo");
    return NULL;
}

static void test_concurrent_hits_unarmed(void) {
    unsetenv("WALRUS_FAILPOINT");
    wdb_failpoint_reset();
    pthread_t th[8];
    for (int i = 0; i < 8; i++) CHECK(pthread_create(&th[i], NULL, hammer, NULL) == 0);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    CHECK(1); /* reaching here without a crash is the pass */
}

int main(void) {
    RUN(test_unset_never_crashes);
    RUN(test_named_point_crashes_on_first_hit);
    RUN(test_other_point_does_not_crash);
    RUN(test_nth_hit);
    RUN(test_malformed_is_ignored);
    RUN(test_concurrent_hits_unarmed);
    return CHECK_SUMMARY("test_failpoint");
}
