#ifndef WALRUS_BENCH_SYNCS_H
#define WALRUS_BENCH_SYNCS_H

#include <stdint.h>

uint64_t bench_syncs(void); /* fsync and fdatasync calls so far, by any engine */
void bench_set_sync_delay(long us); /* added to every one, to act like a slower disk */

#endif
