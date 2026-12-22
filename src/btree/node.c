#include "node.h"

#include <string.h>

typedef struct {
    const unsigned char *ptr;
    unsigned len;
} cell_ref;

int wdb_key_cmp(const void *a, size_t alen, const void *b, size_t blen) {
    size_t n = alen < blen ? alen : blen;
    int c = n ? memcmp(a, b, n) : 0;
    return c ? c : (alen > blen) - (alen < blen);
}

/* ---------- reading ---------- */

static unsigned slot_pos(unsigned i) { return WDB_PG_HEADER_SIZE + i * WDB_SLOT_SIZE; }

static cell_ref cell_at(const unsigned char *page, unsigned i) {
    return (cell_ref){ page + wdb_get16(page, slot_pos(i)), wdb_get16(page, slot_pos(i) + 2) };
}

static unsigned cell_header(const unsigned char *page) {
    return wdb_page_type(page) == WDB_PAGE_LEAF ? WDB_LEAF_CELL_HDR : WDB_INTERNAL_CELL_HDR;
}

const unsigned char *wdb_node_key(const unsigned char *page, unsigned i, size_t *klen) {
    const unsigned char *c = cell_at(page, i).ptr;
    *klen = c[0];
    return c + cell_header(page);
}

const unsigned char *wdb_leaf_val(const unsigned char *page, unsigned i, size_t *vlen) {
    const unsigned char *c = cell_at(page, i).ptr;
    *vlen = wdb_get16(c, 1);
    return c + WDB_LEAF_CELL_HDR + c[0];
}

wdb_pgno wdb_node_child(const unsigned char *page, unsigned child) {
    return child == 0 ? wdb_get32(page, WDB_PG_LINK) : wdb_get32(cell_at(page, child - 1).ptr, 1);
}

unsigned wdb_node_search(const unsigned char *page, const void *key, size_t klen, int *found) {
    unsigned lo = 0, hi = wdb_node_count(page);
    *found = 0;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        size_t mlen;
        const unsigned char *mkey = wdb_node_key(page, mid, &mlen);
        int c = wdb_key_cmp(mkey, mlen, key, klen);
        if (c == 0) {
            *found = 1;
            return mid;
        }
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

unsigned wdb_node_child_for(const unsigned char *page, const void *key, size_t klen) {
    int found;
    unsigned i = wdb_node_search(page, key, klen, &found);
    return i + (unsigned)found; /* a separator's own key is in the child to its right */
}

unsigned wdb_node_used(const unsigned char *page) {
    unsigned used = 0;
    for (unsigned i = 0; i < wdb_node_count(page); i++)
        used += WDB_SLOT_SIZE + cell_at(page, i).len;
    return used;
}

/* ---------- building cells ---------- */

unsigned wdb_leaf_cell(unsigned char *buf, const void *key, size_t klen, const void *val,
                       size_t vlen) {
    buf[0] = (unsigned char)klen;
    wdb_put16(buf, 1, (uint16_t)vlen);
    memcpy(buf + WDB_LEAF_CELL_HDR, key, klen);
    if (vlen) memcpy(buf + WDB_LEAF_CELL_HDR + klen, val, vlen);
    return (unsigned)(WDB_LEAF_CELL_HDR + klen + vlen);
}

unsigned wdb_internal_cell(unsigned char *buf, const void *key, size_t klen, wdb_pgno child) {
    buf[0] = (unsigned char)klen;
    wdb_put32(buf, 1, child);
    memcpy(buf + WDB_INTERNAL_CELL_HDR, key, klen);
    return (unsigned)(WDB_INTERNAL_CELL_HDR + klen);
}

/* ---------- changing a page ---------- */

void wdb_node_init(unsigned char *page, uint8_t type, wdb_pgno link) {
    page[WDB_PG_TYPE] = type;
    wdb_put16(page, WDB_PG_NUM_CELLS, 0);
    wdb_put32(page, WDB_PG_LINK, link);
    wdb_put16(page, WDB_PG_FREE_START, WDB_PG_HEADER_SIZE);
    wdb_put16(page, WDB_PG_FREE_END, WDB_PAGE_SIZE);
}

static void append_cell(unsigned char *page, cell_ref c) {
    unsigned n = wdb_node_count(page);
    unsigned end = wdb_get16(page, WDB_PG_FREE_END) - c.len;
    memcpy(page + end, c.ptr, c.len);
    wdb_put16(page, slot_pos(n), (uint16_t)end);
    wdb_put16(page, slot_pos(n) + 2, (uint16_t)c.len);
    wdb_put16(page, WDB_PG_NUM_CELLS, (uint16_t)(n + 1));
    wdb_put16(page, WDB_PG_FREE_START, (uint16_t)slot_pos(n + 1));
    wdb_put16(page, WDB_PG_FREE_END, (uint16_t)end);
}

/* Squeeze out the holes left by removed cells. */
static void compact(unsigned char *page) {
    unsigned char old[WDB_PAGE_SIZE];
    memcpy(old, page, WDB_PAGE_SIZE);
    wdb_node_init(page, wdb_page_type(old), wdb_get32(old, WDB_PG_LINK));
    for (unsigned i = 0; i < wdb_node_count(old); i++) append_cell(page, cell_at(old, i));
}

int wdb_node_fits(const unsigned char *page, const wdb_node_edit *e) {
    unsigned need = wdb_node_used(page) + e->len;
    if (e->replace) need -= cell_at(page, e->idx).len;
    else need += WDB_SLOT_SIZE;
    return need <= WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE;
}

void wdb_node_remove(unsigned char *page, unsigned i) {
    unsigned n = wdb_node_count(page);
    memmove(page + slot_pos(i), page + slot_pos(i + 1), (n - i - 1) * WDB_SLOT_SIZE);
    wdb_put16(page, WDB_PG_NUM_CELLS, (uint16_t)(n - 1));
    wdb_put16(page, WDB_PG_FREE_START, (uint16_t)slot_pos(n - 1));
}

void wdb_node_apply(unsigned char *page, const wdb_node_edit *e) {
    if (e->replace) {
        if (cell_at(page, e->idx).len == e->len) { /* same size: overwrite in place */
            memcpy(page + wdb_get16(page, slot_pos(e->idx)), e->cell, e->len);
            return;
        }
        wdb_node_remove(page, e->idx);
    }
    unsigned gap = (unsigned)wdb_get16(page, WDB_PG_FREE_END) - wdb_get16(page, WDB_PG_FREE_START);
    if (gap < e->len + WDB_SLOT_SIZE) compact(page);

    unsigned n = wdb_node_count(page);
    unsigned end = wdb_get16(page, WDB_PG_FREE_END) - e->len;
    memmove(page + slot_pos(e->idx + 1), page + slot_pos(e->idx), (n - e->idx) * WDB_SLOT_SIZE);
    memcpy(page + end, e->cell, e->len);
    wdb_put16(page, slot_pos(e->idx), (uint16_t)end);
    wdb_put16(page, slot_pos(e->idx) + 2, (uint16_t)e->len);
    wdb_put16(page, WDB_PG_NUM_CELLS, (uint16_t)(n + 1));
    wdb_put16(page, WDB_PG_FREE_START, (uint16_t)slot_pos(n + 1));
    wdb_put16(page, WDB_PG_FREE_END, (uint16_t)end);
}

/* ---------- splitting ---------- */

/* List the page's cells as they would be after the edit. */
static unsigned cells_after(const unsigned char *page, const wdb_node_edit *e,
                            cell_ref out[WDB_MAX_CELLS + 1]) {
    unsigned n = wdb_node_count(page), m = 0;
    for (unsigned i = 0; i <= n; i++) {
        if (i == e->idx) {
            out[m++] = (cell_ref){ e->cell, e->len };
            if (e->replace) continue;
        }
        if (i < n) out[m++] = cell_at(page, i);
    }
    return m;
}

void wdb_node_plan_split(const unsigned char *page, const wdb_node_edit *e, int append,
                         wdb_node_cut *cut) {
    cell_ref cells[WDB_MAX_CELLS + 1];
    unsigned n = cells_after(page, e, cells);
    /* An internal split also takes the cell at the cut out of both halves. */
    unsigned taken = wdb_page_type(page) == WDB_PAGE_LEAF ? 0 : 1;

    if (append) {
        cut->at = n - 1 - taken;
    } else {
        unsigned total = 0, left = 0, best = UINT32_MAX;
        for (unsigned i = 0; i < n; i++) total += cells[i].len + WDB_SLOT_SIZE;
        cut->at = 1;
        for (unsigned at = 1; at < n - taken; at++) {
            left += cells[at - 1].len + WDB_SLOT_SIZE;
            unsigned right = total - left - (taken ? cells[at].len + WDB_SLOT_SIZE : 0);
            unsigned larger = left > right ? left : right;
            if (larger < best) {
                best = larger;
                cut->at = at;
            }
        }
    }
    const unsigned char *sep = cells[cut->at].ptr;
    cut->klen = sep[0];
    memcpy(cut->key, sep + cell_header(page), cut->klen);
}

void wdb_node_split(unsigned char *left, unsigned char *right, wdb_pgno right_pgno,
                    const wdb_node_edit *e, const wdb_node_cut *cut) {
    unsigned char old[WDB_PAGE_SIZE];
    cell_ref cells[WDB_MAX_CELLS + 1];
    memcpy(old, left, WDB_PAGE_SIZE);
    unsigned n = cells_after(old, e, cells);
    uint8_t type = wdb_page_type(old);
    wdb_pgno link = wdb_get32(old, WDB_PG_LINK);
    unsigned right_from = cut->at;

    if (type == WDB_PAGE_LEAF) {
        wdb_node_init(left, type, right_pgno);
        wdb_node_init(right, type, link);
    } else {
        wdb_node_init(left, type, link);
        wdb_node_init(right, type, wdb_get32(cells[cut->at].ptr, 1));
        right_from++;
    }
    for (unsigned i = 0; i < cut->at; i++) append_cell(left, cells[i]);
    for (unsigned i = right_from; i < n; i++) append_cell(right, cells[i]);
}

/* ---------- checking ---------- */

const char *wdb_node_problem(const unsigned char *page) {
    uint8_t type = wdb_page_type(page);
    if (type != WDB_PAGE_LEAF && type != WDB_PAGE_INTERNAL) return "not a tree page";
    unsigned n = wdb_node_count(page);
    unsigned start = wdb_get16(page, WDB_PG_FREE_START), end = wdb_get16(page, WDB_PG_FREE_END);
    if (n > WDB_MAX_CELLS || start != slot_pos(n)) return "free_start does not match num_cells";
    if (end < start || end > WDB_PAGE_SIZE) return "free_end out of bounds";

    unsigned char used[WDB_PAGE_SIZE] = { 0 };
    for (unsigned i = 0; i < n; i++) {
        unsigned off = wdb_get16(page, slot_pos(i)), len = wdb_get16(page, slot_pos(i) + 2);
        unsigned hdr = cell_header(page);
        if (off < end || off + len > WDB_PAGE_SIZE || len < hdr) return "cell out of bounds";
        const unsigned char *c = page + off;
        unsigned klen = c[0], vlen = type == WDB_PAGE_LEAF ? wdb_get16(c, 1) : 0;
        if (klen == 0 || klen > WDB_MAX_KEY || vlen > WDB_MAX_VAL) return "bad key or value size";
        if (len != hdr + klen + vlen) return "slot length does not match its cell";
        for (unsigned b = off; b < off + len; b++)
            if (used[b]++) return "cells overlap";
        if (i > 0) {
            size_t alen, blen;
            const unsigned char *a = wdb_node_key(page, i - 1, &alen);
            const unsigned char *b = wdb_node_key(page, i, &blen);
            if (wdb_key_cmp(a, alen, b, blen) >= 0) return "keys out of order";
        }
    }
    return NULL;
}
