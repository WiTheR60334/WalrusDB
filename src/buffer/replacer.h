/* Replacement policies: which page leaves the buffer pool when room is needed.
 *
 *   LRU    a list in order of last use, under a mutex. Every hit moves a frame
 *          to the front, so threads that only read queue up behind each other.
 *   CLOCK  one "used" bit per frame. A hit sets it, with no lock. A hand goes
 *          round the frames: it clears set bits and picks the first frame whose
 *          bit is clear. A page starts with a clear bit, so those that are used
 *          only once, as in a long scan, are the first to go.
 *
 * Frames are numbers from 0 to nframes - 1.
 */
#ifndef WALRUS_REPLACER_H
#define WALRUS_REPLACER_H

#include <stddef.h>
#include <stdint.h>

#define WDB_NO_FRAME UINT32_MAX

/* Take frame f if it can be evicted. Returns 1 if it was taken. */
typedef int (*wdb_take_fn)(void *ctx, uint32_t f);

typedef struct {
    const char *name;
    void *(*create)(size_t nframes); /* NULL if out of memory */
    void (*destroy)(void *r);        /* r may be NULL */

    /* f holds a new page. Any number of threads may call these two. */
    void (*loaded)(void *r, uint32_t f);
    /* The page in f was used again. */
    void (*hit)(void *r, uint32_t f);

    /* Offer frames to take, best first, until it takes one, and return that one.
     * WDB_NO_FRAME if it took none. One caller at a time. */
    uint32_t (*victim)(void *r, wdb_take_fn take, void *ctx);
} wdb_replacer;

extern const wdb_replacer wdb_replacer_lru;
extern const wdb_replacer wdb_replacer_clock;

#endif
