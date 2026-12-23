/* Log manager: the append-only file walrus.wal.
 *
 * An LSN is a record's position in the log, counted in bytes from the start of
 * the database's life. It never goes down. The file holds the log from its base
 * LSN on: a 32-byte file header stating the base, then the records. After a
 * checkpoint the older records are dropped and the base moves up.
 *
 * Appending copies the record into memory. It becomes durable when wdb_log_flush
 * writes and syncs it. Threads that flush at the same time share one sync.
 *
 * Failures: a failed sync stops the process (wdb_sync_or_die). A failed write
 * stops the log: from then on nothing can be made durable, so every flush and
 * reserve returns WDB_LOG_IO, and through the WAL rule no page reaches the data
 * file either. What was durable before stays so; the database has to be
 * reopened.
 *
 * Thread-safe, except for open, reset and close.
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

#define WDB_LOG_FILE_HEADER 32 /* also the LSN of a new database's first record */

typedef struct {
    uint64_t syncs;
    uint64_t bytes; /* records in the log now, in memory or on disk */
} wdb_log_stats;

/* Open the log at path, creating it if it does not exist.
 *
 * checkpoint_lsn comes from the data file: every change before it is already
 * there. Records are checked from the start up to the first one that is missing,
 * torn or damaged, which is where the log ends. If records from checkpoint_lsn
 * on exist, *pending is set to 1, the file is left untouched, and nothing may be
 * appended: the database needs recovery. */
int wdb_log_open(const char *path, uint64_t checkpoint_lsn, wdb_log **out, int *pending);

/* Close without writing. Flush first. */
void wdb_log_close(wdb_log *log);

/* Add a record and return its LSN. Sets rec->lsn and rec->length. Never fails:
 * if the log has stopped, the record can never become durable. */
uint64_t wdb_log_append(wdb_log *log, wdb_logrec *rec);

/* Call before a group of appends that must not be cut short. Returns an error
 * if the log has stopped, or if it had too much in memory and could not write
 * it out. */
int wdb_log_reserve(wdb_log *log);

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

uint64_t wdb_log_base(wdb_log *log); /* LSN of the first record in the file */
uint64_t wdb_log_end(wdb_log *log);  /* LSN the next record will get */

/* Drop every record. Only after a checkpoint at wdb_log_end, with everything
 * flushed and no other thread using the log. */
int wdb_log_reset(wdb_log *log);

void wdb_log_get_stats(wdb_log *log, wdb_log_stats *out);

#endif
