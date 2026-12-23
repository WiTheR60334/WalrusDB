/* SQLite adapter: WAL journal mode, synchronous=FULL, one WITHOUT ROWID table
 * of (key BLOB PRIMARY KEY, value BLOB). One connection per thread. */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char path[4096];
    size_t cache_mb;
    sqlite3 *setup_conn; /* keeps the database open for the whole run */
} sq_db;

typedef struct {
    sqlite3 *conn;
    sqlite3_stmt *get, *put, *scan, *begin, *commit, *rollback;
} sq_conn;

static int exec(sqlite3 *c, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(c, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "sqlite: %s: %s\n", sql, err ? err : "?");
        sqlite3_free(err);
        return BENCH_ERR;
    }
    return BENCH_OK;
}

static int sq_connect(sq_db *d, sqlite3 **out) {
    sqlite3 *c = NULL;
    if (sqlite3_open_v2(d->path, &c, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                         SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK) {
        fprintf(stderr, "sqlite open %s: %s\n", d->path, c ? sqlite3_errmsg(c) : "?");
        sqlite3_close(c);
        return BENCH_ERR;
    }
    /* Writers wait by sleeping up to 100 ms between tries, not in a queue. On a slow
     * disk the others can keep one of them out for more than 30 seconds. That is
     * slow, not an error, so the limit is far above the length of any run. */
    sqlite3_busy_timeout(c, 3600 * 1000);
    char pragma[64];
    snprintf(pragma, sizeof(pragma), "PRAGMA cache_size=-%zu", d->cache_mb * 1024);
    if (exec(c, "PRAGMA journal_mode=WAL") || exec(c, "PRAGMA synchronous=FULL") ||
        exec(c, pragma)) {
        sqlite3_close(c);
        return BENCH_ERR;
    }
    *out = c;
    return BENCH_OK;
}

static int sq_open(const char *dir, const bench_config *cfg, void **db) {
    sq_db *d = calloc(1, sizeof(*d));
    if (!d) return BENCH_ERR;
    snprintf(d->path, sizeof(d->path), "%s/bench.sqlite", dir);
    d->cache_mb = cfg->cache_mb;
    if (sq_connect(d, &d->setup_conn) ||
        exec(d->setup_conn,
             "CREATE TABLE IF NOT EXISTS kv (key BLOB PRIMARY KEY, value BLOB) WITHOUT ROWID")) {
        sqlite3_close(d->setup_conn);
        free(d);
        return BENCH_ERR;
    }
    *db = d;
    return BENCH_OK;
}

static void sq_close(void *db) {
    sq_db *d = db;
    sqlite3_close(d->setup_conn);
    free(d);
}

static void sq_finalize_all(sq_conn *c) {
    sqlite3_finalize(c->get);
    sqlite3_finalize(c->put);
    sqlite3_finalize(c->scan);
    sqlite3_finalize(c->begin);
    sqlite3_finalize(c->commit);
    sqlite3_finalize(c->rollback);
}

static int sq_thread_open(void *db, void **conn) {
    sq_conn *c = calloc(1, sizeof(*c));
    if (!c) return BENCH_ERR;
    if (sq_connect(db, &c->conn)) {
        free(c);
        return BENCH_ERR;
    }
    if (sqlite3_prepare_v2(c->conn, "SELECT value FROM kv WHERE key = ?", -1, &c->get, NULL) ||
        sqlite3_prepare_v2(c->conn, "INSERT OR REPLACE INTO kv (key, value) VALUES (?, ?)", -1,
                           &c->put, NULL) ||
        sqlite3_prepare_v2(c->conn, "SELECT key, value FROM kv WHERE key >= ? ORDER BY key LIMIT ?",
                           -1, &c->scan, NULL) ||
        sqlite3_prepare_v2(c->conn, "BEGIN IMMEDIATE", -1, &c->begin, NULL) ||
        sqlite3_prepare_v2(c->conn, "COMMIT", -1, &c->commit, NULL) ||
        sqlite3_prepare_v2(c->conn, "ROLLBACK", -1, &c->rollback, NULL)) {
        fprintf(stderr, "sqlite prepare: %s\n", sqlite3_errmsg(c->conn));
        sq_finalize_all(c);
        sqlite3_close(c->conn);
        free(c);
        return BENCH_ERR;
    }
    *conn = c;
    return BENCH_OK;
}

static void sq_thread_close(void *conn) {
    sq_conn *c = conn;
    sq_finalize_all(c);
    sqlite3_close(c->conn);
    free(c);
}

static int step_done(sqlite3_stmt *s) {
    int rc = sqlite3_step(s);
    if (rc != SQLITE_DONE)
        fprintf(stderr, "sqlite: %s: %s\n", sqlite3_sql(s), sqlite3_errmsg(sqlite3_db_handle(s)));
    sqlite3_reset(s);
    return rc == SQLITE_DONE ? BENCH_OK : BENCH_ERR;
}

static int sq_get_raw(sq_conn *c, const void *key, size_t klen, void *val, size_t cap,
                      size_t *vlen) {
    sqlite3_bind_blob(c->get, 1, key, (int)klen, SQLITE_STATIC);
    int rc = sqlite3_step(c->get), out;
    if (rc == SQLITE_ROW) {
        size_t n = (size_t)sqlite3_column_bytes(c->get, 0);
        const void *v = sqlite3_column_blob(c->get, 0);
        if (val && v) memcpy(val, v, n < cap ? n : cap);
        if (vlen) *vlen = n;
        out = BENCH_OK;
    } else {
        out = rc == SQLITE_DONE ? BENCH_NOTFOUND : BENCH_ERR;
    }
    sqlite3_reset(c->get);
    sqlite3_clear_bindings(c->get);
    return out;
}

static int sq_get(void *conn, const void *key, size_t klen, void *val, size_t cap, size_t *vlen) {
    return sq_get_raw(conn, key, klen, val, cap, vlen);
}

static int sq_put_raw(sq_conn *c, const void *key, size_t klen, const void *val, size_t vlen) {
    sqlite3_bind_blob(c->put, 1, key, (int)klen, SQLITE_STATIC);
    sqlite3_bind_blob(c->put, 2, val, (int)vlen, SQLITE_STATIC);
    int rc = step_done(c->put);
    sqlite3_clear_bindings(c->put);
    return rc;
}

static int sq_put(void *conn, const void *key, size_t klen, const void *val, size_t vlen) {
    return sq_put_raw(conn, key, klen, val, vlen);
}

static int sq_put_batch(void *conn, size_t n, const void *const *keys, const size_t *klens,
                        const void *const *vals, const size_t *vlens) {
    sq_conn *c = conn;
    if (step_done(c->begin)) return BENCH_ERR;
    for (size_t i = 0; i < n; i++) {
        if (sq_put_raw(c, keys[i], klens[i], vals[i], vlens[i])) {
            step_done(c->rollback);
            return BENCH_ERR;
        }
    }
    return step_done(c->commit);
}

static int sq_scan(void *conn, const void *lo, size_t lolen, int limit, int *found) {
    sq_conn *c = conn;
    sqlite3_bind_blob(c->scan, 1, lo, (int)lolen, SQLITE_STATIC);
    sqlite3_bind_int(c->scan, 2, limit);
    int n = 0, rc;
    size_t touched = 0;
    while ((rc = sqlite3_step(c->scan)) == SQLITE_ROW) {
        touched += (size_t)sqlite3_column_bytes(c->scan, 0);
        touched += (size_t)sqlite3_column_bytes(c->scan, 1);
        n++;
    }
    sqlite3_reset(c->scan);
    sqlite3_clear_bindings(c->scan);
    (void)touched;
    *found = n;
    return rc == SQLITE_DONE ? BENCH_OK : BENCH_ERR;
}

static int sq_transfer(void *conn, const void *a, const void *b, size_t klen, int64_t amount,
                       int *applied) {
    sq_conn *c = conn;
    int64_t ba = 0, bb = 0;
    *applied = 0;
    if (step_done(c->begin)) return BENCH_ERR;
    if (sq_get_raw(c, a, klen, &ba, sizeof(ba), NULL) != BENCH_OK ||
        sq_get_raw(c, b, klen, &bb, sizeof(bb), NULL) != BENCH_OK)
        goto fail;
    if (ba < amount) return step_done(c->commit); /* nothing to write */
    ba -= amount;
    bb += amount;
    if (sq_put_raw(c, a, klen, &ba, sizeof(ba)) || sq_put_raw(c, b, klen, &bb, sizeof(bb)))
        goto fail;
    if (step_done(c->commit)) goto fail;
    *applied = 1;
    return BENCH_OK;
fail:
    step_done(c->rollback);
    return BENCH_ERR;
}

const bench_engine bench_engine_sqlite = {
    .name = "sqlite",
    .setup = "WAL journal, synchronous=FULL, WITHOUT ROWID (key BLOB PRIMARY KEY, value BLOB)",
    .durable = 1,
    .open = sq_open,
    .close = sq_close,
    .thread_open = sq_thread_open,
    .thread_close = sq_thread_close,
    .get = sq_get,
    .put = sq_put,
    .put_batch = sq_put_batch,
    .scan = sq_scan,
    .transfer = sq_transfer,
};
