#include <string.h>

#include "btree.h"
#include "btree_internal.h"

typedef struct {
    wdb_btree *t;
    wdb_bt_report *r;
    int seen_leaf;
    wdb_pgno next_leaf; /* where the previous leaf's sibling link points */
} walk;

static int bad(walk *w, wdb_pgno pgno, const char *problem) {
    w->r->bad_page = pgno;
    w->r->problem = problem;
    return WDB_DISK_CORRUPT;
}

/* Check the subtree at pgno, whose keys must be in [lo, hi). NULL = no bound.
 *
 * The depth is limited by the header's height, so even a damaged tree with a
 * loop in it cannot recurse for ever, and a page reachable twice shows up as
 * a key out of range or a wrong sibling link. */
static int check_subtree(walk *w, wdb_pgno pgno, uint32_t level, const unsigned char *lo,
                         size_t lolen, const unsigned char *hi, size_t hilen) {
    unsigned char page[WDB_PAGE_SIZE]; /* a copy, so only one page is pinned */
    wdb_page *pg;
    int rc = wdb_bp_fetch(w->t->bp, pgno, &pg);
    if (rc != WDB_BP_OK) {
        return rc == WDB_DISK_CORRUPT ? bad(w, pgno, "page fails its checksum")
             : rc == WDB_DISK_RANGE   ? bad(w, pgno, "page number out of range")
                                      : rc;
    }
    memcpy(page, wdb_page_data(pg), WDB_PAGE_SIZE);
    wdb_bp_unpin(w->t->bp, pg, 0);

    int is_leaf = level == w->t->height;
    if (wdb_page_type(page) != (is_leaf ? WDB_PAGE_LEAF : WDB_PAGE_INTERNAL))
        return bad(w, pgno, "leaf or internal page at the wrong depth");
    const char *problem = wdb_node_problem(page);
    if (problem) return bad(w, pgno, problem);

    unsigned n = wdb_node_count(page);
    size_t klen;
    if (n > 0) { /* keys are ascending, so checking the ends is enough */
        const unsigned char *k = wdb_node_key(page, 0, &klen);
        if (lo && wdb_key_cmp(k, klen, lo, lolen) < 0) return bad(w, pgno, "key below its range");
        k = wdb_node_key(page, n - 1, &klen);
        if (hi && wdb_key_cmp(k, klen, hi, hilen) >= 0) return bad(w, pgno, "key above its range");
    }

    if (is_leaf) {
        if (w->seen_leaf && w->next_leaf != pgno) return bad(w, pgno, "sibling link skips a leaf");
        w->seen_leaf = 1;
        w->next_leaf = wdb_get32(page, WDB_PG_LINK);
        w->r->leaves++;
        w->r->keys += n;
        w->r->leaf_bytes_used += wdb_node_used(page);
        return WDB_BT_OK;
    }

    if (n == 0) return bad(w, pgno, "internal page with no keys");
    w->r->internals++;
    for (unsigned c = 0; c <= n && rc == WDB_BT_OK; c++) {
        size_t clolen = lolen, chilen = hilen;
        const unsigned char *clo = c > 0 ? wdb_node_key(page, c - 1, &clolen) : lo;
        const unsigned char *chi = c < n ? wdb_node_key(page, c, &chilen) : hi;
        rc = check_subtree(w, wdb_node_child(page, c), level + 1, clo, clolen, chi, chilen);
    }
    return rc;
}

int wdb_bt_check(wdb_btree *t, wdb_bt_report *report) {
    memset(report, 0, sizeof(*report));
    walk w = { .t = t, .r = report };
    pthread_rwlock_rdlock(&t->lock);
    report->height = t->height;
    report->root = t->root;
    int rc = check_subtree(&w, t->root, 1, NULL, 0, NULL, 0);
    if (rc == WDB_BT_OK && w.next_leaf != WDB_PGNO_NONE)
        rc = bad(&w, w.next_leaf, "last leaf has a sibling link");
    pthread_rwlock_unlock(&t->lock);
    return rc;
}
