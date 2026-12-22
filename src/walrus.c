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

#define DEFAULT_CACHE_PAGES 2048
#define MIN_CACHE_PAGES 64

_Static_assert(WDB_KEY_MAX == WDB_MAX_KEY && WDB_VALUE_MAX == WDB_MAX_VAL,
               "walrus.h must state the engine's limits");

struct wdb {
    wdb_disk *disk;
    wdb_bufpool *pool;
    wdb_btree *tree;
};

/* An iterator is a B+tree cursor; the public name hides the type. */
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
    case WDB_BP_NOMEM: return WDB_NOMEM;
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

int wdb_open(const char *dir, const wdb_options *opt, wdb **out) {
    *out = NULL;
    if (!dir || !*dir) return WDB_INVALID;
    size_t pages = opt && opt->cache_pages ? opt->cache_pages : DEFAULT_CACHE_PAGES;
    if (pages < MIN_CACHE_PAGES) pages = MIN_CACHE_PAGES;

    int rc = make_dir(dir);
    if (rc != WDB_OK) return rc;
    wdb *db = calloc(1, sizeof(*db));
    size_t path_size = strlen(dir) + sizeof("/walrus.db");
    char *path = malloc(path_size);
    if (!db || !path) {
        free(db);
        free(path);
        return WDB_NOMEM;
    }
    snprintf(path, path_size, "%s/walrus.db", dir);

    rc = wdb_disk_open(path, WDB_DISK_CREATE, &db->disk);
    free(path);
    if (rc == WDB_DISK_OK) rc = wdb_bp_create(db->disk, pages, &db->pool);
    if (rc == WDB_BP_OK) rc = wdb_bt_open(db->pool, &db->tree);
    if (rc != WDB_BT_OK) {
        int saved = errno;
        (void)wdb_bp_destroy(db->pool);
        (void)wdb_disk_close(db->disk);
        free(db);
        errno = saved;
        return public_rc(rc);
    }
    *out = db;
    return WDB_OK;
}

int wdb_close(wdb *db) {
    if (!db) return WDB_OK;
    wdb_bt_close(db->tree);
    int rc = wdb_bp_destroy(db->pool);
    int disk_rc = wdb_disk_close(db->disk);
    free(db);
    return public_rc(rc != WDB_BP_OK ? rc : disk_rc);
}

int wdb_sync(wdb *db) { return public_rc(wdb_bt_sync(db->tree)); }

/* ---------- reading and writing ---------- */

int wdb_get(wdb *db, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
            size_t *vlen) {
    if (t || (!val && cap)) return WDB_INVALID;
    return public_rc(wdb_bt_get(db->tree, key, klen, val, cap, vlen));
}

int wdb_put(wdb *db, wdb_txn *t, const void *key, size_t klen, const void *val, size_t vlen) {
    if (t) return WDB_INVALID;
    return public_rc(wdb_bt_put(db->tree, key, klen, val, vlen));
}

int wdb_delete(wdb *db, wdb_txn *t, const void *key, size_t klen) {
    if (t) return WDB_INVALID;
    return public_rc(wdb_bt_delete(db->tree, key, klen));
}

int wdb_scan(wdb *db, wdb_txn *t, const void *lo, size_t lolen, const void *hi, size_t hilen,
             wdb_iter **out) {
    *out = NULL;
    if (t) return WDB_INVALID;
    wdb_cursor *c;
    int rc = wdb_bt_scan(db->tree, lo, lolen, hi, hilen, &c);
    if (rc == WDB_BT_OK) *out = (wdb_iter *)c;
    return public_rc(rc);
}

int wdb_iter_next(wdb_iter *it, const void **key, size_t *klen, const void **val, size_t *vlen) {
    return public_rc(wdb_cursor_next((wdb_cursor *)it, key, klen, val, vlen));
}

void wdb_iter_close(wdb_iter *it) { wdb_cursor_close((wdb_cursor *)it); }

/* ---------- looking inside ---------- */

int wdb_get_stats(wdb *db, wdb_stats *out) {
    wdb_bp_stats pool;
    wdb_disk_stats disk;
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
