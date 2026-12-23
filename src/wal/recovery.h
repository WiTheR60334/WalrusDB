/* Undoing logged changes, and recovery after a crash (ARIES).
 *
 * Recovery runs on the buffer pool, before anything else uses the database:
 *
 *   analysis  reads the log from the last checkpoint to its end, to find the
 *             transactions that never finished and the oldest change that may
 *             be missing in the data file.
 *   redo      repeats every logged change from there on that a page does not
 *             have yet, which its page_lsn tells. That includes changes of
 *             unfinished transactions, and of rollbacks. Then the pages are as
 *             they were in memory when the process died.
 *   undo      rolls the unfinished transactions back, newest change first. Each
 *             undone change is logged as a CLR that says which one is next.
 *
 * A crash during recovery does no harm. The next one starts over from the same
 * checkpoint: redo skips what has reached the file, repeats the CLRs, and undo
 * goes on where they end.
 */
#ifndef WALRUS_RECOVERY_H
#define WALRUS_RECOVERY_H

#include "../buffer/bufpool.h"
#include "log.h"

/* Applies one step of undo or redo: wdb_bp_patch, or something on top of it. */
typedef int (*wdb_patch_fn)(void *target, wdb_pgno pgno, const wdb_patch *patches, size_t n,
                            uint64_t lsn, int flags);

/* A rollback in progress. */
typedef struct {
    uint64_t txn_id;
    uint64_t last_lsn; /* the transaction's newest record */
    uint64_t next_lsn; /* the record to deal with next; 0 = done */
} wdb_undo;

/* Deal with one record: if it is a change, log a CLR and put the old bytes back. */
int wdb_undo_step(wdb_log *log, wdb_undo *u, wdb_patch_fn apply, void *target);

typedef struct {
    uint64_t log_bytes;  /* log read, from where redo started */
    uint64_t redone;      /* page changes repeated */
    uint64_t undone;      /* page changes undone */
    uint64_t rolled_back; /* transactions those belong to */
} wdb_recovery_info;

/* Recover after wdb_log_open reported pending. checkpoint_lsn is the one in the
 * file header. bp must already follow the WAL rule for this log. Afterwards the
 * data file has everything and the log is empty. */
int wdb_recover(wdb_bufpool *bp, wdb_log *log, uint64_t checkpoint_lsn, wdb_recovery_info *out);

#endif
