/* walrusdb: an embedded, ordered key-value store. This is the whole public API.
 *
 *   wdb *db;
 *   if (wdb_open("./demo.db", NULL, &db) != WDB_OK) ...
 *   wdb_put(db, NULL, "user:42", 7, "Asha", 4);
 *   wdb_close(db);
 *
 * If the process dies at any moment, the next wdb_open brings the database back
 * to where every committed transaction is there in full, and nothing of any
 * other. That works from the write-ahead log and needs no action by the caller.
 *
 * Keys are 1 to 64 bytes and values 0 to 1024 bytes. Both may hold any bytes.
 * Keys are ordered byte by byte, as memcmp does.
 *
 * A wdb handle may be shared by any number of threads. A transaction or an
 * iterator belongs to one thread at a time.
 */
#ifndef WALRUS_H
#define WALRUS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WDB_KEY_MAX 64
#define WDB_VALUE_MAX 1024

/* Every function that can fail returns WDB_OK or one of these. */
#define WDB_OK           0
#define WDB_NOTFOUND    -1 /* no such key, or the end of a scan */
#define WDB_TOO_LARGE   -2 /* key or value over the size limit */
#define WDB_INVALID     -3 /* bad argument, such as an empty key */
#define WDB_IO          -4 /* a system call failed; errno may say why. If the log
                            * could not be written, every later call fails too:
                            * close and reopen the database */
#define WDB_CORRUPT     -5 /* damaged data, or not a walrusdb database */
#define WDB_BUSY        -6 /* the database is open elsewhere */
#define WDB_CACHE_FULL  -7 /* too many threads for the cache size */
#define WDB_FULL        -8 /* the file has reached its size limit (16 TB) */
#define WDB_NOMEM       -9
#define WDB_LOCK_TIMEOUT -10 /* another transaction is in the way: abort and retry */

const char *wdb_strerror(int rc);

typedef struct wdb wdb;
typedef struct wdb_txn wdb_txn;
typedef struct wdb_iter wdb_iter;

/* Fields left at 0 get their default. */
typedef struct {
    size_t cache_pages; /* page cache size in 4 KB pages; default 2048, minimum 64 */
    unsigned lock_timeout_ms; /* how long a call waits for other transactions; default 1000 */
    unsigned checkpoint_mb; /* bring the data file up to date after this much log; default 16.
                             * Less makes opening after a crash faster and the log smaller,
                             * more makes writing faster */
    int group_commit; /* 1 (default): threads that commit at the same time share one sync
                       * of the log. -1: every commit does its own */
    int cache_policy; /* which page makes room for another: WDB_CACHE_CLOCK (default) or _LRU */
} wdb_options;

#define WDB_CACHE_CLOCK 0 /* reads that find their pages in the cache do not wait for each other */
#define WDB_CACHE_LRU   1 /* the page used longest ago; there to compare with */

/* Open the database in directory dir, creating both if needed (but not dir's
 * parents), and recover it if it was not closed. opt may be NULL. Only one handle
 * can have a database open. */
int wdb_open(const char *dir, const wdb_options *opt, wdb **out);

/* Bring the data file up to date, empty the log and close. Close all iterators
 * and end all transactions first; a transaction that is still open is rolled
 * back and its handle becomes invalid. The handle is gone even if this fails. */
int wdb_close(wdb *db);

/* Bring the data file up to date now and drop the log that is no longer needed,
 * which is all of it unless a transaction with changes is open. Commits are
 * durable without this, and it also happens by itself: see checkpoint_mb. */
int wdb_sync(wdb *db);

/* ---- Transactions ----
 *
 * The changes of a transaction happen together or not at all, and nobody else
 * sees them before they are committed. It is as if transactions ran one after
 * another: what one has read cannot change until it ends.
 *
 * This works by locking the keys a transaction uses. A call that meets another
 * transaction's lock waits, and returns WDB_LOCK_TIMEOUT after lock_timeout_ms.
 * Then abort, and start the transaction again. A thread with an open transaction
 * can block itself like this too, by using the same keys outside of it.
 *
 * Changing a key also keeps other writers (not readers) away from its
 * neighbours: the keys stored on the same 4 KB page.
 *
 * To avoid timeouts from two transactions waiting for each other, use keys in
 * ascending order, and read with wdb_get_for_update in a transaction that also
 * writes. */

int wdb_begin(wdb *db, wdb_txn **out);

/* Returns WDB_OK only when every change is safely on disk. On an error it is
 * not known whether the changes will be there once the database is reopened.
 * The handle is gone either way. */
int wdb_commit(wdb_txn *t);

/* Undo every change t made. The handle is gone. */
void wdb_abort(wdb_txn *t);

/* ---- Reading and writing ----
 *
 * t is the transaction to work in. NULL means the call is a transaction of its
 * own: a put or delete is safely on disk when it returns.
 *
 * A call that fails has changed nothing, and t is still open. */

/* Copy the value of key into val, up to cap bytes, and set *vlen to its full
 * length. If *vlen > cap the copy was cut short. val may be NULL if cap is 0,
 * and vlen may be NULL. */
int wdb_get(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
            size_t *vlen);

/* Like wdb_get, but lock the key as if changing it already. Use it to read a
 * value that this transaction is going to change. */
int wdb_get_for_update(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
                       size_t *vlen);

/* Add key, or replace its value. */
int wdb_put(wdb *db, wdb_txn *t, const void *key, size_t klen, const void *val, size_t vlen);

/* Remove key. Returns WDB_NOTFOUND if it is not there. */
int wdb_delete(wdb *db, wdb_txn *t, const void *key, size_t klen);

/* Scan keys in order, from lo up to but not including hi. NULL means no limit
 * on that side.
 *
 * In a transaction, the part scanned so far cannot be changed by others until
 * the transaction ends. Close the iterator before that. With t = NULL the
 * database may change during a scan: a key that is there throughout is returned
 * exactly once, and one that comes or goes meanwhile may or may not be. */
int wdb_scan(wdb *db, wdb_txn *t, const void *lo, size_t lolen, const void *hi, size_t hilen,
             wdb_iter **out);

/* The next entry, or WDB_NOTFOUND after the last. key and val stay valid until
 * the next call on this iterator. After WDB_LOCK_TIMEOUT the call can be
 * repeated. */
int  wdb_iter_next(wdb_iter *it, const void **key, size_t *klen, const void **val, size_t *vlen);
void wdb_iter_close(wdb_iter *it);

/* ---- Looking inside ---- */

typedef struct {
    uint64_t cache_hits, cache_misses, cache_evictions;
    size_t   cache_pages; /* capacity */
    size_t   cache_dirty; /* pages changed since they were last written */
    uint32_t file_pages;  /* 4 KB pages in the data file */
    uint32_t free_pages;  /* of those, how many are free for reuse */
    uint64_t log_bytes;   /* size of the log kept */
    uint64_t log_syncs;   /* times the log was forced to disk since opening */
    uint64_t commits;     /* transactions with changes committed since opening */
    uint64_t checkpoints; /* times the data file was brought up to date since opening */

    /* What opening had to recover; all 0 if the database had been closed. */
    uint64_t recovered_bytes;   /* log read */
    uint64_t recovered_changes; /* page changes repeated */
    uint64_t rolled_back;       /* unfinished transactions undone */
    double   recovery_ms;
} wdb_stats;

int wdb_get_stats(wdb *db, wdb_stats *out); /* quick */

typedef struct {
    uint32_t height;
    uint32_t root_page;
    uint64_t keys, internal_pages, leaf_pages;
    double   leaf_fill;   /* average, from 0 to 1 */
    uint32_t bad_page;    /* if WDB_CORRUPT: where, */
    const char *problem;  /* and what is wrong */
} wdb_tree_info;

/* Read the whole tree, verify it, and describe it. Returns WDB_CORRUPT if
 * something is wrong. Writers wait while it runs. */
int wdb_check(wdb *db, wdb_tree_info *out);

/* Print the contents of one page in readable form. */
int wdb_dump_page(wdb *db, uint32_t page, FILE *out);

#ifdef __cplusplus
}
#endif

#endif
