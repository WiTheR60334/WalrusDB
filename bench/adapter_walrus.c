/* walrusdb adapter, using only the public API.
 *
 * NOT DURABLE YET: until the write-ahead log (stage 5), a put returns once the
 * change is in memory. Only put_batch syncs. So write results here must not be
 * compared with the other engines, which reach the disk on every write.
 *
 * There are no transactions yet either, so a transfer is two separate puts
 * under application locks. */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"

#include <stdio.h>
#include <stdlib.h>
#include <walrus.h>

#include "keylocks.h"

typedef struct {
    wdb *db;
    keylocks locks;
} wal_db;

static int check(const char *what, int rc) {
    if (rc == WDB_OK) return BENCH_OK;
    if (rc == WDB_NOTFOUND) return BENCH_NOTFOUND;
    fprintf(stderr, "walrusdb %s: %s\n", what, wdb_strerror(rc));
    return BENCH_ERR;
}

static int wal_open(const char *dir, const bench_config *cfg, void **out) {
    wal_db *d = calloc(1, sizeof(*d));
    if (!d) return BENCH_ERR;
    char path[4096];
    snprintf(path, sizeof(path), "%s/bench.walrus", dir);
    wdb_options opt = { .cache_pages = cfg->cache_mb * 256 };
    if (check("open", wdb_open(path, &opt, &d->db))) {
        free(d);
        return BENCH_ERR;
    }
    keylocks_init(&d->locks);
    *out = d;
    return BENCH_OK;
}

static void wal_close(void *db) {
    wal_db *d = db;
    (void)check("close", wdb_close(d->db));
    keylocks_destroy(&d->locks);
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
    for (size_t i = 0; i < n; i++)
        if (wal_put(conn, keys[i], klens[i], vals[i], vlens[i])) return BENCH_ERR;
    return check("sync", wdb_sync(((wal_db *)conn)->db));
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

static int wal_transfer(void *conn, const void *a, const void *b, size_t klen, int64_t amount,
                        int *applied) {
    wal_db *d = conn;
    int64_t ba = 0, bb = 0;
    int rc = BENCH_ERR;
    *applied = 0;
    keylocks_lock2(&d->locks, a, b, klen);
    if (wal_get(d, a, klen, &ba, sizeof(ba), NULL) == BENCH_OK &&
        wal_get(d, b, klen, &bb, sizeof(bb), NULL) == BENCH_OK) {
        rc = BENCH_OK;
        if (ba >= amount) {
            ba -= amount;
            bb += amount;
            if (wal_put(d, a, klen, &ba, sizeof(ba)) || wal_put(d, b, klen, &bb, sizeof(bb)))
                rc = BENCH_ERR;
            else
                *applied = 1;
        }
    }
    keylocks_unlock2(&d->locks, a, b, klen);
    return rc;
}

const bench_engine bench_engine_walrus = {
    .name = "walrusdb",
    .setup = "NOT DURABLE YET: puts stay in memory until stage 5; only bulk-load batches sync",
    .durable = 0,
    .open = wal_open,
    .close = wal_close,
    .thread_open = wal_thread_open,
    .thread_close = wal_thread_close,
    .get = wal_get,
    .put = wal_put,
    .put_batch = wal_put_batch,
    .scan = wal_scan,
    .transfer = wal_transfer,
};
