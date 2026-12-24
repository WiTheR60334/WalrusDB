/* walrus-bench: runs the same durable workloads against several key-value
 * engines and reports throughput and latency.
 *
 *   walrus-bench [options]
 *     --engine sqlite|leveldb|walrusdb|all  (default all)
 *              Not part of all, each walrusdb with one thing changed:
 *              walrusdb-nogroup (no group commit), walrusdb-lru (LRU as its cache
 *              policy), walrusdb-nockpt (no checkpoints)
 *     --workload readheavy|balanced|scan|transfer|bulkload|recovery|all
 *                                                           (default all)
 *     --keys N         keys preloaded before a run          (default 100000)
 *     --ops N          timed operations per run, all threads (default 10000);
 *                      for recovery, the updates made before the crash
 *     --threads N      client threads                        (default 1)
 *     --value-size N   value bytes                           (default 100)
 *     --accounts N     acct: keys for the transfer workload  (default 1000)
 *     --cache-mb N     cache given to each engine            (default 16)
 *     --runs N         timed runs; the median is reported    (default 3)
 *     --dir PATH       scratch directory                     (default /tmp)
 *     --csv FILE       append one row per run plus a median row
 *     --seed N         random seed                           (default 42)
 *     --sync-delay-us N  make every sync this much slower, for every engine, to
 *                      act like a slower disk                (default 0)
 *     --experiment S   a name for the CSV file's column of that name
 *     --version        print the SQLite and LevelDB library versions
 *
 * Keys are 16 bytes ("user" + 12 digits) so they sort in numeric order.
 * Every write is durable when it returns, except for an engine marked "not
 * durable yet": see each adapter's setup line.
 */
#define _POSIX_C_SOURCE 200809L
#include "adapter.h"
#include "syncs.h"

#include <leveldb/c.h>
#include <sqlite3.h>

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define KEY_LEN 16
#define BATCH 10000
#define INITIAL_BALANCE 1000000

typedef enum { W_READHEAVY, W_BALANCED, W_SCAN, W_TRANSFER, W_BULKLOAD, W_RECOVERY, W_COUNT } workload;
static const char *workload_names[W_COUNT] = {
    "readheavy", "balanced", "scan", "transfer", "bulkload", "recovery"
};

static const bench_engine *engines[] = { &bench_engine_sqlite, &bench_engine_leveldb,
                                         &bench_engine_walrus, &bench_engine_walrus_nogroup,
                                         &bench_engine_walrus_lru, &bench_engine_walrus_nockpt };
#define ENGINE_COUNT (sizeof(engines) / sizeof(engines[0]))
#define ENGINES_IN_ALL 3

typedef struct {
    const char *engine;   /* NULL = all */
    int workload;         /* -1 = all */
    uint64_t keys, ops;
    int threads, runs;
    size_t value_size;
    uint64_t accounts;
    size_t cache_mb;
    const char *dir;
    const char *csv;
    uint64_t seed;
    uint64_t sync_delay_us;
    uint64_t seconds;     /* length of a timed run; 0 = until ops are done */
    int run;              /* do only this one of the runs; 0 = all, and their median */
    const char *experiment;
    const char *program;  /* how this program was started */
    const char *crash_in; /* set in the process that the recovery workload kills */
} options;

typedef struct {
    double ops_per_sec;
    double p50_us, p99_us;
    uint64_t ops, errors;
    double seconds;
    uint64_t commits, syncs; /* commits = 0: not counted */
    double sync_us;          /* how long a sync took on average */
    double log_mb;           /* recovery only; 0 = not known */
    const char *note;
} run_result;

/* ---------- helpers ---------- */

static uint64_t splitmix(uint64_t *s) {
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void make_key(char out[KEY_LEN + 1], const char *prefix, uint64_t n) {
    /* prefix is 4 chars, then 12 digits */
    snprintf(out, KEY_LEN + 1, "%.4s%012" PRIu64, prefix, (uint64_t)(n % 1000000000000ull));
}

static void fill_value(unsigned char *v, size_t n, uint64_t *rng) {
    for (size_t i = 0; i < n; i += 8) {
        uint64_t r = splitmix(rng);
        memcpy(v + i, &r, n - i < 8 ? n - i : 8);
    }
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static double percentile_us(uint64_t *sorted, uint64_t n, double p) {
    if (n == 0) return 0;
    uint64_t idx = (uint64_t)(p * (double)(n - 1) + 0.5);
    return (double)sorted[idx] / 1000.0;
}

static int rm_rf(const char *path) {
    char cmd[4400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    return system(cmd);
}

static int fresh_dir(const options *o, const char *engine, char *out, size_t cap) {
    snprintf(out, cap, "%s/walrus-bench-%s-%ld", o->dir, engine, (long)getpid());
    rm_rf(out);
    if (mkdir(out, 0700) != 0) {
        fprintf(stderr, "mkdir %s: %s\n", out, strerror(errno));
        return -1;
    }
    bench_settle(); /* so that nobody pays for what the one before left to write */
    return 0;
}

/* Load keys [0, n) with the given prefix in batches of BATCH. If lat is not
 * NULL it gets one latency sample per batch. */
static int load_keys(const bench_engine *e, void *conn, const char *prefix, uint64_t n,
                     size_t vsize, uint64_t *rng, int random_order, uint64_t *lat,
                     uint64_t *nlat) {
    char (*keys)[KEY_LEN + 1] = malloc(BATCH * sizeof(*keys));
    unsigned char *vals = malloc((size_t)BATCH * vsize);
    const void **kp = malloc(BATCH * sizeof(*kp));
    const void **vp = malloc(BATCH * sizeof(*vp));
    size_t *kl = malloc(BATCH * sizeof(*kl));
    size_t *vl = malloc(BATCH * sizeof(*vl));
    int rc = 0;
    if (!keys || !vals || !kp || !vp || !kl || !vl) { rc = -1; goto out; }
    for (uint64_t done = 0; done < n && rc == 0;) {
        size_t b = (n - done) < BATCH ? (size_t)(n - done) : BATCH;
        for (size_t i = 0; i < b; i++) {
            uint64_t id = random_order ? splitmix(rng) : done + i;
            make_key(keys[i], prefix, id);
            fill_value(vals + i * vsize, vsize, rng);
            kp[i] = keys[i];
            kl[i] = KEY_LEN;
            vp[i] = vals + i * vsize;
            vl[i] = vsize;
        }
        uint64_t t0 = now_ns();
        if (e->put_batch(conn, b, kp, kl, vp, vl) != BENCH_OK) rc = -1;
        if (lat) lat[(*nlat)++] = now_ns() - t0;
        done += b;
    }
out:
    free(keys); free(vals); free(kp); free(vp); free(kl); free(vl);
    return rc;
}

static int load_accounts(const bench_engine *e, void *conn, uint64_t n) {
    char (*keys)[KEY_LEN + 1] = malloc(n * sizeof(*keys));
    const void **kp = malloc(n * sizeof(*kp));
    const void **vp = malloc(n * sizeof(*vp));
    size_t *kl = malloc(n * sizeof(*kl)), *vl = malloc(n * sizeof(*vl));
    int64_t bal = INITIAL_BALANCE;
    int rc = -1;
    if (keys && kp && vp && kl && vl) {
        for (uint64_t i = 0; i < n; i++) {
            make_key(keys[i], "acct", i);
            kp[i] = keys[i]; kl[i] = KEY_LEN;
            vp[i] = &bal; vl[i] = sizeof(bal);
        }
        rc = e->put_batch(conn, n, kp, kl, vp, vl) == BENCH_OK ? 0 : -1;
    }
    free(keys); free(kp); free(vp); free(kl); free(vl);
    return rc;
}

static int sum_accounts(const bench_engine *e, void *conn, uint64_t n, int64_t *total) {
    *total = 0;
    for (uint64_t i = 0; i < n; i++) {
        char k[KEY_LEN + 1];
        int64_t b = 0;
        make_key(k, "acct", i);
        if (e->get(conn, k, KEY_LEN, &b, sizeof(b), NULL) != BENCH_OK) return -1;
        *total += b;
    }
    return 0;
}

/* ---------- timed mixed workloads ---------- */

typedef struct {
    const options *o;
    const bench_engine *e;
    void *db;
    workload w;
    int id;
    uint64_t ops; /* to do, unless the run has a fixed length */
    uint64_t done;
    uint64_t seed;
    uint64_t *lat; /* one for each operation done */
    uint64_t errors;
    uint64_t commits; /* that changed something */
    int open_failed;
    pthread_barrier_t *start;
} worker;

static void *worker_main(void *arg) {
    worker *wk = arg;
    const options *o = wk->o;
    void *conn = NULL;
    uint64_t room = o->seconds ? 1 << 16 : wk->ops;
    wk->lat = malloc((room ? room : 1) * sizeof(*wk->lat));
    if (!wk->lat || wk->e->thread_open(wk->db, &conn) != BENCH_OK) wk->open_failed = 1;
    pthread_barrier_wait(wk->start);
    if (wk->open_failed) return NULL;

    uint64_t rng = wk->seed;
    unsigned char *val = malloc(o->value_size > 8 ? o->value_size : 8);
    char k[KEY_LEN + 1], k2[KEY_LEN + 1];
    uint64_t stop = now_ns() + o->seconds * 1000000000u;

    while (o->seconds ? now_ns() < stop : wk->done < wk->ops) {
        if (wk->done == room) {
            uint64_t *more = realloc(wk->lat, 2 * room * sizeof(*more));
            if (!more) { wk->errors++; break; }
            wk->lat = more;
            room *= 2;
        }
        uint64_t r = splitmix(&rng);
        unsigned pct = (unsigned)(r % 100);
        int rc = BENCH_OK;
        uint64_t t0 = now_ns();
        switch (wk->w) {
        case W_READHEAVY:
        case W_BALANCED: {
            unsigned read_pct = wk->w == W_READHEAVY ? 95 : 50;
            make_key(k, "user", splitmix(&rng) % o->keys);
            if (pct < read_pct) {
                size_t vlen = 0;
                rc = wk->e->get(conn, k, KEY_LEN, val, o->value_size, &vlen);
                if (rc == BENCH_OK && vlen != o->value_size) rc = BENCH_ERR;
            } else {
                fill_value(val, o->value_size, &rng);
                rc = wk->e->put(conn, k, KEY_LEN, val, o->value_size);
                wk->commits++;
            }
            break;
        }
        case W_SCAN: {
            make_key(k, "user", splitmix(&rng) % o->keys);
            if (pct < 95) {
                int want = 10 + (int)(splitmix(&rng) % 91), found = 0;
                rc = wk->e->scan(conn, k, KEY_LEN, want, &found);
            } else {
                fill_value(val, o->value_size, &rng);
                rc = wk->e->put(conn, k, KEY_LEN, val, o->value_size);
                wk->commits++;
            }
            break;
        }
        case W_TRANSFER: {
            uint64_t a = splitmix(&rng) % o->accounts, b = splitmix(&rng) % (o->accounts - 1);
            if (b >= a) b++;
            make_key(k, "acct", a);
            make_key(k2, "acct", b);
            int applied = 0;
            rc = wk->e->transfer(conn, k, k2, KEY_LEN, (int64_t)(1 + splitmix(&rng) % 100),
                                 &applied);
            wk->commits += (uint64_t)applied;
            break;
        }
        default:
            rc = BENCH_ERR;
        }
        wk->lat[wk->done++] = now_ns() - t0;
        if (rc == BENCH_ERR) wk->errors++;
    }
    free(val);
    wk->e->thread_close(conn);
    return NULL;
}

static int run_mixed(const options *o, const bench_engine *e, void *db, workload w, int run,
                     run_result *res) {
    int nt = o->threads;
    worker *wk = calloc((size_t)nt, sizeof(*wk));
    pthread_t *th = calloc((size_t)nt, sizeof(*th));
    if (!wk || !th) return -1;
    pthread_barrier_t start;
    pthread_barrier_init(&start, NULL, (unsigned)nt + 1);

    for (int t = 0; t < nt; t++) {
        uint64_t share = o->ops / (uint64_t)nt + ((uint64_t)t < o->ops % (uint64_t)nt);
        wk[t] = (worker){ .o = o, .e = e, .db = db, .w = w, .id = t, .ops = share,
                          .seed = o->seed * 1000003u + (uint64_t)run * 7919u + (uint64_t)t,
                          .start = &start };
        pthread_create(&th[t], NULL, worker_main, &wk[t]);
    }
    bench_settle(); /* nor for loading the database */
    uint64_t syncs = bench_syncs(), sync_ns = bench_sync_ns();
    pthread_barrier_wait(&start);
    uint64_t t0 = now_ns();
    for (int t = 0; t < nt; t++) pthread_join(th[t], NULL);
    uint64_t elapsed = now_ns() - t0;
    pthread_barrier_destroy(&start);
    res->syncs = bench_syncs() - syncs;
    if (res->syncs) res->sync_us = (double)(bench_sync_ns() - sync_ns) / 1e3 / (double)res->syncs;

    int failed = 0;
    uint64_t done = 0;
    res->errors = 0;
    for (int t = 0; t < nt; t++) {
        failed |= wk[t].open_failed;
        res->errors += wk[t].errors;
        res->commits += wk[t].commits;
        done += wk[t].done;
    }
    uint64_t *lat = malloc((done ? done : 1) * sizeof(*lat));
    if (!lat) failed = 1;
    if (failed) goto out;
    uint64_t at = 0;
    for (int t = 0; t < nt; t++) {
        memcpy(lat + at, wk[t].lat, wk[t].done * sizeof(*lat));
        at += wk[t].done;
    }
    qsort(lat, done, sizeof(*lat), cmp_u64);
    res->ops = done;
    res->seconds = (double)elapsed / 1e9;
    res->ops_per_sec = (double)done / res->seconds;
    res->p50_us = percentile_us(lat, done, 0.50);
    res->p99_us = percentile_us(lat, done, 0.99);
    res->note = "per-op latency";
out:
    for (int t = 0; t < nt; t++) free(wk[t].lat);
    free(wk); free(th); free(lat);
    return failed ? -1 : 0;
}

/* ---------- reporting ---------- */

static void csv_header_if_new(FILE *f) {
    if (ftell(f) == 0)
        fprintf(f, "date,engine,workload,run,keys,ops,threads,value_size,cache_mb,"
                   "ops_per_sec,p50_us,p99_us,seconds,errors,latency_unit,check,"
                   "kernel,machine,durable,commits,syncs,sync_delay_us,log_mb,experiment,sync_us\n");
}

static void emit(const options *o, FILE *csv, const bench_engine *engine, const char *wname,
                 const char *run, uint64_t keys, const run_result *r, const char *check) {
    char sync[96] = "";
    if (r->commits && r->syncs)
        snprintf(sync, sizeof(sync), "  %.1f commits per sync, %.2f ms each",
                 (double)r->commits / (double)r->syncs, r->sync_us / 1000);
    if (r->log_mb > 0) snprintf(sync, sizeof(sync), "  %.1f MB of log", r->log_mb);
    if (!strcmp(wname, workload_names[W_RECOVERY]))
        printf("  %-8s %-15s run %-6s open again after %.1f ms  %s%s\n", engine->name, wname, run,
               r->seconds * 1000, check, sync);
    else
        printf("  %-8s %-15s run %-6s %10.0f ops/s  p50 %9.1f us  p99 %9.1f us  errors %" PRIu64
               "%s%s%s%s\n",
               engine->name, wname, run, r->ops_per_sec, r->p50_us, r->p99_us, r->errors,
               check && *check ? "  check " : "", check ? check : "",
               engine->durable ? "" : "  (not durable yet)", sync);
    if (!csv) return;
    struct utsname u;
    uname(&u);
    char date[32];
    char commits[24] = "", syncs[24] = "", log_mb[24] = "", sync_us[24] = ""; /* empty where not known */
    if (r->commits) {
        snprintf(commits, sizeof(commits), "%" PRIu64, r->commits);
        snprintf(syncs, sizeof(syncs), "%" PRIu64, r->syncs);
    }
    if (r->sync_us > 0) snprintf(sync_us, sizeof(sync_us), "%.1f", r->sync_us);
    if (r->log_mb > 0) snprintf(log_mb, sizeof(log_mb), "%.1f", r->log_mb);
    time_t now = time(NULL);
    strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", localtime(&now));
    fprintf(csv,
            "%s,%s,%s,%s,%" PRIu64 ",%" PRIu64 ",%d,%zu,%zu,%.1f,%.1f,%.1f,%.3f,%" PRIu64
            ",%s,%s,%s,%s,%s,%s,%s,%" PRIu64 ",%s,%s,%s\n",
            date, engine->name, wname, run, keys, r->ops, o->threads, o->value_size, o->cache_mb,
            r->ops_per_sec, r->p50_us, r->p99_us, r->seconds, r->errors, r->note,
            check ? check : "", u.release, u.machine, engine->durable ? "yes" : "no",
            commits, syncs, o->sync_delay_us, log_mb, o->experiment, sync_us);
    fflush(csv);
}

static int cmp_result(const void *a, const void *b) {
    double x = ((const run_result *)a)->ops_per_sec, y = ((const run_result *)b)->ops_per_sec;
    return x < y ? -1 : x > y;
}

static void emit_median(const options *o, FILE *csv, const bench_engine *engine, const char *wname,
                        uint64_t keys, run_result *rs, int n, const char *check) {
    if (o->run) return;
    qsort(rs, (size_t)n, sizeof(*rs), cmp_result);
    emit(o, csv, engine, wname, "median", keys, &rs[n / 2], check);
}

/* ---------- workloads ---------- */

static int bench_mixed(const options *o, FILE *csv, const bench_engine *e, workload w) {
    char dir[4200];
    if (fresh_dir(o, e->name, dir, sizeof(dir))) return -1;
    bench_config cfg = { .cache_mb = o->cache_mb };
    void *db = NULL, *conn = NULL;
    int rc = -1;
    if (e->open(dir, &cfg, &db) != BENCH_OK) goto out;
    if (e->thread_open(db, &conn) != BENCH_OK) goto out_close;

    uint64_t rng = o->seed;
    uint64_t keys = w == W_TRANSFER ? o->accounts : o->keys;
    if (w == W_TRANSFER ? load_accounts(e, conn, o->accounts)
                        : load_keys(e, conn, "user", o->keys, o->value_size, &rng, 0, NULL, NULL)) {
        fprintf(stderr, "%s: preload failed\n", e->name);
        goto out_conn;
    }

    run_result *rs = calloc((size_t)o->runs, sizeof(*rs));
    char check[64] = "";
    rc = 0;
    for (int r = o->run ? o->run - 1 : 0; r < o->runs && rc == 0; r++) {
        if (run_mixed(o, e, db, w, r, &rs[r])) {
            fprintf(stderr, "%s: a worker could not open a connection\n", e->name);
            rc = -1;
            break;
        }
        if (rs[r].errors) rc = -1; /* reported below, then the workload is marked FAILED */
        if (w == W_TRANSFER) {
            int64_t total = 0;
            int64_t want = (int64_t)o->accounts * INITIAL_BALANCE;
            if (sum_accounts(e, conn, o->accounts, &total) == 0 && total == want) {
                snprintf(check, sizeof(check), "total-conserved");
            } else {
                snprintf(check, sizeof(check), "TOTAL-CHANGED(%" PRId64 ")", total - want);
                rc = -1;
            }
        }
        char runname[16];
        snprintf(runname, sizeof(runname), "%d", r + 1);
        emit(o, csv, e, workload_names[w], runname, keys, &rs[r], check);
    }
    if (rc == 0) emit_median(o, csv, e, workload_names[w], keys, rs, o->runs, check);
    free(rs);
out_conn:
    e->thread_close(conn);
out_close:
    e->close(db);
out:
    rm_rf(dir);
    return rc;
}

static int bench_bulkload(const options *o, FILE *csv, const bench_engine *e) {
    const char *phase_names[2] = { "bulkload-sorted", "bulkload-random" };
    run_result *rs[2] = { calloc((size_t)o->runs, sizeof(run_result)),
                          calloc((size_t)o->runs, sizeof(run_result)) };
    uint64_t nbatches = o->keys / BATCH + 2;
    uint64_t *lat = malloc(nbatches * sizeof(*lat));
    int rc = 0;
    for (int r = o->run ? o->run - 1 : 0; r < o->runs && rc == 0; r++) {
        char dir[4200];
        if (fresh_dir(o, e->name, dir, sizeof(dir))) { rc = -1; break; }
        bench_config cfg = { .cache_mb = o->cache_mb };
        void *db = NULL, *conn = NULL;
        if (e->open(dir, &cfg, &db) != BENCH_OK) { rm_rf(dir); rc = -1; break; }
        if (e->thread_open(db, &conn) != BENCH_OK) { e->close(db); rm_rf(dir); rc = -1; break; }
        uint64_t rng = o->seed + (uint64_t)r;
        for (int phase = 0; phase < 2 && rc == 0; phase++) {
            uint64_t nlat = 0, t0 = now_ns();
            if (load_keys(e, conn, phase == 0 ? "sort" : "rand", o->keys, o->value_size, &rng,
                          phase, lat, &nlat)) {
                rc = -1;
                break;
            }
            run_result *x = &rs[phase][r];
            x->seconds = (double)(now_ns() - t0) / 1e9;
            x->ops = o->keys;
            x->ops_per_sec = (double)o->keys / x->seconds;
            qsort(lat, nlat, sizeof(*lat), cmp_u64);
            x->p50_us = percentile_us(lat, nlat, 0.50);
            x->p99_us = percentile_us(lat, nlat, 0.99);
            x->note = "per-batch latency (10000 rows)";
            char runname[16];
            snprintf(runname, sizeof(runname), "%d", r + 1);
            emit(o, csv, e, phase_names[phase], runname, o->keys, x, "");
        }
        e->thread_close(conn);
        e->close(db);
        rm_rf(dir);
    }
    if (rc == 0)
        for (int p = 0; p < 2; p++)
            emit_median(o, csv, e, phase_names[p], o->keys, rs[p], o->runs, "");
    free(rs[0]); free(rs[1]); free(lat);
    return rc;
}

/* Random updates of the loaded database in crash_in, then kill -9 with it open. */
static int update_and_die(const options *o, const bench_engine *e) {
    enum { PER_COMMIT = 100 };
    bench_config cfg = { .cache_mb = o->cache_mb };
    void *db = NULL, *conn = NULL;
    static char keys[PER_COMMIT][KEY_LEN + 1];
    static unsigned char vals[PER_COMMIT][1024];
    const void *kp[PER_COMMIT], *vp[PER_COMMIT];
    size_t kl[PER_COMMIT], vl[PER_COMMIT];
    uint64_t rng = o->seed;
    if (e->open(o->crash_in, &cfg, &db) != BENCH_OK || e->thread_open(db, &conn) != BENCH_OK) return 1;
    for (uint64_t done = 0; done < o->ops;) {
        size_t n = 0;
        for (; n < PER_COMMIT && done < o->ops; n++, done++) {
            make_key(keys[n], "user", splitmix(&rng) % o->keys);
            fill_value(vals[n], o->value_size, &rng);
            if (done + 1 == o->ops) make_key(keys[n], "last", 0);
            kp[n] = keys[n];
            vp[n] = vals[n];
            kl[n] = KEY_LEN;
            vl[n] = o->value_size;
        }
        if (e->put_batch(conn, n, kp, kl, vp, vl) != BENCH_OK) return 1;
    }
    kill(getpid(), SIGKILL);
    return 1;
}

/* Runs update_and_die as a new program. A fork alone is not enough: the engines may
 * have threads by now (LevelDB compacts in one), and a fork does not copy those. */
static int crash_during_updates(const options *o, const bench_engine *e, const char *dir, int run) {
    char keys[24], ops[24], size[24], cache[24], seed[24];
    snprintf(keys, sizeof(keys), "%" PRIu64, o->keys);
    snprintf(ops, sizeof(ops), "%" PRIu64, o->ops);
    snprintf(size, sizeof(size), "%zu", o->value_size);
    snprintf(cache, sizeof(cache), "%zu", o->cache_mb);
    snprintf(seed, sizeof(seed), "%" PRIu64, o->seed + 1000 + (uint64_t)run);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        execlp(o->program, o->program, "--crash-in", dir, "--engine", e->name, "--keys", keys,
               "--ops", ops, "--value-size", size, "--cache-mb", cache, "--seed", seed,
               (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL ? 0 : -1;
}

/* How long it takes to open the database and read a key after a crash. */
static int bench_recovery(const options *o, FILE *csv, const bench_engine *e) {
    run_result *rs = calloc((size_t)o->runs, sizeof(*rs));
    unsigned char *val = malloc(o->value_size);
    bench_config cfg = { .cache_mb = o->cache_mb };
    int rc = rs && val ? 0 : -1;
    for (int r = o->run ? o->run - 1 : 0; r < o->runs && rc == 0; r++) {
        char dir[4200];
        void *db = NULL, *conn = NULL;
        uint64_t rng = o->seed;
        rc = -1;
        if (fresh_dir(o, e->name, dir, sizeof(dir))) break;
        if (e->open(dir, &cfg, &db) != BENCH_OK) goto next;
        if (e->thread_open(db, &conn) == BENCH_OK) {
            rc = load_keys(e, conn, "user", o->keys, o->value_size, &rng, 0, NULL, NULL);
            e->thread_close(conn);
        }
        e->close(db);
        if (rc != 0) goto next;

        rc = -1;
        if (crash_during_updates(o, e, dir, r)) goto next;

        char last[KEY_LEN + 1];
        size_t vlen = 0;
        make_key(last, "last", 0);
        uint64_t t0 = now_ns();
        if (e->open(dir, &cfg, &db) != BENCH_OK) goto next;
        if (e->thread_open(db, &conn) == BENCH_OK) {
            int found = e->get(conn, last, KEY_LEN, val, o->value_size, &vlen);
            double seconds = (double)(now_ns() - t0) / 1e9;
            rs[r] = (run_result){ .ops_per_sec = 1 / seconds, .p50_us = seconds * 1e6,
                                  .p99_us = seconds * 1e6, .ops = o->ops, .seconds = seconds,
                                  .note = "time to open after a crash" };
            if (e->recovered) rs[r].log_mb = (double)e->recovered(db) / 1048576;
            rc = found == BENCH_OK && vlen == o->value_size ? 0 : -1;
            e->thread_close(conn);
            char runname[16];
            snprintf(runname, sizeof(runname), "%d", r + 1);
            emit(o, csv, e, workload_names[W_RECOVERY], runname, o->keys, &rs[r],
                 rc == 0 ? "last-commit-there" : "LAST-COMMIT-LOST");
        }
        e->close(db);
    next:
        rm_rf(dir);
    }
    if (rc == 0)
        emit_median(o, csv, e, workload_names[W_RECOVERY], o->keys, rs, o->runs,
                    "last-commit-there");
    free(rs);
    free(val);
    return rc;
}

/* ---------- main ---------- */

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s [--engine sqlite|leveldb|walrusdb|walrusdb-nogroup|walrusdb-lru|\n"
            "                 walrusdb-nockpt|all]\n"
            "       [--workload readheavy|balanced|scan|transfer|bulkload|recovery|all]\n"
            "       [--keys N] [--ops N] [--threads N] [--value-size N] [--accounts N]\n"
            "       [--cache-mb N] [--runs N] [--dir PATH] [--csv FILE] [--seed N]\n"
            "       [--sync-delay-us N] [--seconds N] [--run N] [--experiment NAME]\n",
            argv0);
}

static int parse_u64(const char *s, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end || s[0] == '-' || s[0] == '\0') return -1;
    *out = v;
    return 0;
}

int main(int argc, char **argv) {
    options o = { .engine = NULL, .workload = -1, .keys = 100000, .ops = 10000, .threads = 1,
                  .runs = 3, .value_size = 100, .accounts = 1000, .cache_mb = 16, .dir = "/tmp",
                  .csv = NULL, .seed = 42, .experiment = "", .program = argv[0] };
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        uint64_t n = 0;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        if (!strcmp(a, "--version")) {
            printf("sqlite %s, leveldb %d.%d\n", sqlite3_libversion(), leveldb_major_version(),
                   leveldb_minor_version());
            return 0;
        }
        if (!v) { usage(argv[0]); return 2; }
        i++;
        if (!strcmp(a, "--engine")) {
            o.engine = strcmp(v, "all") ? v : NULL;
        } else if (!strcmp(a, "--workload")) {
            o.workload = -2;
            if (!strcmp(v, "all")) o.workload = -1;
            for (int w = 0; w < W_COUNT; w++) if (!strcmp(v, workload_names[w])) o.workload = w;
            if (o.workload == -2) { fprintf(stderr, "unknown workload %s\n", v); return 2; }
        } else if (!strcmp(a, "--dir")) {
            o.dir = v;
        } else if (!strcmp(a, "--csv")) {
            o.csv = v;
        } else if (!strcmp(a, "--experiment")) {
            o.experiment = v;
        } else if (!strcmp(a, "--crash-in")) {
            o.crash_in = v;
        } else if (parse_u64(v, &n) != 0) {
            fprintf(stderr, "%s needs a non-negative number\n", a);
            return 2;
        } else if (!strcmp(a, "--keys")) o.keys = n;
        else if (!strcmp(a, "--ops")) o.ops = n;
        else if (!strcmp(a, "--threads")) o.threads = (int)n;
        else if (!strcmp(a, "--value-size")) o.value_size = (size_t)n;
        else if (!strcmp(a, "--accounts")) o.accounts = n;
        else if (!strcmp(a, "--cache-mb")) o.cache_mb = (size_t)n;
        else if (!strcmp(a, "--runs")) o.runs = (int)n;
        else if (!strcmp(a, "--seed")) o.seed = n;
        else if (!strcmp(a, "--sync-delay-us")) o.sync_delay_us = n;
        else if (!strcmp(a, "--seconds")) o.seconds = n;
        else if (!strcmp(a, "--run")) o.run = (int)n;
        else { usage(argv[0]); return 2; }
    }
    if (o.run) o.runs = o.run;
    if (o.keys == 0 || o.ops == 0 || o.threads < 1 || o.threads > 256 || o.runs < 1 ||
        o.value_size == 0 || o.value_size > 1024 || o.accounts < 2 || o.cache_mb == 0) {
        fprintf(stderr, "invalid option: need keys, ops, runs, cache-mb >= 1, threads 1-256, "
                        "value-size 1-1024, accounts >= 2\n");
        return 2;
    }
    if (o.engine) {
        int known = 0;
        for (size_t i = 0; i < ENGINE_COUNT; i++) known |= !strcmp(o.engine, engines[i]->name);
        if (!known) { fprintf(stderr, "unknown engine %s\n", o.engine); return 2; }
    }
    if (o.crash_in)
        for (size_t i = 0; i < ENGINE_COUNT; i++)
            if (o.engine && !strcmp(o.engine, engines[i]->name)) return update_and_die(&o, engines[i]);

    FILE *csv = NULL;
    if (o.csv) {
        csv = fopen(o.csv, "a");
        if (!csv) { fprintf(stderr, "open %s: %s\n", o.csv, strerror(errno)); return 1; }
        csv_header_if_new(csv);
    }

    bench_set_sync_delay((long)o.sync_delay_us);
    printf("walrus-bench: keys %" PRIu64 ", ops %" PRIu64 ", threads %d, value %zu B, "
           "cache %zu MB, runs %d\n",
           o.keys, o.ops, o.threads, o.value_size, o.cache_mb, o.runs);
    printf("versions: sqlite %s, leveldb %d.%d\n", sqlite3_libversion(), leveldb_major_version(),
           leveldb_minor_version());
    int failures = 0;
    for (size_t i = 0; i < ENGINE_COUNT; i++) {
        const bench_engine *e = engines[i];
        if (o.engine ? strcmp(o.engine, e->name) != 0 : i >= ENGINES_IN_ALL) continue;
        printf("%s: %s\n", e->name, e->setup);
        for (int w = 0; w < W_COUNT; w++) {
            if (o.workload >= 0 && o.workload != w) continue;
            int rc = w == W_BULKLOAD   ? bench_bulkload(&o, csv, e)
                     : w == W_RECOVERY ? bench_recovery(&o, csv, e)
                                       : bench_mixed(&o, csv, e, (workload)w);
            if (rc) {
                fprintf(stderr, "%s %s FAILED\n", e->name, workload_names[w]);
                failures++;
            }
        }
    }
    if (csv) fclose(csv);
    return failures ? 1 : 0;
}
