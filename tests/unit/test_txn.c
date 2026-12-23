/* Transactions from the inside: that a rollback restores the pages byte for byte,
 * that no page gets ahead of the log, and that the log alone is enough to put a
 * crashed database right. (Doing that for real is stage 6. The replay here is
 * a minimal one, to prove that everything it needs is in the log.) */
#define _POSIX_C_SOURCE 200809L
#include <walrus.h>

#include "../../src/txn/txn.h"
#include "../../src/common/failpoint.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-txn-XXXXXX";

static uint32_t rng = 2463534242u;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}

/* ---------- all the layers, opened by hand ---------- */

typedef struct {
    wdb_disk *disk;
    wdb_log *log;
    wdb_bufpool *pool;
    wdb_btree *tree;
    wdb_txnmgr *m;
} env;

static int hook(void *log, uint64_t lsn) { return wdb_log_flush(log, lsn); }

static const char *path(const char *name, const char *ext) {
    static char p[4][256];
    static int i;
    i = (i + 1) % 4;
    snprintf(p[i], sizeof(p[i]), "%s/%s.%s", tmpdir, name, ext);
    return p[i];
}

/* Returns 0, or -1 if anything fails or the log is not empty. */
static int env_open(env *e, const char *name, size_t frames) {
    int pending;
    memset(e, 0, sizeof(*e));
    if (wdb_disk_open(path(name, "db"), WDB_DISK_CREATE, &e->disk) != WDB_DISK_OK ||
        wdb_log_open(path(name, "wal"), wdb_disk_checkpoint_lsn(e->disk), &e->log, &pending) != 0 ||
        pending || wdb_bp_create(e->disk, frames, &e->pool) != 0)
        return -1;
    wdb_bp_set_wal_hook(e->pool, hook, e->log);
    if (wdb_bt_open(e->pool, &e->tree) != 0 || wdb_bt_flush(e->tree) != 0) return -1;
    return wdb_txnmgr_create(e->tree, e->log, 100, &e->m);
}

/* Throw everything in memory away, as a crash does. */
static void env_crash(env *e) {
    wdb_txnmgr_destroy(e->m);
    wdb_bt_close(e->tree);
    wdb_bp_abandon(e->pool);
    wdb_log_close(e->log);
    wdb_disk_abandon(e->disk);
}

static int env_close(env *e) {
    int rc = wdb_txnmgr_checkpoint(e->m);
    env_crash(e);
    return rc;
}

static int tree_ok(env *e) {
    wdb_bt_report r;
    return wdb_bt_check(e->tree, &r) == WDB_BT_OK &&
           wdb_disk_page_count(e->disk) == 1 + r.leaves + r.internals;
}

/* ---------- pictures of every page ---------- */

typedef struct {
    uint32_t pages;
    unsigned char *data; /* page 0 is the header */
} picture;

static picture take_picture(env *e) {
    picture p = { wdb_disk_page_count(e->disk), NULL };
    p.data = malloc((size_t)p.pages * WDB_PAGE_SIZE);
    wdb_disk_get_header(e->disk, p.data);
    for (wdb_pgno i = 1; i < p.pages; i++) {
        wdb_page *pg;
        if (wdb_bp_fetch(e->pool, i, &pg) != WDB_BP_OK) {
            memset(p.data + i * WDB_PAGE_SIZE, 0xBB, WDB_PAGE_SIZE);
            continue;
        }
        memcpy(p.data + i * WDB_PAGE_SIZE, wdb_page_data(pg), WDB_PAGE_SIZE);
        wdb_bp_unpin(e->pool, pg, 0);
    }
    return p;
}

/* Blank what is allowed to differ: LSNs, checksums and the checkpoint. */
static void blank(unsigned char *page, wdb_pgno pgno) {
    if (pgno == 0) memset(page + WDB_HDR_CHECKPOINT_LSN, 0, 12), memset(page + WDB_HDR_LSN, 0, 8);
    else memset(page + WDB_PG_LSN, 0, 12);
}

/* Number of pages that differ, or -1 if the files have different lengths. */
static int compare(const picture *a, const picture *b) {
    if (a->pages != b->pages) return -1;
    int differ = 0;
    for (wdb_pgno i = 0; i < a->pages; i++) {
        unsigned char x[WDB_PAGE_SIZE], y[WDB_PAGE_SIZE];
        memcpy(x, a->data + i * WDB_PAGE_SIZE, WDB_PAGE_SIZE);
        memcpy(y, b->data + i * WDB_PAGE_SIZE, WDB_PAGE_SIZE);
        blank(x, i);
        blank(y, i);
        differ += memcmp(x, y, WDB_PAGE_SIZE) != 0;
    }
    return differ;
}

/* ---------- random work ---------- */

static int put(env *e, wdb_txn *t, const char *k, unsigned vlen) {
    char v[WDB_MAX_VAL];
    memset(v, 'a' + (int)rnd(26), vlen);
    return wdb_txn_put(e->m, t, k, strlen(k), v, vlen);
}

/* n random puts, overwrites and deletes in t. Returns the number of failures. */
static int random_ops(env *e, wdb_txn *t, int n, unsigned key_space, unsigned max_val) {
    int bad = 0;
    char k[40];
    for (int i = 0; i < n; i++) {
        unsigned id = rnd(key_space);
        snprintf(k, sizeof(k), "%0*u", 6 + (int)(id % 30), id);
        if (rnd(4) == 0) {
            int rc = wdb_txn_delete(e->m, t, k, strlen(k));
            bad += rc != WDB_BT_OK && rc != WDB_BT_NOTFOUND;
        } else {
            bad += put(e, t, k, rnd(max_val + 1)) != WDB_BT_OK;
        }
    }
    return bad;
}

/* ---------- rolling back ---------- */

static void abort_restores(const char *name, size_t frames, int base_ops, int txn_ops) {
    env e;
    CHECK(env_open(&e, name, frames) == 0);
    CHECK(random_ops(&e, NULL, base_ops, 100000, 300) == 0);
    uint32_t height = wdb_disk_tree_height(e.disk);
    int grew = 0, same = 1, sound = 1;
    for (int round = 0; round < 6; round++) {
        picture before = take_picture(&e);
        wdb_txn *t;
        CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK);
        CHECK(random_ops(&e, t, txn_ops, 100000, WDB_MAX_VAL) == 0);
        grew |= wdb_disk_tree_height(e.disk) > height;
        CHECK(wdb_disk_page_count(e.disk) > before.pages); /* it did split */
        CHECK(wdb_disk_header_lsn(e.disk) > wdb_get64(before.data, WDB_HDR_LSN));
        if (round == 2) CHECK(wdb_txnmgr_checkpoint(e.m) == WDB_BT_OK); /* writes its pages */
        wdb_txn_abort(t);
        picture after = take_picture(&e);
        same &= compare(&before, &after) == 0;
        sound &= tree_ok(&e);

        /* the same from the file */
        CHECK(env_close(&e) == WDB_BT_OK && env_open(&e, name, frames) == 0);
        picture reread = take_picture(&e);
        same &= compare(&before, &reread) == 0;
        free(before.data);
        free(after.data);
        free(reread.data);
        CHECK(random_ops(&e, NULL, 5, 100000, 300) == 0); /* and it still works */
    }
    CHECK(same);
    CHECK(sound);
    CHECK(grew);
    CHECK(env_close(&e) == WDB_BT_OK);
}

static void test_abort_restores_every_byte(void) {
    abort_restores("empty", 512, 0, 300);   /* from one empty leaf: the root splits */
    abort_restores("big", 4096, 900, 4000); /* two levels to three */
    abort_restores("evict", 64, 900, 4000); /* uncommitted pages go to disk and back */
}

/* Two transactions side by side: one rolls back, the other's changes stay. */
static void test_abort_leaves_others_alone(void) {
    env e;
    CHECK(env_open(&e, "others", 256) == 0);
    char k[16];
    for (int i = 0; i < 3000; i++) {
        snprintf(k, sizeof(k), "k%05d", i);
        CHECK(put(&e, NULL, k, 100) == WDB_BT_OK);
    }
    int ok = 1;
    for (int round = 0; round < 50; round++) {
        wdb_txn *a, *b;
        CHECK(wdb_txn_begin(e.m, &a) == WDB_BT_OK && wdb_txn_begin(e.m, &b) == WDB_BT_OK);
        for (int i = 0; i < 10; i++) {
            snprintf(k, sizeof(k), "k%05d", (int)rnd(1400)); /* far apart, so other pages */
            ok &= put(&e, a, k, 100) == WDB_BT_OK;
            snprintf(k, sizeof(k), "k%05d", 1600 + (int)rnd(1400));
            ok &= put(&e, b, k, 100) == WDB_BT_OK;
        }
        snprintf(k, sizeof(k), "k%05d", 1600);
        ok &= wdb_txn_put(e.m, b, k, 6, &round, sizeof(round)) == WDB_BT_OK;
        snprintf(k, sizeof(k), "k%05d", 100);
        int marker = -1, got = -2;
        ok &= wdb_txn_put(e.m, a, k, 6, &marker, sizeof(marker)) == WDB_BT_OK;
        if (round % 2) wdb_txn_abort(a), ok &= wdb_txn_commit(b) == WDB_BT_OK;
        else ok &= wdb_txn_commit(b) == WDB_BT_OK, wdb_txn_abort(a);
        ok &= wdb_txn_get(e.m, NULL, "k01600", 6, &got, sizeof(got), NULL, 0) == WDB_BT_OK && got == round;
        ok &= wdb_txn_get(e.m, NULL, "k00100", 6, &got, sizeof(got), NULL, 0) == WDB_BT_OK && got != -1;
    }
    CHECK(ok);
    CHECK(tree_ok(&e));
    CHECK(env_close(&e) == WDB_BT_OK);
}

static int is_leaf(env *e, wdb_pgno p) {
    wdb_page *pg;
    if (wdb_bp_fetch(e->pool, p, &pg) != WDB_BP_OK) return 0;
    int leaf = wdb_page_type(wdb_page_data(pg)) == WDB_PAGE_LEAF;
    wdb_bp_unpin(e->pool, pg, 0);
    return leaf;
}

/* A put that cannot get its new pages leaves no trace, in a transaction or not. */
static void test_failed_put_changes_nothing(void) {
    for (int in_txn = 0; in_txn < 2; in_txn++) {
        env e;
        char k[24];
        CHECK(env_open(&e, in_txn ? "failed1" : "failed0", 8) == 0);
        wdb_txn *t = NULL;
        if (in_txn) CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK);
        for (int n = 0; n < 400; n++) {
            snprintf(k, sizeof(k), "k%05d", n);
            CHECK(put(&e, t, k, 900) == WDB_BT_OK);
        }
        /* Pin leaves away from the path until only the path itself fits: then a
         * put works as long as it does not have to split. */
        wdb_page *pins[8];
        unsigned pinned = 0, height = wdb_disk_tree_height(e.disk);
        for (wdb_pgno p = 1; pinned < 8 - height; p++)
            if (is_leaf(&e, p) && wdb_bp_fetch(e.pool, p, &pins[pinned]) == WDB_BP_OK) pinned++;
        int rc = WDB_BT_OK;
        for (int i = 0; i < 8 && rc == WDB_BT_OK; i++) {
            picture before = take_picture(&e);
            uint64_t log_end = wdb_log_end(e.log);
            snprintf(k, sizeof(k), "k00399-%d", i);
            rc = put(&e, t, k, 900);
            if (rc != WDB_BT_OK) {
                picture after = take_picture(&e);
                CHECK(compare(&before, &after) == 0);
                CHECK(wdb_log_end(e.log) == log_end);
                free(after.data);
            }
            free(before.data);
        }
        CHECK(rc == WDB_BP_FULL);
        while (pinned > 0) wdb_bp_unpin(e.pool, pins[--pinned], 0);
        CHECK(put(&e, t, k, 900) == WDB_BT_OK); /* now it fits */
        if (t) CHECK(wdb_txn_commit(t) == WDB_BT_OK);
        CHECK(tree_ok(&e));
        CHECK(env_close(&e) == WDB_BT_OK);
    }
}

/* A scan must not show what a crash could still take back. After a rollback the
 * records that restored the page are not durable yet. */
static void test_scan_waits_for_the_log(void) {
    env e;
    wdb_txn *t;
    wdb_txn_cursor *c;
    CHECK(env_open(&e, "scanlog", 64) == 0);
    for (int in_txn = 0; in_txn < 2; in_txn++) {
        CHECK(put(&e, NULL, "k", 10) == WDB_BT_OK);
        CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK && put(&e, t, "k", 20) == WDB_BT_OK);
        CHECK(wdb_txn_scan(e.m, t, NULL, 0, NULL, 0, &c) == WDB_BT_OK); /* its own: no wait */
        wdb_txn_cursor_close(c);
        CHECK(!wdb_log_is_durable(e.log, wdb_log_end(e.log) - 1));
        wdb_txn_abort(t);
        t = NULL;
        CHECK(!wdb_log_is_durable(e.log, wdb_log_end(e.log) - 1));
        if (in_txn) CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK);
        CHECK(wdb_txn_scan(e.m, t, NULL, 0, NULL, 0, &c) == WDB_BT_OK);
        CHECK(wdb_log_is_durable(e.log, wdb_log_end(e.log) - 1));
        wdb_txn_cursor_close(c);
        if (t) wdb_txn_abort(t);
    }
    CHECK(env_close(&e) == WDB_BT_OK);
}

/* ---------- replaying the log ---------- */

typedef struct { uint64_t id, last; int over; } replay_txn;

static void write_page(int fd, wdb_pgno p, unsigned char *page) {
    if (p == 0) {
        wdb_put32(page, WDB_HDR_CHECKSUM, wdb_header_checksum(page));
    } else {
        wdb_put32(page, WDB_PG_ID, p);
        wdb_put32(page, WDB_PG_CHECKSUM, wdb_page_checksum(page));
    }
    if (pwrite(fd, page, WDB_PAGE_SIZE, (off_t)p * WDB_PAGE_SIZE) != WDB_PAGE_SIZE) abort();
}

static void change(int fd, const wdb_logrec *rec, uint64_t lsn, int undo) {
    unsigned char page[WDB_PAGE_SIZE] = { 0 };
    unsigned at = rec->page ? WDB_PG_LSN : WDB_HDR_LSN;
    if (pread(fd, page, WDB_PAGE_SIZE, (off_t)rec->page * WDB_PAGE_SIZE) < 0) abort();
    if (!undo && wdb_get64(page, at) >= rec->lsn) return; /* already there */
    wdb_logrange r;
    for (size_t pos = 0; wdb_logrec_next(rec, &pos, &r);)
        memcpy(page + r.off, undo ? r.before : r.after, r.len);
    wdb_put64(page, at, lsn);
    write_page(fd, rec->page, page);
}

/* Bring name.db up to date from name.wal: repeat every change that is missing,
 * then undo transactions that did not finish. Returns the number of those, or
 * -1 if the files do not fit together. */
static int replay(const char *name) {
    int fd = open(path(name, "db"), O_RDWR), pending, losers = 0, n = 0;
    unsigned char page[WDB_PAGE_SIZE], buf[WDB_LOGREC_MAX];
    if (fd < 0 || pread(fd, page, WDB_PAGE_SIZE, 0) != WDB_PAGE_SIZE) return -1;
    wdb_log *log;
    if (wdb_log_open(path(name, "wal"), wdb_get64(page, WDB_HDR_CHECKPOINT_LSN), &log, &pending) != 0)
        return -1;
    uint64_t end = wdb_log_end(log);

    /* The WAL rule: nothing in the data file is newer than the log. */
    int ahead = wdb_get64(page, WDB_HDR_LSN) >= end;
    for (wdb_pgno p = 1; pread(fd, page, WDB_PAGE_SIZE, (off_t)p * WDB_PAGE_SIZE) == WDB_PAGE_SIZE; p++)
        ahead += wdb_get64(page, WDB_PG_LSN) >= end;

    replay_txn *txns = calloc(100000, sizeof(*txns));
    wdb_logrec rec;
    for (uint64_t lsn = wdb_log_base(log); lsn < end; lsn += rec.length) {
        if (wdb_log_read(log, lsn, buf, &rec) != WDB_LOG_OK) return -1;
        int i = n - 1;
        while (i >= 0 && txns[i].id != rec.txn_id) i--;
        if (i < 0) {
            if (rec.type != WDB_LOG_BEGIN || n == 100000) return -1;
            i = n++;
            txns[i].id = rec.txn_id;
        }
        if (rec.prev_lsn != txns[i].last || txns[i].over) return -1; /* the chain is whole */
        txns[i].last = lsn;
        txns[i].over = rec.type == WDB_LOG_COMMIT || rec.type == WDB_LOG_END;
        if (rec.type == WDB_LOG_UPDATE || rec.type == WDB_LOG_CLR) change(fd, &rec, lsn, 0);
    }
    for (int i = 0; i < n; i++) {
        if (txns[i].over) continue;
        losers++;
        for (uint64_t lsn = txns[i].last; lsn != 0;) {
            if (wdb_log_read(log, lsn, buf, &rec) != WDB_LOG_OK) return -1;
            if (rec.type == WDB_LOG_UPDATE) change(fd, &rec, lsn, 1);
            lsn = rec.type == WDB_LOG_CLR ? rec.undo_next_lsn : rec.prev_lsn;
        }
    }
    if (pread(fd, page, WDB_PAGE_SIZE, 0) != WDB_PAGE_SIZE) return -1;
    wdb_put64(page, WDB_HDR_CHECKPOINT_LSN, end);
    write_page(fd, 0, page);
    free(txns);
    wdb_log_close(log);
    close(fd);
    return ahead ? -1 : losers;
}

static int copy_file(const char *from, const char *to) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", from, to);
    return system(cmd);
}

/* Add n pages of rubbish to the end of a data file. After a power failure,
 * space the file had just grown into can hold anything. */
static void add_rubbish(const char *file, int n) {
    unsigned char page[WDB_PAGE_SIZE];
    memset(page, 0xEE, sizeof(page));
    wdb_put64(page, WDB_PG_LSN, 1);
    FILE *f = fopen(file, "a");
    while (n-- > 0) fwrite(page, sizeof(page), 1, f);
    fclose(f);
}

/* The log alone rebuilds every page, from an old copy of the data file as well
 * as from the one the crash left. */
static void test_log_rebuilds_the_pages(void) {
    for (int unfinished = 0; unfinished < 2; unfinished++) {
        env e;
        const char *name = unfinished ? "rebuild1" : "rebuild0";
        const char *old = unfinished ? "old1" : "old0";
        CHECK(env_open(&e, name, 64) == 0);
        CHECK(random_ops(&e, NULL, 300, 20000, 300) == 0);
        CHECK(wdb_txnmgr_checkpoint(e.m) == WDB_BT_OK);
        CHECK(copy_file(path(name, "db"), path(old, "db")) == 0);
        add_rubbish(path(old, "db"), 500);
        for (int i = 0; i < 60; i++) {
            wdb_txn *t;
            CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK);
            CHECK(random_ops(&e, t, 1 + (int)rnd(80), 20000, 500) == 0);
            if (i % 3) CHECK(wdb_txn_commit(t) == WDB_BT_OK);
            else wdb_txn_abort(t);
        }
        picture want = take_picture(&e);
        if (unfinished) {
            wdb_txn *t;
            CHECK(wdb_txn_begin(e.m, &t) == WDB_BT_OK);
            CHECK(random_ops(&e, t, 1500, 20000, 500) == 0);
        }
        CHECK(wdb_log_flush_all(e.log) == WDB_LOG_OK);
        CHECK(copy_file(path(name, "wal"), path(old, "wal")) == 0);
        env_crash(&e);
        CHECK(replay(name) == unfinished);
        CHECK(replay(old) == unfinished);
        for (int i = 0; i < 2; i++) {
            CHECK(env_open(&e, i ? old : name, 64) == 0);
            picture got = take_picture(&e);
            CHECK(compare(&want, &got) == 0);
            CHECK(tree_ok(&e));
            free(got.data);
            CHECK(env_close(&e) == WDB_BT_OK);
        }
        free(want.data);
    }
}

/* ---------- dying in the middle ---------- */

/* Transaction i of thread w puts two keys and then commits, or aborts if i is a
 * multiple of 4. Commits are acknowledged on a pipe after the call returned. */
struct crasher { env *e; int w, fd, limit; };
typedef struct { int w, i; } ack;

static void pair_key(char *k, int w, int i, char half) { snprintf(k, 32, "%d:%c:%d", i * 7919 % 1000, half, i * 10 + w); }

static void *crash_worker(void *arg) {
    struct crasher *c = arg;
    char k[32], v[600];
    for (int i = 1; i <= c->limit; i++) {
        for (int try = 0;; try++) {
            wdb_txn *t;
            if (wdb_txn_begin(c->e->m, &t) != WDB_BT_OK) _exit(9);
            int rc = WDB_BT_OK;
            for (int h = 0; h < 2 && rc == WDB_BT_OK; h++) {
                pair_key(k, c->w, i, h ? 'b' : 'a');
                memset(v, 'a' + i % 26, sizeof(v));
                rc = wdb_txn_put(c->e->m, t, k, strlen(k), v, (size_t)(i * 37 % 600));
            }
            if (rc == WDB_BT_OK && i % 4) {
                if (wdb_txn_commit(t) != WDB_BT_OK) _exit(9);
                ack a = { c->w, i };
                if (write(c->fd, &a, sizeof(a)) != sizeof(a)) _exit(9);
                break;
            }
            wdb_txn_abort(t);
            if (rc == WDB_BT_OK) break;
            if (rc != WDB_LOCK_TIMED_OUT || try > 100) _exit(9);
        }
    }
    return NULL;
}

/* Run the load in a child until it dies: by itself at a failpoint, or killed
 * after ms. Then repair and check. Returns the child's exit status. */
static int crash_run(const char *name, const char *failpoint, int ms, int threads, int limit) {
    int p[2];
    CHECK(pipe(p) == 0);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        env e;
        if (env_open(&e, name, 64) != 0) _exit(8);
        if (failpoint) {
            setenv("WALRUS_FAILPOINT", failpoint, 1);
            wdb_failpoint_reset();
        }
        pthread_t th[8];
        struct crasher c[8];
        for (int i = 0; i < threads; i++) {
            c[i] = (struct crasher){ &e, i, p[1], limit };
            if (pthread_create(&th[i], NULL, crash_worker, &c[i]) != 0) _exit(8);
        }
        for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
        _exit(0);
    }
    close(p[1]);
    if (ms) {
        struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
        nanosleep(&t, NULL);
        kill(pid, SIGKILL);
    }
    static char acked[8][100001];
    memset(acked, 0, sizeof(acked));
    int last = 0, count = 0;
    ack a;
    while (read(p[0], &a, sizeof(a)) == sizeof(a)) {
        acked[a.w][a.i] = 1;
        if (a.i > last) last = a.i;
        count++;
    }
    close(p[0]);
    int status;
    waitpid(pid, &status, 0);

    int losers = replay(name);
    CHECK(losers >= 0 && losers <= threads);
    env e;
    CHECK(env_open(&e, name, 256) == 0);
    CHECK(tree_ok(&e));
    int lost = 0, half = 0, undead = 0;
    for (int w = 0; w < threads; w++) {
        for (int i = 1; i <= last + 5 && i <= limit; i++) {
            char k[32];
            int have = 0;
            for (int h = 0; h < 2; h++) {
                size_t n = 0;
                pair_key(k, w, i, h ? 'b' : 'a');
                have += wdb_txn_get(e.m, NULL, k, strlen(k), NULL, 0, &n, 0) == WDB_BT_OK &&
                        n == (size_t)(i * 37 % 600);
            }
            half += have == 1;
            lost += acked[w][i] && have != 2;
            undead += i % 4 == 0 && have != 0;
        }
    }
    CHECK(lost == 0);
    CHECK(half == 0);
    CHECK(undead == 0);
    CHECK(env_close(&e) == WDB_BT_OK);
    if (ms) CHECK(count > 0);
    return status;
}

static void test_kill_at_random_moments(void) {
    char name[32];
    for (int i = 0; i < 12; i++) {
        snprintf(name, sizeof(name), "kill%d", i);
        int status = crash_run(name, NULL, 60 + (int)rnd(200), 4, 100000);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    }
}

static void test_failpoints(void) {
    static const char *const points[] = {
        "after_log_append:1", "after_log_append:2", "after_log_append:3", "after_log_append:977",
        "before_commit_sync:1", "before_commit_sync:200", "mid_split:1", "mid_split:9",
        "during_undo:1", "during_undo:2", "during_undo:101",
    };
    char name[32];
    for (size_t i = 0; i < sizeof(points) / sizeof(*points); i++) {
        for (int threads = 1; threads <= 3; threads += 2) {
            snprintf(name, sizeof(name), "point%zu-%d", i, threads);
            int status = crash_run(name, points[i], 0, threads, 3000);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == WDB_EXIT_FAILPOINT);
        }
    }
}

/* One transaction far bigger than the cache, so its pages go to the data file
 * long before it could commit. Dying then leaves pages that must be undone, and
 * the log must already have what that takes. */
static void test_big_transaction_dies(void) {
    for (int public_api = 0; public_api < 2; public_api++) {
        const char *name = public_api ? "whale/walrus" : "whale";
        char dir[256];
        snprintf(dir, sizeof(dir), "%s/whale", tmpdir);
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            char k[16], v[200] = { 0 };
            env e;
            wdb *db = NULL;
            wdb_txn *t;
            int rc = public_api ? wdb_open(dir, &(wdb_options){ .cache_pages = 64 }, &db)
                                : env_open(&e, name, 64);
            for (int i = 0; i < 2100 && rc == 0; i++) {
                if (i == 100) rc = public_api ? wdb_begin(db, &t) : wdb_txn_begin(e.m, &t);
                if (i < 100) t = NULL;
                snprintf(k, sizeof(k), "%05d", i * 7919 % 10007);
                if (rc == 0) rc = public_api ? wdb_put(db, t, k, 5, v, sizeof(v))
                                             : wdb_txn_put(e.m, t, k, 5, v, sizeof(v));
            }
            _exit(rc ? 1 : 0);
        }
        int status = -1;
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(replay(name) == 1);
        env e;
        wdb_bt_report r;
        CHECK(env_open(&e, name, 64) == 0);
        CHECK(tree_ok(&e) && wdb_bt_check(e.tree, &r) == WDB_BT_OK && r.keys == 100);
        CHECK(env_close(&e) == WDB_BT_OK);
    }
}

/* Whatever a read returns must already be durable, or a crash could take back
 * what someone has acted on. The writer stores the position its transaction
 * will have in the log. */
struct durable { env *e; atomic_int stop; int kind; int seen, errors; };

static void *read_and_check(void *arg) {
    struct durable *d = arg;
    uint64_t v, last = 0;
    while (!atomic_load(&d->stop)) {
        int rc;
        v = 0;
        if (d->kind < 2) {
            rc = wdb_txn_get(d->e->m, NULL, "k", 1, &v, sizeof(v), NULL, d->kind);
        } else {
            wdb_txn_cursor *c;
            const void *k, *val;
            size_t kn, vn;
            rc = wdb_txn_scan(d->e->m, NULL, NULL, 0, NULL, 0, &c);
            if (rc == WDB_BT_OK) {
                rc = wdb_txn_cursor_next(c, &k, &kn, &val, &vn);
                if (rc == WDB_BT_OK) memcpy(&v, val, sizeof(v));
                wdb_txn_cursor_close(c);
            }
        }
        if (rc == WDB_LOCK_TIMED_OUT) continue;
        if (rc != WDB_BT_OK || !wdb_log_is_durable(d->e->log, v)) d->errors++;
        d->seen += v != last;
        last = v;
    }
    return NULL;
}

static void test_reads_are_durable(void) {
    env e;
    CHECK(env_open(&e, "durable", 64) == 0);
    uint64_t v = wdb_log_end(e.log);
    CHECK(wdb_txn_put(e.m, NULL, "k", 1, &v, sizeof(v)) == WDB_BT_OK);
    pthread_t th[3];
    static struct durable d[3];
    for (int i = 0; i < 3; i++) {
        d[i].e = &e;
        d[i].kind = i;
        CHECK(pthread_create(&th[i], NULL, read_and_check, &d[i]) == 0);
    }
    int ok = 1;
    for (int i = 0; i < 300; i++) {
        v = wdb_log_end(e.log);
        ok &= wdb_txn_put(e.m, NULL, "k", 1, &v, sizeof(v)) == WDB_BT_OK;
    }
    CHECK(ok);
    for (int i = 0; i < 3; i++) atomic_store(&d[i].stop, 1);
    for (int i = 0; i < 3; i++) {
        pthread_join(th[i], NULL);
        CHECK(d[i].errors == 0 && d[i].seen > 1);
    }
    CHECK(env_close(&e) == WDB_BT_OK);
}

/* Unique ids matter: replay tells transactions apart by them. */
static void test_ids_are_not_reused(void) {
    uint64_t last = 0;
    int ok = 1;
    for (int i = 0; i < 5; i++) {
        env e;
        unsigned char buf[WDB_LOGREC_MAX];
        wdb_logrec rec;
        CHECK(env_open(&e, "ids", 64) == 0);
        for (int j = 0; j < 20; j++) {
            uint64_t lsn = wdb_log_end(e.log);
            CHECK(put(&e, NULL, "k", 10) == WDB_BT_OK);
            CHECK(wdb_log_read(e.log, lsn, buf, &rec) == WDB_LOG_OK && rec.type == WDB_LOG_BEGIN);
            ok &= rec.txn_id > last;
            last = rec.txn_id;
        }
        CHECK(env_close(&e) == WDB_BT_OK);
    }
    CHECK(ok);
}

int main(int argc, char **argv) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    if (argc > 1) rng = (uint32_t)atoi(argv[1]) * 2654435761u + 1; /* another random run */
    RUN(test_abort_restores_every_byte);
    RUN(test_abort_leaves_others_alone);
    RUN(test_failed_put_changes_nothing);
    RUN(test_scan_waits_for_the_log);
    RUN(test_log_rebuilds_the_pages);
    RUN(test_kill_at_random_moments);
    RUN(test_failpoints);
    RUN(test_big_transaction_dies);
    RUN(test_reads_are_durable);
    RUN(test_ids_are_not_reused);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_txn");
}
