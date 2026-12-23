#include "recovery.h"

#include <stdlib.h>
#include <string.h>

#include "../common/failpoint.h"

/* Apply the "after" side of an UPDATE or CLR. */
static int apply_record(const wdb_logrec *rec, wdb_patch_fn apply, void *target, int flags) {
    wdb_patch patches[WDB_LOGREC_MAX_RANGES];
    wdb_logrange r;
    size_t n = 0;
    for (size_t pos = 0; wdb_logrec_next(rec, &pos, &r);) {
        if (n == WDB_LOGREC_MAX_RANGES) return WDB_LOG_CORRUPT;
        patches[n++] = (wdb_patch){ r.off, r.len, r.after };
    }
    return apply(target, rec->page, patches, n, rec->lsn, flags);
}

int wdb_undo_step(wdb_log *log, wdb_undo *u, wdb_patch_fn apply, void *target) {
    unsigned char buf[WDB_LOGREC_MAX], ranges[WDB_LOGREC_MAX];
    wdb_logrec rec, clr;
    int rc = wdb_log_read(log, u->next_lsn, buf, &rec);
    if (rc != WDB_LOG_OK) return rc;
    if (rec.type != WDB_LOG_UPDATE) {
        /* A CLR: what it undid, and everything after that, is done with. */
        u->next_lsn = rec.type == WDB_LOG_CLR ? rec.undo_next_lsn : rec.prev_lsn;
        return WDB_LOG_OK;
    }
    (void)wdb_log_reserve(log); /* keep what is in memory small */
    wdb_logrec_compensate(&rec, &clr, ranges);
    clr.prev_lsn = u->last_lsn;
    u->last_lsn = wdb_log_append(log, &clr);
    u->next_lsn = clr.undo_next_lsn;
    WDB_FAILPOINT("during_undo");
    return apply_record(&clr, apply, target, 0);
}

/* ---------- recovery ---------- */

typedef struct {
    wdb_undo *losers; /* transactions not known to have finished */
    size_t nlosers, cap;
    wdb_dirty_page *dirty; /* the checkpoint's table, by page number */
    size_t ndirty;
    uint64_t checkpoint_lsn;
    uint64_t redo_lsn; /* oldest change that may be missing in the data file */
} analysis;

static int grow(analysis *a) {
    if (a->nlosers < a->cap) return WDB_LOG_OK;
    size_t cap = a->cap ? 2 * a->cap : 64;
    wdb_undo *p = realloc(a->losers, cap * sizeof(*p));
    if (!p) return WDB_LOG_NOMEM;
    a->losers = p;
    a->cap = cap;
    return WDB_LOG_OK;
}

/* Transaction id has a record at lsn; it is over if finished is set. */
static int note_txn(analysis *a, uint64_t id, uint64_t lsn, int finished) {
    size_t i = a->nlosers; /* most likely one of the newest */
    while (i > 0 && a->losers[i - 1].txn_id != id) i--;
    if (i > 0) {
        if (finished) a->losers[i - 1] = a->losers[--a->nlosers];
        else a->losers[i - 1].last_lsn = lsn;
        return WDB_LOG_OK;
    }
    if (finished) return WDB_LOG_OK;
    int rc = grow(a);
    if (rc == WDB_LOG_OK) a->losers[a->nlosers++] = (wdb_undo){ id, lsn, 0 };
    return rc;
}

static int note_dirty(analysis *a, const wdb_logrec *rec) {
    wdb_dirty_page *p = realloc(a->dirty, (a->ndirty + rec->nranges) * sizeof(*p));
    if (!p) return WDB_LOG_NOMEM;
    a->dirty = p;
    for (unsigned i = 0; i < rec->nranges; i++) {
        const unsigned char *e = rec->ranges + (size_t)i * WDB_LOGREC_PAGE_ENTRY;
        p[a->ndirty] = (wdb_dirty_page){ wdb_get32(e, 0), wdb_get64(e, 4) };
        if (p[a->ndirty].rec_lsn < a->redo_lsn) a->redo_lsn = p[a->ndirty].rec_lsn;
        a->ndirty++;
    }
    return WDB_LOG_OK;
}

static int by_page(const void *x, const void *y) {
    wdb_pgno a = ((const wdb_dirty_page *)x)->pgno, b = ((const wdb_dirty_page *)y)->pgno;
    return a < b ? -1 : a > b;
}

static int analyze(analysis *a, wdb_log *log) {
    wdb_log_scan *s;
    wdb_logrec rec;
    int rc = wdb_log_scan_open(log, a->checkpoint_lsn, &s);
    if (rc != WDB_LOG_OK) return rc;
    /* If the log was emptied at the checkpoint, there were no tables to write.
     * Later checkpoints that got as far as the log but not the file header do not
     * count: this one is still the starting point. */
    int in_tables = 0;
    while ((rc = wdb_log_scan_next(s, &rec)) == WDB_LOG_OK) {
        switch (rec.type) {
        case WDB_LOG_CHECKPOINT_BEGIN: in_tables = rec.lsn == a->checkpoint_lsn; break;
        case WDB_LOG_CHECKPOINT_END: in_tables = 0; break;
        case WDB_LOG_CHECKPOINT_TXNS:
            /* These come right after BEGIN, so nothing newer has been seen. */
            for (unsigned i = 0; in_tables && rc == WDB_LOG_OK && i < rec.nranges; i++) {
                const unsigned char *e = rec.ranges + (size_t)i * WDB_LOGREC_TXN_ENTRY;
                rc = note_txn(a, wdb_get64(e, 0), wdb_get64(e, 8), 0);
            }
            break;
        case WDB_LOG_CHECKPOINT_PAGES:
            if (in_tables) rc = note_dirty(a, &rec);
            break;
        default:
            rc = note_txn(a, rec.txn_id, rec.lsn,
                          rec.type == WDB_LOG_COMMIT || rec.type == WDB_LOG_END);
        }
        if (rc != WDB_LOG_OK) break;
    }
    wdb_log_scan_close(s);
    if (a->ndirty) qsort(a->dirty, a->ndirty, sizeof(*a->dirty), by_page);
    return rc == WDB_LOG_EOF ? WDB_LOG_OK : rc;
}

/* Could the page on disk lack this change? Not if the page was clean at the
 * checkpoint and the change is older. page_lsn would tell as well, but this
 * saves reading the page. */
static int may_be_missing(const analysis *a, const wdb_logrec *rec) {
    if (rec->lsn >= a->checkpoint_lsn) return 1;
    wdb_dirty_page key = { rec->page, 0 };
    const wdb_dirty_page *d =
        a->ndirty ? bsearch(&key, a->dirty, a->ndirty, sizeof(key), by_page) : NULL;
    return d && rec->lsn >= d->rec_lsn;
}

static int patch_pool(void *bp, wdb_pgno pgno, const wdb_patch *patches, size_t n, uint64_t lsn,
                      int flags) {
    return wdb_bp_patch(bp, pgno, patches, n, lsn, flags);
}

static int redo(const analysis *a, wdb_bufpool *bp, wdb_log *log, wdb_recovery_info *info) {
    wdb_log_scan *s;
    wdb_logrec rec;
    int rc = wdb_log_scan_open(log, a->redo_lsn, &s);
    if (rc != WDB_LOG_OK) return rc;
    while ((rc = wdb_log_scan_next(s, &rec)) == WDB_LOG_OK) {
        if (rec.type != WDB_LOG_UPDATE && rec.type != WDB_LOG_CLR) continue;
        if (rec.page != 0) {
            if (!may_be_missing(a, &rec)) continue;
            /* The header may already be from a later time, after a rollback gave
             * this page back. If the page came into use again after that, the log
             * has all of its contents again too. */
            if (rec.page >= wdb_bp_page_count(bp)) continue;
        }
        int whole = wdb_logrec_is_whole(&rec) ? WDB_PATCH_WHOLE : 0;
        rc = apply_record(&rec, patch_pool, bp, WDB_PATCH_REDO | whole);
        if (rc == WDB_BP_NOT_NEEDED) continue;
        if (rc != WDB_LOG_OK) break;
        info->redone++;
        WDB_FAILPOINT("during_redo");
    }
    wdb_log_scan_close(s);
    return rc == WDB_LOG_EOF ? WDB_LOG_OK : rc;
}

/* Roll back all losers together, always taking the newest record next, so that
 * changes are undone in exactly the opposite order they were made in. */
static int undo_losers(analysis *a, wdb_bufpool *bp, wdb_log *log, wdb_recovery_info *info) {
    for (size_t i = 0; i < a->nlosers; i++) a->losers[i].next_lsn = a->losers[i].last_lsn;
    while (a->nlosers > 0) {
        size_t newest = 0;
        for (size_t i = 1; i < a->nlosers; i++)
            if (a->losers[i].next_lsn > a->losers[newest].next_lsn) newest = i;
        wdb_undo *u = &a->losers[newest];
        uint64_t last = u->last_lsn;
        int rc = wdb_undo_step(log, u, patch_pool, bp);
        if (rc != WDB_LOG_OK) return rc;
        info->undone += u->last_lsn != last;
        if (u->next_lsn == 0) {
            wdb_log_append(log, &(wdb_logrec){ .type = WDB_LOG_END, .txn_id = u->txn_id,
                                               .prev_lsn = u->last_lsn });
            *u = a->losers[--a->nlosers];
        }
    }
    return WDB_LOG_OK;
}

int wdb_recover(wdb_bufpool *bp, wdb_log *log, uint64_t checkpoint_lsn, wdb_recovery_info *out) {
    memset(out, 0, sizeof(*out));
    analysis a = { 0 };
    a.checkpoint_lsn = checkpoint_lsn ? checkpoint_lsn : wdb_log_base(log);
    a.redo_lsn = a.checkpoint_lsn;
    int rc = analyze(&a, log);
    if (rc == WDB_LOG_OK) {
        out->log_bytes = wdb_log_end(log) - a.redo_lsn;
        out->rolled_back = a.nlosers;
        rc = redo(&a, bp, log, out);
    }
    if (rc == WDB_LOG_OK) rc = undo_losers(&a, bp, log, out);
    if (rc == WDB_LOG_OK) rc = wdb_log_flush_all(log);
    if (rc == WDB_LOG_OK) rc = wdb_bp_flush_all(bp);
    if (rc == WDB_BP_OK) rc = wdb_bp_set_checkpoint(bp, wdb_log_end(log));
    if (rc == WDB_BP_OK) rc = wdb_log_reset(log);
    free(a.losers);
    free(a.dirty);
    return rc;
}
