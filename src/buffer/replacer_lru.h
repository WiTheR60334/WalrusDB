/* LRU replacer: tracks which buffer-pool frames may be evicted, in order of
 * when they last became evictable (unpinned).
 *
 * A frame is in the replacer only while its pin count is 0. The buffer pool
 * calls wdb_lru_add when a frame's pin count drops to 0, wdb_lru_remove when
 * it is pinned again, and wdb_lru_victim to pick the least recently unpinned
 * frame. All operations are O(1).
 *
 * Not thread-safe: the buffer pool calls it under its own mutex. Kept behind
 * this small interface so a CLOCK replacer can be swapped in (stage 7). */
#ifndef WALRUS_REPLACER_LRU_H
#define WALRUS_REPLACER_LRU_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t capacity;
    size_t size;
    uint32_t head; /* most recently unpinned */
    uint32_t tail; /* least recently unpinned: the next victim */
    uint32_t *prev, *next;
    unsigned char *present;
} wdb_lru;

#define WDB_LRU_NONE UINT32_MAX

int  wdb_lru_init(wdb_lru *r, size_t capacity); /* 0 or -1 (out of memory) */
void wdb_lru_destroy(wdb_lru *r);

/* Mark frame evictable as the most recent; no-op if already present. */
void wdb_lru_add(wdb_lru *r, uint32_t frame);

/* Mark frame not evictable; no-op if absent. */
void wdb_lru_remove(wdb_lru *r, uint32_t frame);

/* Remove and return the least recently added frame, or WDB_LRU_NONE. */
uint32_t wdb_lru_victim(wdb_lru *r);

static inline size_t wdb_lru_size(const wdb_lru *r) { return r->size; }

#endif
