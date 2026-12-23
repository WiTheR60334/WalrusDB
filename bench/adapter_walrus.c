/* walrusdb adapter, using only the public API.
 *
 * Every put is a transaction of its own and is on disk when it returns, and a
 * transfer is one transaction with key locks: no application locks needed. */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <walrus.h>

typedef struct {
    wdb *db;
} wal_db;

static int check(const char *what, int rc) {
    if (rc == WDB_OK) return BENCH_OK;
    if (rc == WDB_NOTFOUND) return BENCH_NOTFOUND;
    fprintf(stderr, "walrusdb %s: %s\n", what, wdb_strerror(rc));
    return BENCH_ERR;
}

static int open_with(const char *dir, wdb_options opt, void **out) {
    wal_db *d = calloc(1, sizeof(*d));
    if (!d) return BENCH_ERR;
    char path[4096];
    snprintf(path, sizeof(path), "%s/bench.walrus", dir);
    if (check("open", wdb_open(path, &opt, &d->db))) {
        free(d);
        return BENCH_ERR;
    }
    *out = d;
    return BENCH_OK;
}

static int wal_open(const char *dir, const bench_config *cfg, void **out) {
    return open_with(dir, (wdb_options){ .cache_pages = cfg->cache_mb * 256 }, out);
}

static int nogroup_open(const char *dir, const bench_config *cfg, void **out) {
    return open_with(dir, (wdb_options){ .cache_pages = cfg->cache_mb * 256, .group_commit = -1 },
                     out);
}

static int lru_open(const char *dir, const bench_config *cfg, void **out) {
    return open_with(dir, (wdb_options){ .cache_pages = cfg->cache_mb * 256,
                                         .cache_policy = WDB_CACHE_LRU }, out);
}

/* So much log between two checkpoints that none is ever made. */
static int nockpt_open(const char *dir, const bench_config *cfg, void **out) {
    return open_with(dir, (wdb_options){ .cache_pages = cfg->cache_mb * 256,
                                         .checkpoint_mb = 1u << 20 }, out);
}

static void wal_close(void *db) {
    wal_db *d = db;
    (void)check("close", wdb_close(d->db));
    free(d);
}

static int wal_thread_open(void *db, void **conn) {
    *conn = db; /* the handle is thread-safe */
    return BENCH_OK;
}

static void wal_thread_close(void *conn) { (void)conn; }

static int wal_get(void *conn, const void *key, size_t klen, void *val, size_t cap, size_t *vlen) {
    return check("get", wdb_get(((wal_db *)conn)->db, NULL, key, klen, val, cap, vlen));
}

static int wal_put(void *conn, const void *key, size_t klen, const void *val, size_t vlen) {
    return check("put", wdb_put(((wal_db *)conn)->db, NULL, key, klen, val, vlen));
}

static int wal_put_batch(void *conn, size_t n, const void *const *keys, const size_t *klens,
                         const void *const *vals, const size_t *vlens) {
    wdb *db = ((wal_db *)conn)->db;
    wdb_txn *t;
    int rc = wdb_begin(db, &t);
    if (rc != WDB_OK) return check("begin", rc);
    for (size_t i = 0; i < n && rc == WDB_OK; i++)
        rc = wdb_put(db, t, keys[i], klens[i], vals[i], vlens[i]);
    if (rc != WDB_OK) {
        wdb_abort(t);
        return check("batch put", rc);
    }
    return check("commit", wdb_commit(t));
}

static int wal_scan(void *conn, const void *lo, size_t lolen, int limit, int *found) {
    wdb_iter *it;
    if (check("scan", wdb_scan(((wal_db *)conn)->db, NULL, lo, lolen, NULL, 0, &it)))
        return BENCH_ERR;
    const void *key, *val;
    size_t klen, vlen;
    int n = 0, rc = WDB_OK;
    while (n < limit && (rc = wdb_iter_next(it, &key, &klen, &val, &vlen)) == WDB_OK) n++;
    wdb_iter_close(it);
    *found = n;
    return rc == WDB_NOTFOUND ? BENCH_OK : check("scan", rc);
}

/* One attempt. *applied is 1 if the money moved. */
static int try_transfer(wdb *db, const void *a, const void *b, size_t klen, int64_t amount,
                        int *applied) {
    wdb_txn *t;
    int rc = wdb_begin(db, &t);
    if (rc != WDB_OK) return rc;
    int64_t bal[2] = { 0, 0 };
    const void *keys[2] = { a, b };
    int first = memcmp(a, b, klen) > 0; /* lock the smaller key first */
    for (int i = 0; i < 2 && rc == WDB_OK; i++) {
        int k = i ^ first;
        rc = wdb_get_for_update(db, t, keys[k], klen, &bal[k], sizeof(bal[k]), NULL);
    }
    if (rc != WDB_OK || bal[0] < amount) {
        wdb_abort(t);
        return rc;
    }
    bal[0] -= amount;
    bal[1] += amount;
    for (int i = 0; i < 2 && rc == WDB_OK; i++) {
        int k = i ^ first;
        rc = wdb_put(db, t, keys[k], klen, &bal[k], sizeof(bal[k]));
    }
    if (rc != WDB_OK) {
        wdb_abort(t);
        return rc;
    }
    rc = wdb_commit(t);
    *applied = rc == WDB_OK;
    return rc;
}

static int wal_transfer(void *conn, const void *a, const void *b, size_t klen, int64_t amount,
                        int *applied) {
    int rc;
    *applied = 0;
    do rc = try_transfer(((wal_db *)conn)->db, a, b, klen, amount, applied);
    while (rc == WDB_LOCK_TIMEOUT);
    return check("transfer", rc);
}

static uint64_t wal_recovered(void *db) {
    wdb_stats s;
    (void)wdb_get_stats(((wal_db *)db)->db, &s);
    return s.recovered_bytes;
}

#define SETUP "fdatasync of the write-ahead log on every commit, transactions with key locks"
#define ENGINE(name_, setup_, open_)                                                             \
    {                                                                                            \
        .name = name_, .setup = setup_, .durable = 1, .open = open_, .close = wal_close,         \
        .thread_open = wal_thread_open, .thread_close = wal_thread_close, .get = wal_get,        \
        .put = wal_put, .put_batch = wal_put_batch, .scan = wal_scan, .transfer = wal_transfer,  \
        .recovered = wal_recovered,                                                              \
    }

const bench_engine bench_engine_walrus = ENGINE("walrusdb", SETUP, wal_open);
const bench_engine bench_engine_walrus_nogroup =
    ENGINE("walrusdb-nogroup", SETUP ", group commit off", nogroup_open);
const bench_engine bench_engine_walrus_lru =
    ENGINE("walrusdb-lru", SETUP ", LRU instead of CLOCK", lru_open);
const bench_engine bench_engine_walrus_nockpt =
    ENGINE("walrusdb-nockpt", SETUP ", no checkpoints", nockpt_open);
