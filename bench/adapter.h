/* Engine adapters for walrus-bench.
 *
 * Every engine is driven through this table so the workloads are identical.
 * Each adapter is configured for the same promise: when put, put_batch or
 * transfer returns 0, the change is durable on disk. The exception is an
 * adapter with durable = 0, whose results are labelled as such.
 */
#ifndef WALRUS_BENCH_ADAPTER_H
#define WALRUS_BENCH_ADAPTER_H

#include <stddef.h>
#include <stdint.h>

#define BENCH_OK        0
#define BENCH_NOTFOUND  1
#define BENCH_ERR      -1

typedef struct {
    size_t cache_mb; /* page/block cache size given to the engine */
} bench_config;

typedef struct bench_engine {
    const char *name;
    const char *setup; /* one line describing the durability settings */
    int durable;       /* 1 = keeps the promise above */

    /* Open the database in dir, which exists, or create one if it is empty. */
    int (*open)(const char *dir, const bench_config *cfg, void **db);
    void (*close)(void *db);

    /* Per-thread handle. SQLite needs one connection per thread; LevelDB
     * shares one handle. Called on the thread that will use the handle. */
    int (*thread_open)(void *db, void **conn);
    void (*thread_close)(void *conn);

    int (*get)(void *conn, const void *key, size_t klen, void *val, size_t cap, size_t *vlen);
    int (*put)(void *conn, const void *key, size_t klen, const void *val, size_t vlen);

    /* n puts as one atomic, durable commit (used for preload and bulk load). */
    int (*put_batch)(void *conn, size_t n, const void *const *keys, const size_t *klens,
                     const void *const *vals, const size_t *vlens);

    /* Read up to limit keys in order starting at lo. *found gets the count. */
    int (*scan)(void *conn, const void *lo, size_t lolen, int limit, int *found);

    /* Atomically move amount from the int64 balance at key a to key b, if a has
     * enough. *applied is 1 if moved, 0 if a had too little. a != b. */
    int (*transfer)(void *conn, const void *a, const void *b, size_t klen, int64_t amount,
                    int *applied);

    /* Bytes of log that open had to read to recover. NULL if the engine does not
     * tell. */
    uint64_t (*recovered)(void *db);
} bench_engine;

extern const bench_engine bench_engine_sqlite;
extern const bench_engine bench_engine_leveldb;
extern const bench_engine bench_engine_walrus;
/* walrusdb with one thing changed, to see what it is worth */
extern const bench_engine bench_engine_walrus_nogroup;
extern const bench_engine bench_engine_walrus_lru;
extern const bench_engine bench_engine_walrus_nockpt;

#endif
