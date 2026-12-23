/* The public API: opens the layers in order and translates their errors. */
#include "../include/walrus.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "btree/btree.h"
#include "buffer/bufpool.h"
#include "common/io.h"
#include "storage/disk.h"
#include "txn/txn.h"
#include "wal/log.h"

#define DEFAULT_CACHE_PAGES 2048
#define MIN_CACHE_PAGES 64
#define DEFAULT_LOCK_TIMEOUT_MS 1000

/* Internal code, next to those of the layers below. */
#define NEEDS_RECOVERY -60

_Static_assert(WDB_KEY_MAX == WDB_MAX_KEY && WDB_VALUE_MAX == WDB_MAX_VAL,
               "walrus.h must state the engine's limits");

struct wdb {
    wdb_disk *disk;
    wdb_bufpool *pool;
    wdb_btree *tree;
    wdb_log *log;
    wdb_txnmgr *txns;
};

/* An iterator is a transaction cursor; the public name hides the type. */
struct wdb_iter;

static int public_rc(int rc) {
    switch (rc) {
    case WDB_BT_OK: return WDB_OK;
    case WDB_BT_NOTFOUND: return WDB_NOTFOUND;
    case WDB_BT_TOO_LARGE: return WDB_TOO_LARGE;
    case WDB_DISK_INVAL:
    case WDB_DISK_RANGE: return WDB_INVALID;
    case WDB_DISK_CORRUPT: return WDB_CORRUPT;
    case WDB_DISK_BUSY: return WDB_BUSY;
    case WDB_DISK_FULL: return WDB_FULL;
    case WDB_BP_FULL: return WDB_CACHE_FULL;
    case WDB_LOG_CORRUPT: return WDB_CORRUPT;
    case WDB_BP_NOMEM:
    case WDB_LOG_NOMEM:
    case WDB_LOCK_NOMEM: return WDB_NOMEM;
    case WDB_LOCK_TIMED_OUT: return WDB_LOCK_TIMEOUT;
    case NEEDS_RECOVERY: return WDB_NEEDS_RECOVERY;
    default: return WDB_IO;
    }
}

const char *wdb_strerror(int rc) {
    switch (rc) {
    case WDB_OK: return "ok";
    case WDB_NOTFOUND: return "not found";
    case WDB_TOO_LARGE: return "key or value too large (limits: 64 and 1024 bytes)";
    case WDB_INVALID: return "invalid argument";
    case WDB_IO: return "I/O error";
    case WDB_CORRUPT: return "damaged data, or not a walrusdb database";
    case WDB_BUSY: return "the database is already open";
    case WDB_CACHE_FULL: return "every cache page is in use; open with a larger cache";
    case WDB_FULL: return "the database file is full";
    case WDB_NOMEM: return "out of memory";
    case WDB_LOCK_TIMEOUT: return "timed out waiting for another transaction";
    case WDB_NEEDS_RECOVERY:
        return "the database was not closed properly and needs crash recovery, which this version "
               "does not have yet";
    default: return "unknown error";
    }
}

/* ---------- open / close ---------- */

/* Create dir if it is missing, and make its entry in its parent durable. */
static int make_dir(const char *dir) {
    if (mkdir(dir, 0700) != 0) return errno == EEXIST ? WDB_OK : WDB_IO;
    size_t n = strlen(dir);
    char *parent = malloc(n + sizeof("/.."));
    if (!parent) return WDB_NOMEM;
    memcpy(parent, dir, n);
    memcpy(parent + n, "/..", sizeof("/.."));
    int rc = wdb_fsync_dir(parent) == 0 ? WDB_OK : WDB_IO;
    free(parent);
    return rc;
}

/* The WAL rule, as the buffer pool calls it. */
static int log_before_page(void *log, uint64_t page_lsn) { return wdb_log_flush(log, page_lsn); }

/* Close whatever is open, bottom layer last, leaving the files as they are. */
static void drop(wdb *db) {
    wdb_txnmgr_destroy(db->txns);
    wdb_bt_close(db->tree);
    wdb_bp_abandon(db->pool);
    wdb_log_close(db->log);
    wdb_disk_abandon(db->disk);
    free(db);
}

static int open_layers(wdb *db, const char *dir, size_t pages, unsigned timeout_ms) {
    size_t path_size = strlen(dir) + sizeof("/walrus.wal");
    char *path = malloc(path_size);
    if (!path) return WDB_BP_NOMEM;
    int pending = 0;
    snprintf(path, path_size, "%s/walrus.db", dir);
    int rc = wdb_disk_open(path, WDB_DISK_CREATE, &db->disk);
    if (rc == WDB_DISK_OK) {
        snprintf(path, path_size, "%s/walrus.wal", dir);
        rc = wdb_log_open(path, wdb_disk_checkpoint_lsn(db->disk), &db->log, &pending);
    }
    free(path);
    if (rc != WDB_LOG_OK) return rc;
    if (pending) return NEEDS_RECOVERY;

    rc = wdb_bp_create(db->disk, pages, &db->pool);
    if (rc != WDB_BP_OK) return rc;
    wdb_bp_set_wal_hook(db->pool, log_before_page, db->log);
    int is_new = wdb_disk_root(db->disk) == WDB_PGNO_NONE;
    rc = wdb_bt_open(db->pool, &db->tree);
    /* Making the first, empty leaf is not logged, so it has to be in the file
     * before anything that is. */
    if (rc == WDB_BT_OK && is_new) rc = wdb_bt_flush(db->tree);
    if (rc != WDB_BT_OK) return rc;
    return wdb_txnmgr_create(db->tree, db->log, timeout_ms, &db->txns);
}

int wdb_open(const char *dir, const wdb_options *opt, wdb **out) {
    *out = NULL;
    if (!dir || !*dir) return WDB_INVALID;
    size_t pages = opt && opt->cache_pages ? opt->cache_pages : DEFAULT_CACHE_PAGES;
    if (pages < MIN_CACHE_PAGES) pages = MIN_CACHE_PAGES;
    unsigned timeout = opt && opt->lock_timeout_ms ? opt->lock_timeout_ms : DEFAULT_LOCK_TIMEOUT_MS;

    int rc = make_dir(dir);
    if (rc != WDB_OK) return rc;
    wdb *db = calloc(1, sizeof(*db));
    if (!db) return WDB_NOMEM;
    rc = open_layers(db, dir, pages, timeout);
    if (rc != WDB_BT_OK) {
        int saved = errno;
        drop(db);
        errno = saved;
        return public_rc(rc);
    }
    *out = db;
    return WDB_OK;
}

int wdb_close(wdb *db) {
    if (!db) return WDB_OK;
    wdb_txnmgr_abort_all(db->txns);
    int rc = wdb_txnmgr_checkpoint(db->txns);
    int saved = errno;
    drop(db);
    errno = saved;
    return public_rc(rc);
}

int wdb_sync(wdb *db) { return public_rc(wdb_txnmgr_checkpoint(db->txns)); }

/* ---------- transactions ---------- */

int wdb_begin(wdb *db, wdb_txn **out) { return public_rc(wdb_txn_begin(db->txns, out)); }

int wdb_commit(wdb_txn *t) { return t ? public_rc(wdb_txn_commit(t)) : WDB_INVALID; }

void wdb_abort(wdb_txn *t) {
    if (t) wdb_txn_abort(t);
}

/* Is t NULL or a transaction on this database? */
static int fits(const wdb *db, const wdb_txn *t) { return !t || wdb_txn_manager(t) == db->txns; }

/* ---------- reading and writing ---------- */

static int get(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
               size_t *vlen, int for_update) {
    if (!fits(db, t) || (!val && cap)) return WDB_INVALID;
    return public_rc(wdb_txn_get(db->txns, t, key, klen, val, cap, vlen, for_update));
}

int wdb_get(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
            size_t *vlen) {
    return get(db, t, key, klen, val, cap, vlen, 0);
}

int wdb_get_for_update(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
                       size_t *vlen) {
    return get(db, t, key, klen, val, cap, vlen, 1);
}

int wdb_put(wdb *db, wdb_txn *t, const void *key, size_t klen, const void *val, size_t vlen) {
    if (!fits(db, t)) return WDB_INVALID;
    return public_rc(wdb_txn_put(db->txns, t, key, klen, val, vlen));
}

int wdb_delete(wdb *db, wdb_txn *t, const void *key, size_t klen) {
    if (!fits(db, t)) return WDB_INVALID;
    return public_rc(wdb_txn_delete(db->txns, t, key, klen));
}

int wdb_scan(wdb *db, wdb_txn *t, const void *lo, size_t lolen, const void *hi, size_t hilen,
             wdb_iter **out) {
    *out = NULL;
    if (!fits(db, t)) return WDB_INVALID;
    wdb_txn_cursor *c;
    int rc = wdb_txn_scan(db->txns, t, lo, lolen, hi, hilen, &c);
    if (rc == WDB_BT_OK) *out = (wdb_iter *)c;
    return public_rc(rc);
}

int wdb_iter_next(wdb_iter *it, const void **key, size_t *klen, const void **val, size_t *vlen) {
    return public_rc(wdb_txn_cursor_next((wdb_txn_cursor *)it, key, klen, val, vlen));
}

void wdb_iter_close(wdb_iter *it) { wdb_txn_cursor_close((wdb_txn_cursor *)it); }

/* ---------- looking inside ---------- */

int wdb_get_stats(wdb *db, wdb_stats *out) {
    wdb_bp_stats pool;
    wdb_disk_stats disk;
    wdb_log_stats log;
    wdb_log_get_stats(db->log, &log);
    wdb_bp_get_stats(db->pool, &pool);
    wdb_disk_get_stats(db->disk, &disk);
    *out = (wdb_stats){
        .cache_hits = pool.hits,
        .cache_misses = pool.misses,
        .cache_evictions = pool.evictions,
        .cache_pages = pool.frames,
        .cache_dirty = pool.dirty,
        .file_pages = disk.page_count,
        .free_pages = disk.free_pages,
        .log_bytes = log.bytes,
        .log_syncs = log.syncs,
        .commits = wdb_txnmgr_commits(db->txns),
    };
    return WDB_OK;
}

int wdb_check(wdb *db, wdb_tree_info *out) {
    wdb_bt_report r;
    int rc = wdb_bt_check(db->tree, &r);
    double room = (double)r.leaves * (WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE);
    *out = (wdb_tree_info){
        .height = r.height,
        .root_page = r.root,
        .keys = r.keys,
        .internal_pages = r.internals,
        .leaf_pages = r.leaves,
        .leaf_fill = room > 0 ? (double)r.leaf_bytes_used / room : 0,
        .bad_page = r.bad_page,
        .problem = r.problem,
    };
    return public_rc(rc);
}

int wdb_dump_page(wdb *db, uint32_t page, FILE *out) {
    return public_rc(wdb_bt_dump_page(db->tree, page, out));
}
