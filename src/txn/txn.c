#include "txn.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../common/failpoint.h"

struct wdb_txnmgr {
    wdb_btree *tree;
    wdb_log *log;
    wdb_lockmgr *locks;
    unsigned lock_timeout_ms;
    pthread_mutex_t checkpoint_mu; /* one checkpoint at a time; taken first */

    pthread_mutex_t mu; /* guards the list */
    wdb_txn *open;      /* transactions from wdb_txn_begin */

    atomic_uint_fast64_t next_id;
    atomic_uint_fast64_t commits;
    /* Transactions with changes and no COMMIT record yet. Goes up only while
     * the tree is locked exclusively. */
    atomic_uint writers;
};

struct wdb_txn {
    wdb_txnmgr *m;
    uint64_t id;
    uint64_t last_lsn; /* newest log record, 0 before the first change */
    wdb_locker locker;
    wdb_txn *prev, *next; /* in m->open */
};

/* ---------- waiting ---------- */

typedef enum { WANT_NOTHING, WANT_LOCK, WANT_LOG } want_kind;

/* One operation, as the tree's hooks see it. When a hook answers WDB_BT_WAIT it
 * leaves here what to wait for. */
typedef struct {
    wdb_txn *t;
    int own_txn;     /* this operation is a transaction of its own */
    wdb_lock_id key; /* not used by scans */

    want_kind want;
    wdb_lock_id want_id;
    wdb_lock_mode want_mode;
    uint64_t want_lsn;
    struct timespec deadline;
    int deadline_set;
} op;

static int want_lock(op *o, const wdb_lock_id *id, wdb_lock_mode mode) {
    o->want = WANT_LOCK;
    o->want_id = *id;
    o->want_mode = mode;
    return WDB_BT_WAIT;
}

/* Wait for what the last attempt lacked. The time limit covers the whole
 * operation, however many waits it takes. */
static int wait_for(op *o) {
    wdb_txnmgr *m = o->t->m;
    if (o->want == WANT_LOG) return wdb_log_flush(m->log, o->want_lsn);
    if (!o->deadline_set) {
        clock_gettime(CLOCK_MONOTONIC, &o->deadline);
        o->deadline.tv_sec += m->lock_timeout_ms / 1000;
        o->deadline.tv_nsec += (long)(m->lock_timeout_ms % 1000) * 1000000;
        if (o->deadline.tv_nsec >= 1000000000) {
            o->deadline.tv_sec++;
            o->deadline.tv_nsec -= 1000000000;
        }
        o->deadline_set = 1;
    }
    return wdb_lock_wait(m->locks, &o->t->locker, &o->want_id, o->want_mode, &o->deadline);
}

/* ---------- hooks: called by the tree while it is locked ---------- */

static int try_lock(op *o, const wdb_lock_id *id, wdb_lock_mode mode) {
    int rc = wdb_lock_try(o->t->m->locks, &o->t->locker, id, mode);
    return rc == WDB_LOCK_HELD ? want_lock(o, id, mode) : rc;
}

/* Before reading a key: a shared lock on it. A read that is a transaction of its
 * own ends right away, so it only has to know that there is no exclusive lock:
 * whoever changed the key keeps one until the change is durable, and nobody can
 * change it now because the tree is locked. */
static int claim_read(void *ctx, wdb_pgno pgno, uint64_t page_lsn) {
    op *o = ctx;
    (void)pgno;
    (void)page_lsn;
    if (!o->own_txn) return try_lock(o, &o->key, WDB_LOCK_S);
    return wdb_lock_is_exclusive(o->t->m->locks, &o->t->locker, &o->key)
               ? want_lock(o, &o->key, WDB_LOCK_S)
               : WDB_BT_OK;
}

/* Before copying a leaf in a scan: it must have no uncommitted changes of
 * others, which a page lock tells, and no committed ones that are not durable
 * yet, which its LSN tells. */
static int claim_scan(void *ctx, wdb_pgno pgno, uint64_t page_lsn) {
    op *o = ctx;
    wdb_txnmgr *m = o->t->m;
    wdb_lock_id id;
    wdb_lock_id_page(&id, pgno);
    if (!o->own_txn) {
        int rc = try_lock(o, &id, WDB_LOCK_S);
        if (rc != WDB_BT_OK || wdb_lock_owns(m->locks, &o->t->locker, &id)) return rc;
    } else if (wdb_lock_is_exclusive(m->locks, &o->t->locker, &id)) {
        return want_lock(o, &id, WDB_LOCK_S);
    }
    if (wdb_log_is_durable(m->log, page_lsn)) return WDB_BT_OK;
    o->want = WANT_LOG;
    o->want_lsn = page_lsn;
    return WDB_BT_WAIT;
}

/* Before changing a page, or reading one that will be changed. The first page
 * asked about is the leaf, so this takes the leaf's lock, then the key's, then
 * those of the other pages. */
static int claim_write(void *ctx, wdb_pgno pgno, uint64_t page_lsn) {
    op *o = ctx;
    (void)page_lsn;
    wdb_lock_id id;
    wdb_lock_id_page(&id, pgno);
    int rc = try_lock(o, &id, WDB_LOCK_X);
    return rc == WDB_BT_OK ? try_lock(o, &o->key, WDB_LOCK_X) : rc;
}

static uint64_t append(wdb_txn *t, wdb_logrec *rec) {
    rec->txn_id = t->id;
    rec->prev_lsn = t->last_lsn;
    return t->last_lsn = wdb_log_append(t->m->log, rec);
}

static uint64_t log_change(void *ctx, wdb_pgno pgno, const unsigned char *before,
                           const unsigned char *after, int fresh) {
    wdb_txn *t = ((op *)ctx)->t;
    if (t->last_lsn == 0) {
        atomic_fetch_add(&t->m->writers, 1);
        append(t, &(wdb_logrec){ .type = WDB_LOG_BEGIN });
    }
    unsigned char ranges[WDB_LOGREC_MAX];
    wdb_logrec rec = { .type = WDB_LOG_UPDATE, .page = pgno };
    wdb_logrec_diff(&rec, before, after, fresh, ranges);
    return append(t, &rec);
}

/* ---------- begin, commit, abort ---------- */

static void txn_init(wdb_txnmgr *m, wdb_txn *t) {
    memset(t, 0, sizeof(*t));
    t->m = m;
    t->id = atomic_fetch_add(&m->next_id, 1);
}

int wdb_txn_begin(wdb_txnmgr *m, wdb_txn **out) {
    *out = NULL;
    if (wdb_log_stopped(m->log)) return WDB_LOG_IO;
    wdb_txn *t = malloc(sizeof(*t));
    if (!t) return WDB_BP_NOMEM;
    txn_init(m, t);
    pthread_mutex_lock(&m->mu);
    t->next = m->open;
    if (t->next) t->next->prev = t;
    m->open = t;
    pthread_mutex_unlock(&m->mu);
    *out = t;
    return WDB_BT_OK;
}

static void txn_free(wdb_txn *t) {
    wdb_txnmgr *m = t->m;
    pthread_mutex_lock(&m->mu);
    if (t->prev) t->prev->next = t->next;
    else m->open = t->next;
    if (t->next) t->next->prev = t->prev;
    pthread_mutex_unlock(&m->mu);
    free(t);
}

static int commit(wdb_txn *t) {
    wdb_txnmgr *m = t->m;
    int rc = WDB_BT_OK;
    if (t->last_lsn) {
        uint64_t lsn = append(t, &(wdb_logrec){ .type = WDB_LOG_COMMIT });
        atomic_fetch_sub(&m->writers, 1);
        /* It can no longer roll back, so others may change its pages. If they
         * commit, their records come later in the log: they cannot be durable
         * without this one. */
        wdb_unlock_pages(m->locks, &t->locker);
        WDB_FAILPOINT("before_commit_sync");
        rc = wdb_log_flush(m->log, lsn);
        if (rc == WDB_LOG_OK) atomic_fetch_add(&m->commits, 1);
    }
    wdb_unlock_all(m->locks, &t->locker);
    return rc;
}

/* Undo t's changes, newest first. Each undone change is logged too (a CLR), so
 * the log always tells the whole history of every page. */
static int undo(wdb_txn *t) {
    wdb_txnmgr *m = t->m;
    unsigned char buf[WDB_LOGREC_MAX], ranges[WDB_LOGREC_MAX];
    for (uint64_t lsn = t->last_lsn; lsn != 0;) {
        wdb_logrec rec;
        int rc = wdb_log_read(m->log, lsn, buf, &rec);
        if (rc != WDB_LOG_OK) return rc;
        lsn = rec.prev_lsn;
        if (rec.type != WDB_LOG_UPDATE) continue;
        (void)wdb_log_reserve(m->log); /* keep what is in memory small */
        wdb_logrec clr;
        wdb_logrec_compensate(&rec, &clr, ranges);
        uint64_t clr_lsn = append(t, &clr);
        WDB_FAILPOINT("during_undo");
        wdb_logrange r;
        for (size_t pos = 0; wdb_logrec_next(&clr, &pos, &r);) {
            rc = wdb_bt_patch(m->tree, clr.page, r.off, r.after, r.len, clr_lsn);
            if (rc != WDB_BT_OK) return rc;
        }
    }
    return WDB_BT_OK;
}

static void rollback(wdb_txn *t) {
    wdb_txnmgr *m = t->m;
    if (t->last_lsn) {
        /* The tree is not sound in the middle of undoing a split, so nobody may
         * look at it. */
        wdb_bt_lock(m->tree, 1);
        append(t, &(wdb_logrec){ .type = WDB_LOG_ABORT });
        if (undo(t) == WDB_BT_OK) append(t, &(wdb_logrec){ .type = WDB_LOG_END });
        else wdb_log_stop(m->log); /* the pages in memory are no good any more */
        atomic_fetch_sub(&m->writers, 1);
        wdb_bt_unlock(m->tree);
    }
    wdb_unlock_all(m->locks, &t->locker);
}

int wdb_txn_commit(wdb_txn *t) {
    int rc = commit(t);
    txn_free(t);
    return rc;
}

void wdb_txn_abort(wdb_txn *t) {
    rollback(t);
    txn_free(t);
}

wdb_txnmgr *wdb_txn_manager(const wdb_txn *t) { return t->m; }

/* ---------- the manager ---------- */

int wdb_txnmgr_create(wdb_btree *tree, wdb_log *log, unsigned lock_timeout_ms, wdb_txnmgr **out) {
    *out = NULL;
    wdb_txnmgr *m = calloc(1, sizeof(*m));
    wdb_lockmgr *locks = wdb_lockmgr_create();
    if (!m || !locks) {
        free(m);
        wdb_lockmgr_destroy(locks);
        return WDB_BP_NOMEM;
    }
    m->tree = tree;
    m->log = log;
    m->locks = locks;
    m->lock_timeout_ms = lock_timeout_ms;
    pthread_mutex_init(&m->checkpoint_mu, NULL);
    pthread_mutex_init(&m->mu, NULL);
    /* Every transaction that uses its id also moves the log on by more than one
     * byte, so starting from the end of the log never repeats an id. */
    atomic_store(&m->next_id, wdb_log_end(log));
    *out = m;
    return WDB_BT_OK;
}

void wdb_txnmgr_abort_all(wdb_txnmgr *m) {
    while (m->open) wdb_txn_abort(m->open);
}

void wdb_txnmgr_destroy(wdb_txnmgr *m) {
    if (!m) return;
    while (m->open) {
        wdb_unlock_all(m->locks, &m->open->locker);
        txn_free(m->open);
    }
    wdb_lockmgr_destroy(m->locks);
    pthread_mutex_destroy(&m->mu);
    pthread_mutex_destroy(&m->checkpoint_mu);
    free(m);
}

int wdb_txnmgr_checkpoint(wdb_txnmgr *m) {
    pthread_mutex_lock(&m->checkpoint_mu);
    wdb_bt_lock(m->tree, 0); /* no changes meanwhile, and so no new writers */
    int rc = wdb_log_flush_all(m->log);
    if (rc == WDB_LOG_OK) rc = wdb_bt_flush(m->tree);
    if (rc == WDB_BT_OK && atomic_load(&m->writers) == 0) {
        /* The log still has to be whole: a writer may have committed since the
         * flush above. */
        rc = wdb_log_flush_all(m->log);
        if (rc == WDB_LOG_OK) rc = wdb_bt_set_checkpoint(m->tree, wdb_log_end(m->log));
        if (rc == WDB_BT_OK) rc = wdb_log_reset(m->log);
    }
    wdb_bt_unlock(m->tree);
    pthread_mutex_unlock(&m->checkpoint_mu);
    return rc;
}

uint64_t wdb_txnmgr_commits(wdb_txnmgr *m) { return atomic_load(&m->commits); }

/* ---------- operations ---------- */

/* Set up an operation, in t or in the transaction own. */
static int start(op *o, wdb_txnmgr *m, wdb_txn *t, wdb_txn *own, const void *key, size_t klen) {
    if (!key || klen == 0) return WDB_DISK_INVAL;
    if (klen > WDB_MAX_KEY) return WDB_BT_TOO_LARGE;
    if (wdb_log_stopped(m->log)) return WDB_LOG_IO;
    o->own_txn = t == NULL;
    o->deadline_set = 0;
    if (!t) txn_init(m, own);
    o->t = t ? t : own;
    wdb_lock_id_key(&o->key, key, klen);
    return WDB_BT_OK;
}

/* An operation in its own transaction ends with it. */
static int finish(op *o, int rc) {
    if (!o->own_txn) return rc;
    int end_rc = commit(o->t); /* a failed operation changed nothing */
    return rc == WDB_BT_OK ? end_rc : rc;
}

int wdb_txn_get(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
                size_t *vlen, int for_update) {
    op o;
    wdb_txn own;
    int rc = start(&o, m, t, &own, key, klen);
    if (rc != WDB_BT_OK) return rc;
    wdb_bt_hooks h = { &o, for_update ? claim_write : claim_read, NULL };
    do rc = wdb_bt_get(m->tree, &h, key, klen, val, cap, vlen);
    while (rc == WDB_BT_WAIT && (rc = wait_for(&o)) == WDB_LOCK_OK);
    return finish(&o, rc);
}

int wdb_txn_put(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen, const void *val,
                size_t vlen) {
    op o;
    wdb_txn own;
    int rc = start(&o, m, t, &own, key, klen);
    if (rc != WDB_BT_OK) return rc;
    wdb_bt_hooks h = { &o, claim_write, log_change };
    rc = wdb_log_reserve(m->log);
    if (rc == WDB_LOG_OK) {
        do rc = wdb_bt_put(m->tree, &h, key, klen, val, vlen);
        while (rc == WDB_BT_WAIT && (rc = wait_for(&o)) == WDB_LOCK_OK);
    }
    return finish(&o, rc);
}

int wdb_txn_delete(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen) {
    op o;
    wdb_txn own;
    int rc = start(&o, m, t, &own, key, klen);
    if (rc != WDB_BT_OK) return rc;
    wdb_bt_hooks h = { &o, claim_write, log_change };
    rc = wdb_log_reserve(m->log);
    if (rc == WDB_LOG_OK) {
        do rc = wdb_bt_delete(m->tree, &h, key, klen);
        while (rc == WDB_BT_WAIT && (rc = wait_for(&o)) == WDB_LOCK_OK);
    }
    return finish(&o, rc);
}

/* ---------- scans ---------- */

struct wdb_txn_cursor {
    op o;
    wdb_txn own; /* for a scan outside a transaction; never makes changes */
    wdb_bt_hooks h;
    wdb_cursor *c;
};

/* Outside a transaction a lock is only waited for, not kept. */
static void after_step(wdb_txn_cursor *c) {
    if (c->o.own_txn) wdb_unlock_all(c->own.m->locks, &c->own.locker);
    c->o.deadline_set = 0;
}

int wdb_txn_scan(wdb_txnmgr *m, wdb_txn *t, const void *lo, size_t lolen, const void *hi,
                 size_t hilen, wdb_txn_cursor **out) {
    *out = NULL;
    if (wdb_log_stopped(m->log)) return WDB_LOG_IO;
    wdb_txn_cursor *c = calloc(1, sizeof(*c));
    if (!c) return WDB_BP_NOMEM;
    if (!t) txn_init(m, &c->own);
    c->o.own_txn = t == NULL;
    c->o.t = t ? t : &c->own;
    c->h = (wdb_bt_hooks){ &c->o, claim_scan, NULL };
    int rc;
    do rc = wdb_bt_scan(m->tree, &c->h, lo, lolen, hi, hilen, &c->c);
    while (rc == WDB_BT_WAIT && (rc = wait_for(&c->o)) == WDB_LOCK_OK);
    after_step(c);
    if (rc != WDB_BT_OK) {
        free(c);
        return rc;
    }
    *out = c;
    return WDB_BT_OK;
}

int wdb_txn_cursor_next(wdb_txn_cursor *c, const void **key, size_t *klen, const void **val,
                        size_t *vlen) {
    int rc = wdb_cursor_next(c->c, key, klen, val, vlen);
    if (rc != WDB_BT_WAIT) return rc;
    while (rc == WDB_BT_WAIT && (rc = wait_for(&c->o)) == WDB_LOCK_OK)
        rc = wdb_cursor_next(c->c, key, klen, val, vlen);
    after_step(c);
    return rc;
}

void wdb_txn_cursor_close(wdb_txn_cursor *c) {
    if (!c) return;
    wdb_cursor_close(c->c);
    free(c);
}
