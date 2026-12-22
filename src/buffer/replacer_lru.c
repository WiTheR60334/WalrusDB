#include "replacer_lru.h"

#include <stdlib.h>

int wdb_lru_init(wdb_lru *r, size_t capacity) {
    r->capacity = capacity;
    r->size = 0;
    r->head = r->tail = WDB_LRU_NONE;
    r->prev = malloc(capacity * sizeof(*r->prev));
    r->next = malloc(capacity * sizeof(*r->next));
    r->present = calloc(capacity, 1);
    if (!r->prev || !r->next || !r->present) {
        wdb_lru_destroy(r);
        return -1;
    }
    return 0;
}

void wdb_lru_destroy(wdb_lru *r) {
    free(r->prev);
    free(r->next);
    free(r->present);
    r->prev = r->next = NULL;
    r->present = NULL;
    r->size = 0;
}

void wdb_lru_add(wdb_lru *r, uint32_t f) {
    if (f >= r->capacity || r->present[f]) return;
    r->present[f] = 1;
    r->prev[f] = WDB_LRU_NONE;
    r->next[f] = r->head;
    if (r->head != WDB_LRU_NONE) r->prev[r->head] = f;
    r->head = f;
    if (r->tail == WDB_LRU_NONE) r->tail = f;
    r->size++;
}

void wdb_lru_remove(wdb_lru *r, uint32_t f) {
    if (f >= r->capacity || !r->present[f]) return;
    if (r->prev[f] != WDB_LRU_NONE) r->next[r->prev[f]] = r->next[f];
    else r->head = r->next[f];
    if (r->next[f] != WDB_LRU_NONE) r->prev[r->next[f]] = r->prev[f];
    else r->tail = r->prev[f];
    r->present[f] = 0;
    r->size--;
}

uint32_t wdb_lru_victim(wdb_lru *r) {
    uint32_t f = r->tail;
    if (f != WDB_LRU_NONE) wdb_lru_remove(r, f);
    return f;
}
