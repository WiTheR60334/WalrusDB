/* Takes the place of the C library's fsync and fdatasync in walrus-bench, for all
 * engines alike: counts the syncs, and can make each one slower. */
#define _DEFAULT_SOURCE /* syscall */
#include "syncs.h"

#include <errno.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static atomic_uint_fast64_t count;
static long delay_us;

uint64_t bench_syncs(void) { return atomic_load(&count); }
void bench_set_sync_delay(long us) { delay_us = us; }

static int counted(long call, int fd) {
    atomic_fetch_add(&count, 1);
    if (delay_us > 0) {
        struct timespec t = { delay_us / 1000000, delay_us % 1000000 * 1000 };
        while (nanosleep(&t, &t) != 0 && errno == EINTR);
    }
    return (int)syscall(call, fd);
}

int fsync(int fd) { return counted(SYS_fsync, fd); }
int fdatasync(int fd) { return counted(SYS_fdatasync, fd); }
