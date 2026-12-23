/* Log manager: the append-only log, in the files walrus-<base LSN>.wal.
 *
 * An LSN is a record's position in the log, counted in bytes from the start of
 * the database's life. It never goes down. The log is cut into segments so that
 * its old end can be deleted. Each is a file with a 32-byte header stating the
 * LSN of its first record, then records. A record is never split over two. A
 * segment is complete and synced before the next one is created, so only the last
 * one can have a torn end. (Stage 5 had a single file, walrus.wal. It is still
 * accepted as a segment.)
 *
 * Appending copies the record into memory. It becomes durable when wdb_log_flush
 * writes and syncs it.
 *
 * Group commit: threads that flush at the same time share one sync. One of them
 * leads: it syncs for all while the others sleep, and those who come too late for
 * that sync wait for the next. Before syncing, the leader gives the threads it
 * served last time a moment to come back, never longer than half a sync or 1 ms.
 * A thread on its own is never made to wait.
 *
 * Failures: a failed sync stops the process (wdb_sync_or_die). A failed write
 * stops the log: from then on nothing can be made durable, so every flush and
 * reserve returns WDB_LOG_IO, and through the WAL rule no page reaches the data
 * file either. What was durable before stays so; the database has to be
 * reopened.
 *
 * Thread-safe, except for open, reset and close. wdb_log_drop_before may run
 * beside anything but reads of what it drops.
 */
#ifndef WALRUS_LOG_H
#define WALRUS_LOG_H

#include <stddef.h>
#include <stdint.h>

#include "logrec.h"

typedef struct wdb_log wdb_log;

#define WDB_LOG_OK       0
#define WDB_LOG_IO      -50 /* a system call failed, now or earlier */
#define WDB_LOG_CORRUPT -51 /* not a log file, or no whole record at that LSN */
#define WDB_LOG_NOMEM   -52
#define WDB_LOG_EOF     -53 /* a scan has reached the end */

#define WDB_LOG_FILE_HEADER 32 /* also the LSN of a new database's first record */

typedef struct {
    uint64_t syncs;
    uint64_t bytes; /* records in the log now, in memory or on disk */
} wdb_log_stats;

/* Open the log whose files start with path ("dir/walrus"), or create an empty
 * one. A segment that has reached segment_size bytes is followed by a new one.
 *
 * checkpoint_lsn comes from the data file. Records are checked from the start up
 * to the first one that is missing, torn or damaged, which is where the log ends;
 * anything after it is cut off. If there are records from checkpoint_lsn on,
 * *pending is set to 1: the database needs recovery. Otherwise the data file has
 * everything, and the log starts out empty. */
int wdb_log_open(const char *path, uint64_t segment_size, uint64_t checkpoint_lsn, wdb_log **out,
                 int *pending);

/* Close without writing. Flush first. */
void wdb_log_close(wdb_log *log);

/* Add a record and return its LSN. Sets rec->lsn and rec->length. Never fails:
 * if the log has stopped, the record can never become durable. */
uint64_t wdb_log_append(wdb_log *log, wdb_logrec *rec);

/* Call before a group of appends that must not be cut short. Returns an error
 * if the log has stopped, or if it had too much in memory and could not write
 * it out. */
int wdb_log_reserve(wdb_log *log);

/* Turn group commit on (the default) or off. When it is off, every flush of a
 * record that was not durable at the time of the call does a sync of its own. Set
 * it before other threads use the log. */
void wdb_log_set_group_commit(wdb_log *log, int on);

/* Make the log durable up to and including the record at lsn. */
int wdb_log_flush(wdb_log *log, uint64_t lsn);
int wdb_log_flush_all(wdb_log *log);

/* Is the record at lsn durable already? */
int wdb_log_is_durable(wdb_log *log, uint64_t lsn);

/* Stop the log, as a failed write does. For when the pages in memory can no
 * longer be trusted. */
void wdb_log_stop(wdb_log *log);
int  wdb_log_stopped(wdb_log *log);

/* Read the record at lsn, from memory or the file. buf needs WDB_LOGREC_MAX
 * bytes; rec points into it. */
int wdb_log_read(wdb_log *log, uint64_t lsn, unsigned char *buf, wdb_logrec *rec);

uint64_t wdb_log_base(wdb_log *log); /* LSN of the oldest record kept */
uint64_t wdb_log_end(wdb_log *log);  /* LSN the next record will get */

/* Read the records in order, much faster than one by one. Only for records that
 * were there when the log was opened, and not beside anything that drops them. */
typedef struct wdb_log_scan wdb_log_scan;
int  wdb_log_scan_open(wdb_log *log, uint64_t lsn, wdb_log_scan **out);
/* Returns WDB_LOG_EOF after the last. rec is valid until the next call. */
int  wdb_log_scan_next(wdb_log_scan *s, wdb_logrec *rec);
void wdb_log_scan_close(wdb_log_scan *s);

/* Delete the segments that only hold records before lsn. */
int wdb_log_drop_before(wdb_log *log, uint64_t lsn);

/* Drop every record. Only with everything flushed, wdb_log_end recorded as the
 * checkpoint, and no other thread using the log. */
int wdb_log_reset(wdb_log *log);

void wdb_log_get_stats(wdb_log *log, wdb_log_stats *out);

#endif
