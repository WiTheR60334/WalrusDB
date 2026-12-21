/* LevelDB adapter: WriteOptions.sync = true, multi-key writes as a WriteBatch.
 *
 * LevelDB batches are atomic but not isolated: two transfers that read the
 * same balance can both write. A real application adds its own locking, so
 * this adapter takes striped mutexes in a fixed order around each transfer.
 * That is application-level locking and is noted in the results. */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"

#include <leveldb/c.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOCK_STRIPES 1024

typedef struct {
    leveldb_t *db;
    leveldb_options_t *opts;
    leveldb_cache_t *cache;
    leveldb_writeoptions_t *wsync;
    leveldb_readoptions_t *ropts;
    pthread_mutex_t stripes[LOCK_STRIPES];
} ldb_db;

static int report(const char *what, char *err) {
    if (!err) return BENCH_OK;
    fprintf(stderr, "leveldb %s: %s\n", what, err);
    leveldb_free(err);
    return BENCH_ERR;
}

static int ldb_open(const char *dir, const bench_config *cfg, void **out) {
    ldb_db *d = calloc(1, sizeof(*d));
    if (!d) return BENCH_ERR;
    char path[4096];
    snprintf(path, sizeof(path), "%s/bench.leveldb", dir);
    d->opts = leveldb_options_create();
    d->cache = leveldb_cache_create_lru(cfg->cache_mb * 1024 * 1024);
    leveldb_options_set_cache(d->opts, d->cache);
    leveldb_options_set_create_if_missing(d->opts, 1);
    d->wsync = leveldb_writeoptions_create();
    leveldb_writeoptions_set_sync(d->wsync, 1);
    d->ropts = leveldb_readoptions_create();
    for (int i = 0; i < LOCK_STRIPES; i++) pthread_mutex_init(&d->stripes[i], NULL);
    char *err = NULL;
    d->db = leveldb_open(d->opts, path, &err);
    if (report("open", err)) {
        leveldb_readoptions_destroy(d->ropts);
        leveldb_writeoptions_destroy(d->wsync);
        leveldb_options_destroy(d->opts);
        leveldb_cache_destroy(d->cache);
        free(d);
        return BENCH_ERR;
    }
    *out = d;
    return BENCH_OK;
}

static void ldb_close(void *db) {
    ldb_db *d = db;
    leveldb_close(d->db);
    leveldb_readoptions_destroy(d->ropts);
    leveldb_writeoptions_destroy(d->wsync);
    leveldb_options_destroy(d->opts);
    leveldb_cache_destroy(d->cache);
    for (int i = 0; i < LOCK_STRIPES; i++) pthread_mutex_destroy(&d->stripes[i]);
    free(d);
}

static int ldb_thread_open(void *db, void **conn) {
    *conn = db; /* leveldb_t is thread-safe */
    return BENCH_OK;
}

static void ldb_thread_close(void *conn) { (void)conn; }

static int ldb_get(void *conn, const void *key, size_t klen, void *val, size_t cap, size_t *vlen) {
    ldb_db *d = conn;
    char *err = NULL;
    size_t n = 0;
    char *v = leveldb_get(d->db, d->ropts, key, klen, &n, &err);
    if (report("get", err)) return BENCH_ERR;
    if (!v) return BENCH_NOTFOUND;
    if (val) memcpy(val, v, n < cap ? n : cap);
    if (vlen) *vlen = n;
    leveldb_free(v);
    return BENCH_OK;
}

static int ldb_put(void *conn, const void *key, size_t klen, const void *val, size_t vlen) {
    ldb_db *d = conn;
    char *err = NULL;
    leveldb_put(d->db, d->wsync, key, klen, val, vlen, &err);
    return report("put", err);
}

static int ldb_put_batch(void *conn, size_t n, const void *const *keys, const size_t *klens,
                         const void *const *vals, const size_t *vlens) {
    ldb_db *d = conn;
    leveldb_writebatch_t *b = leveldb_writebatch_create();
    for (size_t i = 0; i < n; i++)
        leveldb_writebatch_put(b, keys[i], klens[i], vals[i], vlens[i]);
    char *err = NULL;
    leveldb_write(d->db, d->wsync, b, &err);
    leveldb_writebatch_destroy(b);
    return report("write batch", err);
}

static int ldb_scan(void *conn, const void *lo, size_t lolen, int limit, int *found) {
    ldb_db *d = conn;
    leveldb_iterator_t *it = leveldb_create_iterator(d->db, d->ropts);
    int n = 0;
    size_t touched = 0;
    for (leveldb_iter_seek(it, lo, lolen); n < limit && leveldb_iter_valid(it);
         leveldb_iter_next(it)) {
        size_t kl = 0, vl = 0;
        (void)leveldb_iter_key(it, &kl);
        (void)leveldb_iter_value(it, &vl);
        touched += kl + vl;
        n++;
    }
    char *err = NULL;
    leveldb_iter_get_error(it, &err);
    leveldb_iter_destroy(it);
    (void)touched;
    *found = n;
    return report("scan", err);
}

static unsigned stripe_of(const void *key, size_t klen) {
    uint32_t h = 2166136261u; /* FNV-1a */
    const unsigned char *p = key;
    for (size_t i = 0; i < klen; i++) h = (h ^ p[i]) * 16777619u;
    return h % LOCK_STRIPES;
}

static int ldb_transfer(void *conn, const void *a, const void *b, size_t klen, int64_t amount,
                        int *applied) {
    ldb_db *d = conn;
    unsigned sa = stripe_of(a, klen), sb = stripe_of(b, klen);
    unsigned first = sa < sb ? sa : sb, second = sa < sb ? sb : sa;
    pthread_mutex_lock(&d->stripes[first]);
    if (second != first) pthread_mutex_lock(&d->stripes[second]);

    int rc = BENCH_ERR;
    int64_t ba = 0, bb = 0;
    *applied = 0;
    if (ldb_get(d, a, klen, &ba, sizeof(ba), NULL) == BENCH_OK &&
        ldb_get(d, b, klen, &bb, sizeof(bb), NULL) == BENCH_OK) {
        if (ba < amount) {
            rc = BENCH_OK;
        } else {
            ba -= amount;
            bb += amount;
            const void *keys[2] = { a, b };
            const void *vals[2] = { &ba, &bb };
            size_t klens[2] = { klen, klen }, vlens[2] = { sizeof(ba), sizeof(bb) };
            rc = ldb_put_batch(d, 2, keys, klens, vals, vlens);
            if (rc == BENCH_OK) *applied = 1;
        }
    }

    if (second != first) pthread_mutex_unlock(&d->stripes[second]);
    pthread_mutex_unlock(&d->stripes[first]);
    return rc;
}

const bench_engine bench_engine_leveldb = {
    .name = "leveldb",
    .setup = "WriteOptions.sync=true, WriteBatch for multi-key writes, striped app locks for transfers",
    .open = ldb_open,
    .close = ldb_close,
    .thread_open = ldb_thread_open,
    .thread_close = ldb_thread_close,
    .get = ldb_get,
    .put = ldb_put,
    .put_batch = ldb_put_batch,
    .scan = ldb_scan,
    .transfer = ldb_transfer,
};
