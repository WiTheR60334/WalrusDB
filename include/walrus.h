/* walrusdb: an embedded, ordered key-value store. This is the whole public API.
 *
 *   wdb *db;
 *   if (wdb_open("./demo.db", NULL, &db) != WDB_OK) ...
 *   wdb_put(db, NULL, "user:42", 7, "Asha", 4);
 *   wdb_close(db);
 *
 * NOT CRASH-SAFE YET. Changes are kept in memory and reach the disk at
 * wdb_sync and wdb_close. If the process dies in between, recent changes are
 * lost and the database may be damaged. The write-ahead log (stages 5 and 6)
 * removes this limit.
 *
 * Keys are 1 to 64 bytes and values 0 to 1024 bytes. Both may hold any bytes.
 * Keys are ordered byte by byte, as memcmp does.
 *
 * A wdb handle may be shared by any number of threads. An iterator belongs to
 * one thread at a time.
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
#define WDB_IO          -4 /* a system call failed; errno may say why */
#define WDB_CORRUPT     -5 /* damaged data, or not a walrusdb database */
#define WDB_BUSY        -6 /* the database is open elsewhere */
#define WDB_CACHE_FULL  -7 /* too many threads for the cache size */
#define WDB_FULL        -8 /* the file has reached its size limit (16 TB) */
#define WDB_NOMEM       -9

const char *wdb_strerror(int rc);

typedef struct wdb wdb;
typedef struct wdb_txn wdb_txn;
typedef struct wdb_iter wdb_iter;

/* Fields left at 0 get their default. */
typedef struct {
    size_t cache_pages; /* page cache size in 4 KB pages; default 2048, minimum 64 */
} wdb_options;

/* Open the database in directory dir, creating both if needed (but not dir's
 * parents). opt may be NULL. Only one handle can have a database open. */
int wdb_open(const char *dir, const wdb_options *opt, wdb **out);

/* Save everything and close. Close all iterators first. The handle is gone
 * even if this fails, and a failure means recent changes were not saved. */
int wdb_close(wdb *db);

/* Make every change so far durable. Writers wait while it runs. */
int wdb_sync(wdb *db);

/* ---- Reading and writing ----
 *
 * t is the transaction to work in. Transactions arrive in stage 5: until then
 * it must be NULL, which means the call stands on its own. */

/* Copy the value of key into val, up to cap bytes, and set *vlen to its full
 * length. If *vlen > cap the copy was cut short. val may be NULL if cap is 0,
 * and vlen may be NULL. */
int wdb_get(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
            size_t *vlen);

/* Add key, or replace its value. */
int wdb_put(wdb *db, wdb_txn *t, const void *key, size_t klen, const void *val, size_t vlen);

/* Remove key. Returns WDB_NOTFOUND if it is not there. */
int wdb_delete(wdb *db, wdb_txn *t, const void *key, size_t klen);

/* Scan keys in order, from lo up to but not including hi. NULL means no limit
 * on that side. The database may change during a scan: a key that is there
 * throughout is returned exactly once, and one that comes or goes meanwhile
 * may or may not be. */
int wdb_scan(wdb *db, wdb_txn *t, const void *lo, size_t lolen, const void *hi, size_t hilen,
             wdb_iter **out);

/* The next entry, or WDB_NOTFOUND after the last. key and val stay valid until
 * the next call on this iterator. */
int  wdb_iter_next(wdb_iter *it, const void **key, size_t *klen, const void **val, size_t *vlen);
void wdb_iter_close(wdb_iter *it);

/* ---- Looking inside ---- */

typedef struct {
    uint64_t cache_hits, cache_misses, cache_evictions;
    size_t   cache_pages; /* capacity */
    size_t   cache_dirty; /* pages changed since they were last written */
    uint32_t file_pages;  /* 4 KB pages in the data file */
    uint32_t free_pages;  /* of those, how many are free for reuse */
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
