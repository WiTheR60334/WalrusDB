/* B+tree over the buffer pool: ordered byte-string keys and values.
 *
 * Keys are 1 to WDB_MAX_KEY bytes and values 0 to WDB_MAX_VAL bytes. Keys are
 * kept in byte order.
 *
 * Thread-safe through one tree-wide read-write lock: gets and scan steps run in
 * parallel, a put or delete runs alone.
 *
 * A put or delete either happens completely or returns an error with the tree
 * unchanged. (Surviving a crash in the middle of one is the WAL's job, from
 * stage 5.)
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

/* Open the tree in bp's data file, creating an empty one in a new file. */
int  wdb_bt_open(wdb_bufpool *bp, wdb_btree **out);
/* Free the handle. The pool still holds the pages: flush or destroy it after. */
void wdb_bt_close(wdb_btree *t);

/* Write every changed page and sync the data file. Holds off puts and deletes
 * meanwhile, so what is saved is never half of a split. */
int wdb_bt_sync(wdb_btree *t);

/* Copy up to cap bytes of key's value into val (which may be NULL if cap is 0)
 * and set *vlen, if not NULL, to the value's full length. */
int wdb_bt_get(wdb_btree *t, const void *key, size_t klen, void *val, size_t cap, size_t *vlen);

/* Insert key, or replace its value. */
int wdb_bt_put(wdb_btree *t, const void *key, size_t klen, const void *val, size_t vlen);

/* Remove key. Pages are not merged: a leaf may end up empty, and stays in the
 * tree to be filled again. */
int wdb_bt_delete(wdb_btree *t, const void *key, size_t klen);

/* Scan keys in order from lo (inclusive) to hi (exclusive). A NULL lo starts at
 * the first key, and a NULL hi runs to the last.
 *
 * The cursor copies one leaf at a time and holds no lock or pin between calls,
 * so other threads, and this one, may change the tree during a scan. A key
 * present for the whole scan is returned exactly once; one added or removed
 * meanwhile may or may not be. */
int  wdb_bt_scan(wdb_btree *t, const void *lo, size_t lolen, const void *hi, size_t hilen,
                 wdb_cursor **out);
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
