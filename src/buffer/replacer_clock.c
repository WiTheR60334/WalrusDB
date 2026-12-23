#include <stdatomic.h>
#include <stdlib.h>

#include "replacer.h"

typedef struct {
    size_t nframes;
    uint32_t hand; /* the next frame to look at */
    atomic_uchar used[];
} wdb_clock;

static void *clock_create(size_t nframes) {
    wdb_clock *c = malloc(sizeof(*c) + nframes * sizeof(c->used[0]));
    if (!c) return NULL;
    c->nframes = nframes;
    c->hand = 0;
    for (size_t f = 0; f < nframes; f++) atomic_init(&c->used[f], 0);
    return c;
}

static void clock_loaded(void *arg, uint32_t f) {
    wdb_clock *c = arg;
    atomic_store_explicit(&c->used[f], 0, memory_order_relaxed);
}

static void clock_hit(void *arg, uint32_t f) {
    wdb_clock *c = arg;
    /* Look first: writing takes the cache line away from the other cores. */
    if (!atomic_load_explicit(&c->used[f], memory_order_relaxed))
        atomic_store_explicit(&c->used[f], 1, memory_order_relaxed);
}

static uint32_t clock_victim(void *arg, wdb_take_fn take, void *ctx) {
    wdb_clock *c = arg;
    /* After one round every bit is clear, unless it was set again meanwhile. The
     * third round takes no notice of the bits, so that it ends. */
    for (size_t i = 0; i < 3 * c->nframes; i++) {
        uint32_t f = c->hand;
        c->hand = f + 1 < c->nframes ? f + 1 : 0;
        if (i < 2 * c->nframes && atomic_load_explicit(&c->used[f], memory_order_relaxed))
            atomic_store_explicit(&c->used[f], 0, memory_order_relaxed);
        else if (take(ctx, f))
            return f;
    }
    return WDB_NO_FRAME;
}

const wdb_replacer wdb_replacer_clock = {
    "CLOCK", clock_create, free, clock_loaded, clock_hit, clock_victim,
};
