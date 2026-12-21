#define _POSIX_C_SOURCE 200809L
#include "../../src/common/io.h"
#include "check.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-io-XXXXXX";

static int open_tmp(const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
    return open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
}

static void fill_pattern(unsigned char *buf, size_t n, uint32_t seed) {
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        buf[i] = (unsigned char)x;
    }
}

static void test_write_then_read_roundtrip(void) {
    int fd = open_tmp("roundtrip");
    CHECK(fd >= 0);
    enum { N = 1 << 20 };
    unsigned char *out = malloc(N), *in = malloc(N);
    fill_pattern(out, N, 7);
    CHECK(wdb_pwrite_full(fd, out, N, 4096) == WDB_IO_OK);
    CHECK(wdb_fdatasync(fd) == 0);
    memset(in, 0, N);
    CHECK(wdb_pread_full(fd, in, N, 4096) == WDB_IO_OK);
    CHECK(memcmp(in, out, N) == 0);

    /* The hole before offset 4096 reads back as zeros. */
    unsigned char hole[4096];
    CHECK(wdb_pread_full(fd, hole, sizeof(hole), 0) == WDB_IO_OK);
    int zeros = 1;
    for (size_t i = 0; i < sizeof(hole); i++) zeros &= hole[i] == 0;
    CHECK(zeros);
    free(out);
    free(in);
    close(fd);
}

static void test_read_past_eof_is_short(void) {
    int fd = open_tmp("short");
    CHECK(fd >= 0);
    char data[100];
    memset(data, 'a', sizeof(data));
    CHECK(wdb_pwrite_full(fd, data, sizeof(data), 0) == WDB_IO_OK);
    char buf[200];
    CHECK(wdb_pread_full(fd, buf, sizeof(buf), 0) == WDB_IO_SHORT);
    CHECK(wdb_pread_full(fd, buf, 10, 100) == WDB_IO_SHORT);
    CHECK(wdb_pread_full(fd, buf, 100, 0) == WDB_IO_OK);
    CHECK(wdb_pread_full(fd, buf, 0, 1000) == WDB_IO_OK); /* zero-length is a no-op */
    close(fd);
}

static void test_bad_fd_is_error(void) {
    char buf[16] = {0};
    errno = 0;
    CHECK(wdb_pread_full(-1, buf, sizeof(buf), 0) == WDB_IO_ERR);
    CHECK(errno == EBADF);
    errno = 0;
    CHECK(wdb_pwrite_full(-1, buf, sizeof(buf), 0) == WDB_IO_ERR);
    CHECK(errno == EBADF);
    CHECK(wdb_fdatasync(-1) == -1);
}

static void test_fsync_dir(void) {
    CHECK(wdb_fsync_dir(tmpdir) == 0);
    CHECK(wdb_fsync_dir("/nonexistent/walrus/dir") == -1);
}

/* A failed sync must stop the process with WDB_EXIT_FATAL_IO, never return. */
static void test_sync_or_die_stops_on_failure(void) {
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO); /* keep test output clean */
        wdb_sync_or_die(-1, "test sync");
        _exit(0); /* not reached */
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == WDB_EXIT_FATAL_IO);

    /* And a good sync returns normally. */
    int fd = open_tmp("syncok");
    CHECK(fd >= 0);
    wdb_sync_or_die(fd, "test sync");
    close(fd);
}

/* Threads writing disjoint ranges of one file never clobber each other. */
#define THREADS 8
#define CHUNK (64 * 1024)
struct writer { int fd; int id; int ok; };

static void *writer_main(void *arg) {
    struct writer *w = arg;
    unsigned char *buf = malloc(CHUNK), *back = malloc(CHUNK);
    w->ok = 1;
    for (int round = 0; round < 20; round++) {
        fill_pattern(buf, CHUNK, (uint32_t)(w->id * 1000 + round));
        off_t off = (off_t)w->id * CHUNK;
        if (wdb_pwrite_full(w->fd, buf, CHUNK, off) != WDB_IO_OK ||
            wdb_pread_full(w->fd, back, CHUNK, off) != WDB_IO_OK ||
            memcmp(buf, back, CHUNK) != 0)
            w->ok = 0;
    }
    free(buf);
    free(back);
    return NULL;
}

static void test_concurrent_disjoint_writes(void) {
    int fd = open_tmp("concurrent");
    CHECK(fd >= 0);
    pthread_t th[THREADS];
    struct writer w[THREADS];
    for (int i = 0; i < THREADS; i++) {
        w[i] = (struct writer){ .fd = fd, .id = i, .ok = 0 };
        CHECK(pthread_create(&th[i], NULL, writer_main, &w[i]) == 0);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].ok);
    }
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == (off_t)THREADS * CHUNK);
    close(fd);
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_write_then_read_roundtrip);
    RUN(test_read_past_eof_is_short);
    RUN(test_bad_fd_is_error);
    RUN(test_fsync_dir);
    RUN(test_sync_or_die_stops_on_failure);
    RUN(test_concurrent_disjoint_writes);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_io");
}
