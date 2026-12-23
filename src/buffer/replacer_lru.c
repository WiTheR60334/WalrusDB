#include <pthread.h>
#include <stdlib.h>

#include "replacer.h"

/* A doubly linked list of all frames, the last used one first. */
typedef struct {
    pthread_mutex_t mu;
    uint32_t head, tail;
    uint32_t *prev, *next;
} lru;

static void lru_destroy(void *arg) {
    lru *r = arg;
    if (!r) return;
    pthread_mutex_destroy(&r->mu);
    free(r->prev);
    free(r->next);
    free(r);
}

static void *lru_create(size_t nframes) {
    lru *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    pthread_mutex_init(&r->mu, NULL);
    r->prev = malloc(nframes * sizeof(*r->prev));
    r->next = malloc(nframes * sizeof(*r->next));
    if (!r->prev || !r->next) {
        lru_destroy(r);
        return NULL;
    }
    for (uint32_t f = 0; f < nframes; f++) {
        r->prev[f] = f ? f - 1 : WDB_NO_FRAME;
        r->next[f] = f + 1 < nframes ? f + 1 : WDB_NO_FRAME;
    }
    r->tail = (uint32_t)nframes - 1;
    return r;
}

static void lru_use(void *arg, uint32_t f) {
    lru *r = arg;
    pthread_mutex_lock(&r->mu);
    if (r->head != f) {
        r->next[r->prev[f]] = r->next[f];
        if (r->next[f] != WDB_NO_FRAME) r->prev[r->next[f]] = r->prev[f];
        else r->tail = r->prev[f];
        r->prev[f] = WDB_NO_FRAME;
        r->next[f] = r->head;
        r->prev[r->head] = f;
        r->head = f;
    }
    pthread_mutex_unlock(&r->mu);
}

static uint32_t lru_victim(void *arg, wdb_take_fn take, void *ctx) {
    lru *r = arg;
    pthread_mutex_lock(&r->mu);
    uint32_t f = r->tail;
    while (f != WDB_NO_FRAME && !take(ctx, f)) f = r->prev[f];
    pthread_mutex_unlock(&r->mu);
    return f;
}

const wdb_replacer wdb_replacer_lru = {
    "LRU", lru_create, lru_destroy, lru_use, lru_use, lru_victim,
};
