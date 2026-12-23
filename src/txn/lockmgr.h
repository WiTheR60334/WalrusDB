/* Lock manager: shared and exclusive locks on keys and on pages, held by
 * transactions until they end.
 *
 * Any number of transactions can hold a lock shared; an exclusive lock has one
 * holder. Requests that cannot be granted wait in line, first come first served,
 * so a stream of readers cannot starve a writer. A holder of a shared lock may
 * ask for it exclusively; that request goes ahead of the line.
 *
 * There is no deadlock detection: a wait ends with WDB_LOCK_TIMED_OUT at its
 * deadline, and the caller is expected to roll back.
 *
 * Thread-safe, but one locker belongs to one thread at a time.
 */
#ifndef WALRUS_LOCKMGR_H
#define WALRUS_LOCKMGR_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "../storage/page.h"

#define WDB_LOCK_OK          0
#define WDB_LOCK_TIMED_OUT -40
#define WDB_LOCK_NOMEM     -41
#define WDB_LOCK_HELD      -42 /* wdb_lock_try: someone else is in the way */

typedef enum { WDB_LOCK_S = 1, WDB_LOCK_X = 2 } wdb_lock_mode;

#define WDB_LOCK_NAME_MAX 65

/* What is locked. Build one with the functions below. */
typedef struct {
    uint32_t hash;
    uint8_t len;
    unsigned char name[WDB_LOCK_NAME_MAX]; /* a tag byte, then the key or page number */
} wdb_lock_id;

void wdb_lock_id_key(wdb_lock_id *id, const void *key, size_t klen); /* klen <= 64 */
void wdb_lock_id_page(wdb_lock_id *id, wdb_pgno pgno);

typedef struct wdb_lockmgr wdb_lockmgr;

/* The locks one transaction holds. Start with it zeroed. */
typedef struct {
    struct lock_hold *holds;
} wdb_locker;

wdb_lockmgr *wdb_lockmgr_create(void); /* NULL if out of memory */
void wdb_lockmgr_destroy(wdb_lockmgr *lm);

/* Take the lock only if that needs no waiting. */
int wdb_lock_try(wdb_lockmgr *lm, wdb_locker *who, const wdb_lock_id *id, wdb_lock_mode mode);

/* Take the lock, waiting until deadline (CLOCK_MONOTONIC) if need be. */
int wdb_lock_wait(wdb_lockmgr *lm, wdb_locker *who, const wdb_lock_id *id, wdb_lock_mode mode,
                  const struct timespec *deadline);

/* Does anyone but who hold the lock exclusively? who may be NULL. */
int wdb_lock_is_exclusive(wdb_lockmgr *lm, const wdb_locker *who, const wdb_lock_id *id);

/* Does who hold the lock exclusively? */
int wdb_lock_owns(wdb_lockmgr *lm, const wdb_locker *who, const wdb_lock_id *id);

void wdb_unlock_pages(wdb_lockmgr *lm, wdb_locker *who); /* page locks only */
void wdb_unlock_all(wdb_lockmgr *lm, wdb_locker *who);

/* Number of things locked or waited for now. For tests. */
size_t wdb_lockmgr_count(wdb_lockmgr *lm);

#endif
