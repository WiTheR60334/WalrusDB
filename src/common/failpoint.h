/* Failpoints: named places in the engine where a test can make the process
 * "crash" (exit without cleanup) to exercise recovery.
 *
 * Grown from the banking project's BANK_FAILPOINT / maybe_failpoint.
 *
 * Set the environment variable before the process starts:
 *
 *   WALRUS_FAILPOINT=name        crash the first time `name` is reached
 *   WALRUS_FAILPOINT=name:N      crash the Nth time `name` is reached (N >= 1)
 *
 * The crash is _exit(WDB_EXIT_FAILPOINT): no atexit handlers, no stdio flush,
 * no buffered page writes, just like kill -9 from the engine's point of view.
 *
 * Build with -DWALRUS_NO_FAILPOINTS to compile every WDB_FAILPOINT to nothing.
 */
#ifndef WALRUS_FAILPOINT_H
#define WALRUS_FAILPOINT_H

#define WDB_EXIT_FAILPOINT 86

#ifdef WALRUS_NO_FAILPOINTS
#define WDB_FAILPOINT(name) ((void)0)
#else
#define WDB_FAILPOINT(name) wdb_failpoint_hit(name)
#endif

/* Called by WDB_FAILPOINT. Cheap when no failpoint is configured. */
void wdb_failpoint_hit(const char *name);

/* Test hook: forget the parsed environment and hit counters so the next hit
 * reads WALRUS_FAILPOINT again. Not thread-safe; call it with no engine
 * threads running. */
void wdb_failpoint_reset(void);

#endif
