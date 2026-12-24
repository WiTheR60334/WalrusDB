/* Takes the place of the C library's fsync and fdatasync in walrus-bench, for all
 * engines alike: counts and times the syncs, and can make each one slower. */
#define _DEFAULT_SOURCE /* syscall, sync */
#include "syncs.h"

#include <errno.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static atomic_uint_fast64_t count, total_ns;
static long delay_us;

uint64_t bench_syncs(void) { return atomic_load(&count); }
uint64_t bench_sync_ns(void) { return atomic_load(&total_ns); }
void bench_settle(void) { sync(); }
void bench_set_sync_delay(long us) { delay_us = us; }

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int counted(long call, int fd) {
    uint64_t t0 = now_ns();
    if (delay_us > 0) {
        struct timespec t = { delay_us / 1000000, delay_us % 1000000 * 1000 };
        while (nanosleep(&t, &t) != 0 && errno == EINTR);
    }
    int rc = (int)syscall(call, fd);
    int err = errno;
    atomic_fetch_add(&count, 1);
    atomic_fetch_add(&total_ns, now_ns() - t0);
    errno = err;
    return rc;
}

int fsync(int fd) { return counted(SYS_fsync, fd); }
int fdatasync(int fd) { return counted(SYS_fdatasync, fd); }
