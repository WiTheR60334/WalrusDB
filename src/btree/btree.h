/* B+tree over the buffer pool: ordered byte-string keys and values.
 *
 * Keys are 1 to WDB_MAX_KEY bytes and values 0 to WDB_MAX_VAL bytes. Keys are
 * kept in byte order.
 *
 * Thread-safe through one tree-wide read-write lock: gets and scan steps run in
 * parallel, a put or delete runs alone.
 *
 * A put or delete either happens completely or returns an error with the tree
 * unchanged. Every page it changes is reported to the caller first (see
 * wdb_bt_hooks), so that the change can be logged and undone.
 *
 * The pool needs a free frame for every page a put may touch at once: up to
 * 2 * height + 1. With fewer, a put that has to split returns WDB_BP_FULL.
 */
#ifndef WALRUS_BTREE_H
#define WALRUS_BTREE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../buffer/bufpool.h"
#include "node.h"

typedef struct wdb_btree wdb_btree;
typedef struct wdb_cursor wdb_cursor;

/* Functions return WDB_DISK_* or WDB_BP_* codes, or one of these. */
#define WDB_BT_OK         WDB_DISK_OK
#define WDB_BT_NOTFOUND  -30 /* no such key, or no more keys in a scan */
#define WDB_BT_TOO_LARGE -31 /* key or value over the size limit */
#define WDB_BT_WAIT      -32 /* for claim hooks: try again after waiting */

/* How the layer above takes part in an operation. The hooks run with the tree
 * locked, so they must not wait for another transaction. */
typedef struct {
    void *ctx;
    /* May this operation go on to use page pgno? Asked about the leaf a get or
     * scan step is about to read, and about every page a put or delete is about
     * to change; page 0 is the file header. A put or delete asks about the leaf
     * first. Any answer but WDB_BT_OK ends the operation, with nothing read or
     * changed, and becomes its result. */
    int (*claim)(void *ctx, wdb_pgno pgno, uint64_t page_lsn);
    /* A put or delete changes page pgno from before to after. Returns the LSN to
     * stamp on it. Cannot fail. fresh = 1 for a newly allocated page, whose
     * bytes on disk are not known. */
    uint64_t (*log)(void *ctx, wdb_pgno pgno, const unsigned char *before,
                    const unsigned char *after, int fresh);
} wdb_bt_hooks;

/* Open the tree in bp's data file, creating an empty one in a new file. */
int  wdb_bt_open(wdb_bufpool *bp, wdb_btree **out);
/* Free the handle. The pool still holds the pages: flush or destroy it after. */
void wdb_bt_close(wdb_btree *t);

/* Lock the tree across several calls. Shared holds off puts and deletes;
 * exclusive holds off everything. The functions marked (locked) need it; the
 * others take the lock themselves and must not be called while holding it. */
void wdb_bt_lock(wdb_btree *t, int exclusive);
void wdb_bt_unlock(wdb_btree *t);

/* (locked) Write every changed page and sync the data file. */
int wdb_bt_flush(wdb_btree *t);

/* Write every page that was dirty when the call started, and sync them. Takes no
 * tree lock and may run beside anything. */
int wdb_bt_flush_pages(wdb_btree *t);

/* (locked) See wdb_bp_dirty_pages. */
int wdb_bt_dirty_pages(wdb_btree *t, wdb_dirty_page **out, size_t *n);

/* (locked) Record in the file header that recovery has to read the log from lsn
 * on, and sync the data file. */
int wdb_bt_set_checkpoint(wdb_btree *t, uint64_t lsn);

/* (locked, exclusive) wdb_bp_patch: one step of undoing a logged change. The tree
 * is only sound again once every page of an operation has been dealt with. */
int wdb_bt_patch(wdb_btree *t, wdb_pgno pgno, const wdb_patch *patches, size_t n, uint64_t lsn,
                 int flags);

/* In all of these, h may be NULL: no claims and no logging. */

/* Copy up to cap bytes of key's value into val (which may be NULL if cap is 0)
 * and set *vlen, if not NULL, to the value's full length. */
int wdb_bt_get(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen, void *val,
               size_t cap, size_t *vlen);

/* Insert key, or replace its value. */
int wdb_bt_put(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen, const void *val,
               size_t vlen);

/* Remove key. Pages are not merged: a leaf may end up empty, and stays in the
 * tree to be filled again. */
int wdb_bt_delete(wdb_btree *t, const wdb_bt_hooks *h, const void *key, size_t klen);

/* Scan keys in order from lo (inclusive) to hi (exclusive). A NULL lo starts at
 * the first key, and a NULL hi runs to the last.
 *
 * The cursor copies one leaf at a time and holds no lock or pin between calls,
 * so other threads, and this one, may change the tree during a scan. A key
 * present for the whole scan is returned exactly once; one added or removed
 * meanwhile may or may not be.
 *
 * h must outlive the cursor. If a claim ends a call, the call can be repeated:
 * the cursor has not moved. */
int  wdb_bt_scan(wdb_btree *t, const wdb_bt_hooks *h, const void *lo, size_t lolen,
                 const void *hi, size_t hilen, wdb_cursor **out);
/* The next entry, or WDB_BT_NOTFOUND at the end. The pointers are valid until
 * the next call on this cursor. */
int  wdb_cursor_next(wdb_cursor *c, const void **key, size_t *klen, const void **val,
                     size_t *vlen);
void wdb_cursor_close(wdb_cursor *c);

typedef struct {
    uint32_t height;
    wdb_pgno root;
    uint64_t keys, leaves, internals;
    uint64_t leaf_bytes_used; /* slots and cells; WDB_PAGE_SIZE - header is full */
    wdb_pgno bad_page;        /* set when the check fails */
    const char *problem;
} wdb_bt_report;

/* Walk the whole tree and verify it: each page is well formed, keys are in
 * order and inside the range their parent gives them, every leaf is at the
 * same depth, and the sibling links visit the leaves in key order. Returns
 * WDB_BT_OK, WDB_DISK_CORRUPT with report->problem set, or a read error. Also
 * fills in the counts, for statistics. */
int wdb_bt_check(wdb_btree *t, wdb_bt_report *report);

/* Print one page in readable form, for debugging. */
int wdb_bt_dump_page(wdb_btree *t, wdb_pgno pgno, FILE *out);

#endif
