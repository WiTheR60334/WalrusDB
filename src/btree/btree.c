#include "btree.h"

#include <stdlib.h>
#include <string.h>

#include "../common/failpoint.h"
#include "btree_internal.h"

#define SCRATCH_PAGES 3

/* Locking: a thread holding the tree lock, shared or exclusive, may read any
 * page without latching it, because page bytes only change under the exclusive
 * lock. Changing a page also takes its exclusive latch, because the buffer pool
 * may be copying that page out in a flush. */

struct wdb_cursor {
    wdb_btree *t;
    const wdb_bt_hooks *h;
    unsigned next; /* next entry to return from leaf */
    int has_hi;
    size_t hilen;
    unsigned char hi[WDB_MAX_KEY];
    unsigned char leaf[WDB_PAGE_SIZE]; /* private copy of the current leaf */
};

/* ---------- open / close ---------- */

int wdb_bt_open(wdb_bufpool *bp, wdb_btree **out) {
    *out = NULL;
    wdb_btree *t = calloc(1, sizeof(*t));
    if (!t) return WDB_BP_NOMEM;
    t->scratch = malloc(SCRATCH_PAGES * WDB_PAGE_SIZE);
    if (!t->scratch) {
        free(t);
        return WDB_BP_NOMEM;
    }
    t->bp = bp;
    t->root = wdb_bp_root(bp);
    t->height = wdb_bp_tree_height(bp);
    int rc = WDB_BT_OK;
    if (t->root == WDB_PGNO_NONE) {
        wdb_page *pg;
        rc = wdb_bp_new(bp, &pg);
        if (rc == WDB_BP_OK) {
            wdb_page_wlock(pg);
            wdb_node_init(wdb_page_data(pg), WDB_PAGE_LEAF, WDB_PGNO_NONE);
            wdb_page_wunlock(pg);
            t->root = wdb_page_no(pg);
            t->height = 1;
            wdb_bp_set_tree(bp, t->root, t->height);
            wdb_bp_unpin(bp, pg, 1);
        }
    } else if (t->height < 1 || t->height > WDB_MAX_HEIGHT) {
        rc = WDB_DISK_CORRUPT;
    }
    if (rc != WDB_BT_OK) {
        free(t->scratch);
        free(t);
        return rc;
    }
    pthread_rwlock_init(&t->lock, NULL);
    *out = t;
    return WDB_BT_OK;
}

void wdb_bt_close(wdb_btree *t) {
    if (!t) return;
    pthread_rwlock_destroy(&t->lock);
    free(t->scratch);
    free(t);
}

void wdb_bt_lock(wdb_btree *t, int exclusive) {
    if (exclusive) pthread_rwlock_wrlock(&t->lock);
    else pthread_rwlock_rdlock(&t->lock);
}

void wdb_bt_unlock(wdb_btree *t) { pthread_rwlock_unlock(&t->lock); }

int wdb_bt_flush(wdb_btree *t) { return wdb_bp_flush_all(t->bp); }

int wdb_bt_set_checkpoint(wdb_btree *t, uint64_t lsn) { return wdb_bp_set_checkpoint(t->bp, lsn); }

/* ---------- changing pages ---------- */

/* The header changed underneath us: catch up. Pages that are no longer part of
 * the file must leave the cache, or they would be written past its end. */
static int header_replaced(wdb_btree *t, const unsigned char *old, const unsigned char *new) {
    wdb_bp_set_header(t->bp, new);
    t->root = wdb_get32(new, WDB_HDR_ROOT_PAGE);
    t->height = wdb_get32(new, WDB_HDR_TREE_HEIGHT);
    int rc = WDB_BT_OK;
    wdb_pgno end = wdb_get32(old, WDB_HDR_PAGE_COUNT);
    for (wdb_pgno p = wdb_get32(new, WDB_HDR_PAGE_COUNT); p < end; p++) {
        int r = wdb_bp_discard(t->bp, p);
        if (rc == WDB_BT_OK) rc = r;
    }
    return rc;
}

int wdb_bt_patch(wdb_btree *t, wdb_pgno pgno, unsigned off, const void *bytes, unsigned len,
                 uint64_t lsn) {
    if (off > WDB_PAGE_SIZE || len > WDB_PAGE_SIZE - off) return WDB_DISK_INVAL;
    if (pgno == 0) {
        unsigned char old[WDB_PAGE_SIZE], new[WDB_PAGE_SIZE];
        wdb_bp_get_header(t->bp, old);
        memcpy(new, old, WDB_PAGE_SIZE);
        memcpy(new + off, bytes, len);
        wdb_put64(new, WDB_HDR_LSN, lsn);
        return header_replaced(t, old, new);
    }
    wdb_page *pg;
    int rc = wdb_bp_fetch(t->bp, pgno, &pg);
    if (rc != WDB_BP_OK) return rc;
    wdb_page_wlock(pg);
    memcpy(wdb_page_data(pg) + off, bytes, len);
    wdb_put64(wdb_page_data(pg), WDB_PG_LSN, lsn);
    wdb_page_wunlock(pg);
    return wdb_bp_unpin(t->bp, pg, 1);
}

static int claim(const wdb_bt_hooks *h, wdb_pgno pgno, uint64_t page_lsn) {
    return h ? h->claim(h->ctx, pgno, page_lsn) : WDB_BT_OK;
}

static int claim_page(const wdb_bt_hooks *h, wdb_page *pg) {
    return claim(h, wdb_page_no(pg), wdb_get64(wdb_page_data(pg), WDB_PG_LSN));
}

/* Replace a pinned page's contents, log record first. */
static void change_page(const wdb_bt_hooks *h, wdb_page *pg, const unsigned char *before,
                        unsigned char *after, int fresh) {
    if (h) wdb_put64(after, WDB_PG_LSN, h->log(h->ctx, wdb_page_no(pg), before, after, fresh));
    wdb_page_wlock(pg);
    memcpy(wdb_page_data(pg), after, WDB_PAGE_SIZE);
    wdb_page_wunlock(pg);
}

/* ---------- finding pages (call with the tree lock held) ---------- */

static int check_key(const void *key, size_t klen) {
    if (!key || klen == 0) return WDB_DISK_INVAL;
    return klen > WDB_MAX_KEY ? WDB_BT_TOO_LARGE : WDB_BT_OK;
}

/* Pin a page and make sure it is the kind of node this level should have. */
static int fetch_node(wdb_btree *t, wdb_pgno pgno, uint8_t type, wdb_page **out) {
    int rc = wdb_bp_fetch(t->bp, pgno, out);
    if (rc != WDB_BP_OK) return rc;
    if (wdb_page_type(wdb_page_data(*out)) == type) return WDB_BT_OK;
    wdb_bp_unpin(t->bp, *out, 0);
    *out = NULL;
    return WDB_DISK_CORRUPT;
}

static uint8_t type_at(const wdb_btree *t, uint32_t level) {
    return level + 1 == t->height ? WDB_PAGE_LEAF : WDB_PAGE_INTERNAL;
}

/* Pin the leaf that covers key (NULL = the first leaf). Holds one pin at a
 * time on the way down. */
static int find_leaf(wdb_btree *t, const void *key, size_t klen, wdb_page **out) {
    wdb_pgno pgno = t->root;
    for (uint32_t level = 0;; level++) {
        int rc = fetch_node(t, pgno, type_at(t, level), out);
        if (rc != WDB_BT_OK || level + 1 == t->height) return rc;
        const unsigned char *page = wdb_page_data(*out);
        pgno = wdb_node_child(page, key ? wdb_node_child_for(page, key, klen) : 0);
        wdb_bp_unpin(t->bp, *out, 0);
    }
}

/* ---------- get / delete ---------- */

int wdb_bt_get(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen, void *val,
               size_t cap, size_t *vlen) {
    int rc = check_key(key, klen);
    if (rc != WDB_BT_OK) return rc;
    pthread_rwlock_rdlock(&t->lock);
    wdb_page *leaf;
    rc = find_leaf(t, key, klen, &leaf);
    if (rc == WDB_BT_OK) {
        int found = 0;
        unsigned i = 0;
        rc = claim_page(h, leaf);
        if (rc == WDB_BT_OK) i = wdb_node_search(wdb_page_data(leaf), key, klen, &found);
        if (found) {
            size_t n;
            const unsigned char *v = wdb_leaf_val(wdb_page_data(leaf), i, &n);
            if (cap && n) memcpy(val, v, n < cap ? n : cap);
            if (vlen) *vlen = n;
        } else if (rc == WDB_BT_OK) {
            rc = WDB_BT_NOTFOUND;
        }
        wdb_bp_unpin(t->bp, leaf, 0);
    }
    pthread_rwlock_unlock(&t->lock);
    return rc;
}

int wdb_bt_delete(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen) {
    int rc = check_key(key, klen);
    if (rc != WDB_BT_OK) return rc;
    pthread_rwlock_wrlock(&t->lock);
    wdb_page *leaf;
    rc = find_leaf(t, key, klen, &leaf);
    if (rc == WDB_BT_OK) {
        int found = 0;
        unsigned i = 0;
        rc = claim_page(h, leaf);
        if (rc == WDB_BT_OK) i = wdb_node_search(wdb_page_data(leaf), key, klen, &found);
        if (found) {
            unsigned char *after = t->scratch;
            memcpy(after, wdb_page_data(leaf), WDB_PAGE_SIZE);
            wdb_node_remove(after, i);
            change_page(h, leaf, wdb_page_data(leaf), after, 0);
        } else if (rc == WDB_BT_OK) {
            rc = WDB_BT_NOTFOUND;
        }
        wdb_bp_unpin(t->bp, leaf, found);
    }
    pthread_rwlock_unlock(&t->lock);
    return rc;
}

/* ---------- put ---------- */

/* One level of a put, from the root (0) to the leaf (height - 1). */
typedef struct {
    wdb_page *page;
    unsigned child; /* which child we went down to; internal levels only */
    wdb_node_edit edit;
    wdb_node_cut cut;
    wdb_page *right; /* the new right half, if this level splits */
    unsigned char cell[WDB_INTERNAL_CELL_HDR + WDB_MAX_KEY]; /* internal levels' edit */
} put_level;

/* Add a page to the file and claim it. */
static int new_page(wdb_btree *t, const wdb_bt_hooks *h, wdb_page **out) {
    int rc = wdb_bp_extend(t->bp, out);
    return rc == WDB_BP_OK ? claim(h, wdb_page_no(*out), 0) : rc;
}

int wdb_bt_put(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen, const void *val,
               size_t vlen) {
    int rc = check_key(key, klen);
    if (rc != WDB_BT_OK) return rc;
    if (vlen > WDB_MAX_VAL) return WDB_BT_TOO_LARGE;
    if (!val && vlen) return WDB_DISK_INVAL;

    unsigned char leaf_cell[WDB_MAX_CELL];
    unsigned leaf_len = wdb_leaf_cell(leaf_cell, key, klen, val, vlen);

    pthread_rwlock_wrlock(&t->lock);
    put_level path[WDB_MAX_HEIGHT];
    uint32_t pinned = 0; /* levels with .page pinned */
    int leaf_level = (int)t->height - 1;
    int top = leaf_level; /* the highest level that changes; -1 = needs a new root */
    wdb_page *new_root = NULL;
    int changed = 0, grown = 0;
    unsigned char *after = t->scratch, *right_after = t->scratch + WDB_PAGE_SIZE;
    unsigned char *old_header = t->scratch + 2 * WDB_PAGE_SIZE;

    /* 1. Walk down, pinning the path. */
    wdb_pgno pgno = t->root;
    for (int l = 0; l <= leaf_level; l++) {
        put_level *lv = &path[l];
        lv->right = NULL;
        rc = fetch_node(t, pgno, type_at(t, (uint32_t)l), &lv->page);
        if (rc != WDB_BT_OK) goto done;
        pinned++;
        const unsigned char *page = wdb_page_data(lv->page);
        if (l < leaf_level) {
            lv->child = wdb_node_child_for(page, key, klen);
            pgno = wdb_node_child(page, lv->child);
        } else {
            int found;
            unsigned i = wdb_node_search(page, key, klen, &found);
            lv->edit = (wdb_node_edit){ i, found, leaf_cell, leaf_len };
        }
    }

    /* 2. Going back up, claim every page that has to change, plan a split of
     * those that are too full, and get all the new pages. Nothing in the tree
     * has changed yet, so any failure here can simply be undone. */
    rc = claim_page(h, path[leaf_level].page);
    if (rc != WDB_BT_OK) goto done;
    const unsigned char *leaf = wdb_page_data(path[leaf_level].page);
    int append = !path[leaf_level].edit.replace && wdb_get32(leaf, WDB_PG_LINK) == WDB_PGNO_NONE &&
                 path[leaf_level].edit.idx == wdb_node_count(leaf);
    for (; top >= 0; top--) {
        put_level *lv = &path[top];
        const unsigned char *page = wdb_page_data(lv->page);
        if (top < leaf_level) {
            rc = claim_page(h, lv->page);
            if (rc != WDB_BT_OK) goto done;
        }
        if (wdb_node_fits(page, &lv->edit)) break;
        if (!grown) {
            wdb_bp_get_header(t->bp, old_header);
            rc = claim(h, 0, wdb_get64(old_header, WDB_HDR_LSN));
            if (rc != WDB_BT_OK) goto done;
            grown = 1;
        }
        wdb_node_plan_split(page, &lv->edit, append, &lv->cut);
        rc = new_page(t, h, &lv->right);
        if (rc != WDB_BP_OK) goto done;
        /* The parent (or a new root) gets the separator and the new page, just
         * after the child we came from. */
        put_level *up = top > 0 ? &path[top - 1] : NULL;
        if (up) {
            unsigned len = wdb_internal_cell(up->cell, lv->cut.key, lv->cut.klen,
                                             wdb_page_no(lv->right));
            up->edit = (wdb_node_edit){ up->child, 0, up->cell, len };
        }
    }
    if (top < 0) {
        if (t->height == WDB_MAX_HEIGHT) {
            rc = WDB_DISK_FULL;
            goto done;
        }
        rc = new_page(t, h, &new_root);
        if (rc != WDB_BP_OK) goto done;
    }

    /* 3. Make the changes. Nothing below can fail. The header goes first: undo
     * runs backwards, so it takes the new pages out of the file last. */
    changed = 1;
    if (grown) {
        if (new_root) {
            t->root = wdb_page_no(new_root);
            t->height++;
            wdb_bp_set_tree(t->bp, t->root, t->height);
        }
        if (h) {
            wdb_bp_get_header(t->bp, after);
            wdb_put64(after, WDB_HDR_LSN, h->log(h->ctx, 0, old_header, after, 0));
            wdb_bp_set_header(t->bp, after);
        }
    }
    for (int l = leaf_level; l > top; l--) {
        put_level *lv = &path[l];
        const unsigned char *page = wdb_page_data(lv->page);
        memcpy(after, page, WDB_PAGE_SIZE);
        memcpy(right_after, wdb_page_data(lv->right), WDB_PAGE_SIZE);
        wdb_node_split(after, right_after, wdb_page_no(lv->right), &lv->edit, &lv->cut);
        change_page(h, lv->page, page, after, 0);
        WDB_FAILPOINT("mid_split");
        change_page(h, lv->right, wdb_page_data(lv->right), right_after, 1);
    }
    if (top >= 0) {
        const unsigned char *page = wdb_page_data(path[top].page);
        memcpy(after, page, WDB_PAGE_SIZE);
        wdb_node_apply(after, &path[top].edit);
        change_page(h, path[top].page, page, after, 0);
    } else {
        unsigned char cell[WDB_INTERNAL_CELL_HDR + WDB_MAX_KEY];
        unsigned len = wdb_internal_cell(cell, path[0].cut.key, path[0].cut.klen,
                                         wdb_page_no(path[0].right));
        wdb_node_edit e = { 0, 0, cell, len };
        memcpy(after, wdb_page_data(new_root), WDB_PAGE_SIZE);
        wdb_node_init(after, WDB_PAGE_INTERNAL, wdb_page_no(path[0].page));
        wdb_node_apply(after, &e);
        change_page(h, new_root, wdb_page_data(new_root), after, 1);
    }

done:
    for (uint32_t l = 0; l < pinned; l++) {
        put_level *lv = &path[l];
        wdb_bp_unpin(t->bp, lv->page, changed && (int)l >= top);
        if (lv->right) wdb_bp_unpin(t->bp, lv->right, 1);
    }
    if (new_root) wdb_bp_unpin(t->bp, new_root, 1);
    if (grown && !changed) { /* give the new pages back */
        unsigned char *now = after;
        wdb_bp_get_header(t->bp, now);
        (void)header_replaced(t, now, old_header);
    }
    pthread_rwlock_unlock(&t->lock);
    return rc;
}

/* ---------- scans ---------- */

/* Copy a pinned leaf into the cursor, if allowed, and unpin it. */
static int copy_leaf(wdb_cursor *c, wdb_page *leaf) {
    int rc = claim_page(c->h, leaf);
    if (rc == WDB_BT_OK) memcpy(c->leaf, wdb_page_data(leaf), WDB_PAGE_SIZE);
    wdb_bp_unpin(c->t->bp, leaf, 0);
    return rc;
}

int wdb_bt_scan(wdb_btree *t, const wdb_bt_hooks *h, const void *lo, size_t lolen,
                const void *hi, size_t hilen, wdb_cursor **out) {
    *out = NULL;
    if (lolen > WDB_MAX_KEY || hilen > WDB_MAX_KEY) return WDB_BT_TOO_LARGE;
    wdb_cursor *c = malloc(sizeof(*c));
    if (!c) return WDB_BP_NOMEM;
    c->t = t;
    c->h = h;
    c->next = 0;
    c->has_hi = hi != NULL;
    c->hilen = hi ? hilen : 0;
    if (c->hilen) memcpy(c->hi, hi, hilen);

    pthread_rwlock_rdlock(&t->lock);
    wdb_page *leaf;
    int rc = find_leaf(t, lo, lolen, &leaf);
    if (rc == WDB_BT_OK) rc = copy_leaf(c, leaf);
    pthread_rwlock_unlock(&t->lock);
    if (rc != WDB_BT_OK) {
        free(c);
        return rc;
    }
    int found;
    if (lo) c->next = wdb_node_search(c->leaf, lo, lolen, &found);
    *out = c;
    return WDB_BT_OK;
}

int wdb_cursor_next(wdb_cursor *c, const void **key, size_t *klen, const void **val,
                    size_t *vlen) {
    /* Follow the sibling link past used-up and empty leaves. This is safe even
     * if the tree changed since the copy: leaves are never removed, and a split
     * only moves keys to a new page on the right, so the linked leaf still
     * starts right after the keys in our copy. */
    while (c->next >= wdb_node_count(c->leaf)) {
        wdb_pgno link = wdb_get32(c->leaf, WDB_PG_LINK);
        if (link == WDB_PGNO_NONE) return WDB_BT_NOTFOUND;
        wdb_page *leaf;
        pthread_rwlock_rdlock(&c->t->lock);
        int rc = fetch_node(c->t, link, WDB_PAGE_LEAF, &leaf);
        if (rc == WDB_BT_OK) rc = copy_leaf(c, leaf);
        if (rc == WDB_BT_OK) c->next = 0;
        pthread_rwlock_unlock(&c->t->lock);
        if (rc != WDB_BT_OK) return rc;
    }
    size_t n;
    const unsigned char *k = wdb_node_key(c->leaf, c->next, &n);
    if (c->has_hi && wdb_key_cmp(k, n, c->hi, c->hilen) >= 0) return WDB_BT_NOTFOUND;
    *key = k;
    *klen = n;
    *val = wdb_leaf_val(c->leaf, c->next, vlen);
    c->next++;
    return WDB_BT_OK;
}

void wdb_cursor_close(wdb_cursor *c) { free(c); }
