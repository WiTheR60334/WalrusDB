/* B+tree nodes: slotted pages with variable-size cells.
 *
 *   | header (32) | slot 0 | slot 1 | ... ->   free   <- ... cell | cell |
 *                                        ^free_start  ^free_end
 *
 * A slot is 4 bytes: the cell's offset (2) and length (2). Slots are in key
 * order; cells are in any order.
 *
 *   leaf cell:      key_len (1) | val_len (2) | key | value
 *   internal cell:  key_len (1) | child (4)   | key
 *
 * An internal page with n cells has n + 1 children, numbered 0..n. Child 0 is
 * the header's link field and holds keys below key 0. Child i > 0 is stored in
 * cell i - 1 and holds keys from key i - 1 (inclusive) up to key i.
 *
 * These functions work on a bare 4 KB buffer. They do no I/O and no locking.
 */
#ifndef WALRUS_NODE_H
#define WALRUS_NODE_H

#include <stddef.h>
#include <stdint.h>

#include "../storage/page.h"

#define WDB_MAX_KEY 64
#define WDB_MAX_VAL 1024
#define WDB_SLOT_SIZE 4
#define WDB_LEAF_CELL_HDR 3
#define WDB_INTERNAL_CELL_HDR 5
#define WDB_MAX_CELL (WDB_LEAF_CELL_HDR + WDB_MAX_KEY + WDB_MAX_VAL)
/* No page can hold more cells than this (the smallest possible cell has a
 * 1-byte key and an empty value). */
#define WDB_MAX_CELLS \
    ((WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE) / (WDB_SLOT_SIZE + WDB_LEAF_CELL_HDR + 1))

/* A pending change: put cell at position idx, either as a new entry or in
 * place of the entry that is there. */
typedef struct {
    unsigned idx;
    int replace;
    const unsigned char *cell;
    unsigned len;
} wdb_node_edit;

/* Where a page that cannot fit an edit is cut, counting cells as they would be
 * after the edit. key is the separator that goes up to the parent. */
typedef struct {
    unsigned at;
    unsigned klen;
    unsigned char key[WDB_MAX_KEY];
} wdb_node_cut;

/* Byte order; a key that is a prefix of another comes first. */
int wdb_key_cmp(const void *a, size_t alen, const void *b, size_t blen);

/* Make an empty node, keeping the page id and page_lsn. */
void wdb_node_init(unsigned char *page, uint8_t type, wdb_pgno link);

static inline unsigned wdb_node_count(const unsigned char *page) {
    return wdb_get16(page, WDB_PG_NUM_CELLS);
}

const unsigned char *wdb_node_key(const unsigned char *page, unsigned i, size_t *klen);
const unsigned char *wdb_leaf_val(const unsigned char *page, unsigned i, size_t *vlen);
wdb_pgno wdb_node_child(const unsigned char *page, unsigned child);

/* First position whose key is >= key; *found is 1 if it is equal. */
unsigned wdb_node_search(const unsigned char *page, const void *key, size_t klen, int *found);

/* Which child of an internal page covers key. */
unsigned wdb_node_child_for(const unsigned char *page, const void *key, size_t klen);

/* Build a cell in buf (at least WDB_MAX_CELL bytes); returns its length. */
unsigned wdb_leaf_cell(unsigned char *buf, const void *key, size_t klen, const void *val,
                       size_t vlen);
unsigned wdb_internal_cell(unsigned char *buf, const void *key, size_t klen, wdb_pgno child);

/* Bytes used by slots and live cells. */
unsigned wdb_node_used(const unsigned char *page);

/* Would the edit fit, compacting the page if needed? */
int wdb_node_fits(const unsigned char *page, const wdb_node_edit *e);

/* Make the edit, which must fit. */
void wdb_node_apply(unsigned char *page, const wdb_node_edit *e);

/* Remove entry i. Its bytes are reclaimed when an insert next needs them. */
void wdb_node_remove(unsigned char *page, unsigned i);

/* Decide how to split a page that cannot fit the edit, without changing it.
 * With append = 0 the halves are balanced by size. With append = 1 (the edit
 * adds the largest key in the tree) the left page stays full, so loading
 * sorted data fills pages instead of leaving them half empty. */
void wdb_node_plan_split(const unsigned char *page, const wdb_node_edit *e, int append,
                         wdb_node_cut *cut);

/* Carry out a planned split, making the edit on the way. The upper cells move
 * to right, an unused page. For an internal page, the cell at the cut goes up
 * to the parent and its child becomes right's child 0. */
void wdb_node_split(unsigned char *left, unsigned char *right, wdb_pgno right_pgno,
                    const wdb_node_edit *e, const wdb_node_cut *cut);

/* Check one page on its own: offsets and lengths in bounds, no overlapping
 * cells, keys strictly ascending. Returns NULL if fine, else what is wrong. */
const char *wdb_node_problem(const unsigned char *page);

#endif
