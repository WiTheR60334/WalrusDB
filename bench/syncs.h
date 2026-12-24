#ifndef WALRUS_BENCH_SYNCS_H
#define WALRUS_BENCH_SYNCS_H

#include <stdint.h>

uint64_t bench_syncs(void);   /* fsync and fdatasync calls so far, by any engine */
uint64_t bench_sync_ns(void); /* and how long they took, added up */
void bench_settle(void);      /* wait until everything written so far is on disk */
void bench_set_sync_delay(long us); /* added to every one, to act like a slower disk */

#endif
