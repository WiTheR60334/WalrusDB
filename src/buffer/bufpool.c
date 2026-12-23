#include "bufpool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Locking. Finding a cached page takes only the mutex of its part of the page
 * table, and a clean unpin takes no lock, so threads that find what they need in
 * the cache hardly meet. Everything else goes through the pool mutex, mu:
 *
 *   page table     changing it takes mu and the part's mutex, looking either one
 *   pins           raised with either of the two held, lowered without a lock
 *   other fields   mu
 *
 * A frame is evicted by holding both, seeing pins = 0 and setting io, which
 * keeps the short way out. Order: flush_mu, mu, the replacer's own lock, a part. */

/* One frame.
 *
 * io = 1 means one thread is moving pages through this frame outside the pool
 * mutex: writing the old dirty page out, then reading the new one in. While it
 * is set, both page numbers map to this frame, so a thread that wants either
 * page waits instead of reading a stale copy from disk. */
struct wdb_page {
    wdb_pgno pgno; /* WDB_PGNO_NONE if the frame is empty */
    atomic_uint pins;
    int dirty;
    uint64_t rec_lsn; /* if dirty: first change since it was clean; 0 = none logged */
    atomic_int io; /* changed with mu held */
    int flushing; /* wdb_bp_flush_* has it pinned and is writing it */
    unsigned char *data;
    pthread_rwlock_t latch;
};

/* Page table node. A frame needs at most two (see io above). */
typedef struct {
    wdb_pgno pgno;
    uint32_t frame;
    uint32_t next;
} map_node;

#define NIL UINT32_MAX

/* Page table buckets are dealt out to this many mutexes. */
#define PARTS 64

typedef struct {
    _Alignas(64) pthread_mutex_t mu; /* each on a cache line of its own */
    uint64_t hits;
} part;

struct wdb_bufpool {
    wdb_disk *disk;
    size_t nframes;
    wdb_page *frames;
    unsigned char *memory; /* nframes * WDB_PAGE_SIZE, page aligned */

    pthread_mutex_t flush_mu; /* one flush at a time */
    pthread_mutex_t mu;
    pthread_cond_t io_done; /* some frame's io or flushing went back to 0 */

    /* page table: chained hash map, page number -> frame */
    uint32_t *buckets;
    uint32_t bucket_mask;
    map_node *nodes;
    uint32_t free_node;
    part *parts;

    uint32_t *free_frames; /* stack of empty frames */
    size_t nfree;
    const wdb_replacer *policy;
    void *replacer;

    wdb_wal_hook hook;
    void *hook_ctx;

    uint64_t hits; /* only those that took mu; the others are in the parts */
    uint64_t misses, evictions, writebacks;
};

/* ---------- page table ---------- */

static uint32_t bucket_of(const wdb_bufpool *bp, wdb_pgno pgno) {
    uint32_t h = pgno * 2654435761u;
    return (h ^ (h >> 16)) & bp->bucket_mask;
}

static part *part_of(const wdb_bufpool *bp, wdb_pgno pgno) {
    return &bp->parts[bucket_of(bp, pgno) % PARTS];
}

static uint32_t map_find(const wdb_bufpool *bp, wdb_pgno pgno) {
    for (uint32_t n = bp->buckets[bucket_of(bp, pgno)]; n != NIL; n = bp->nodes[n].next)
        if (bp->nodes[n].pgno == pgno) return bp->nodes[n].frame;
    return NIL;
}

static void map_insert(wdb_bufpool *bp, wdb_pgno pgno, uint32_t frame) {
    uint32_t n = bp->free_node, b = bucket_of(bp, pgno);
    part *p = part_of(bp, pgno);
    bp->free_node = bp->nodes[n].next;
    pthread_mutex_lock(&p->mu);
    bp->nodes[n] = (map_node){ .pgno = pgno, .frame = frame, .next = bp->buckets[b] };
    bp->buckets[b] = n;
    pthread_mutex_unlock(&p->mu);
}

static void map_remove(wdb_bufpool *bp, wdb_pgno pgno) {
    part *p = part_of(bp, pgno);
    pthread_mutex_lock(&p->mu);
    for (uint32_t *link = &bp->buckets[bucket_of(bp, pgno)]; *link != NIL;
         link = &bp->nodes[*link].next) {
        uint32_t n = *link;
        if (bp->nodes[n].pgno != pgno) continue;
        *link = bp->nodes[n].next;
        bp->nodes[n].next = bp->free_node;
        bp->free_node = n;
        break;
    }
    pthread_mutex_unlock(&p->mu);
}

/* ---------- create / destroy ---------- */

static void free_pool(wdb_bufpool *bp, size_t latches) {
    for (size_t i = 0; i < latches; i++) pthread_rwlock_destroy(&bp->frames[i].latch);
    if (bp->parts)
        for (int i = 0; i < PARTS; i++) pthread_mutex_destroy(&bp->parts[i].mu);
    bp->policy->destroy(bp->replacer);
    free(bp->parts);
    free(bp->free_frames);
    free(bp->nodes);
    free(bp->buckets);
    free(bp->memory);
    free(bp->frames);
    pthread_cond_destroy(&bp->io_done);
    pthread_mutex_destroy(&bp->mu);
    pthread_mutex_destroy(&bp->flush_mu);
    free(bp);
}

int wdb_bp_create(wdb_disk *disk, size_t nframes, const wdb_replacer *policy, wdb_bufpool **out) {
    *out = NULL;
    if (!disk || nframes == 0 || nframes > (1u << 30)) return WDB_DISK_INVAL;
    wdb_bufpool *bp = calloc(1, sizeof(*bp));
    if (!bp) return WDB_BP_NOMEM;
    bp->disk = disk;
    bp->nframes = nframes;
    bp->policy = policy;
    pthread_mutex_init(&bp->flush_mu, NULL);
    pthread_mutex_init(&bp->mu, NULL);
    pthread_cond_init(&bp->io_done, NULL);

    size_t nbuckets = 16;
    while (nbuckets < 2 * nframes) nbuckets *= 2;
    bp->bucket_mask = (uint32_t)(nbuckets - 1);
    bp->frames = calloc(nframes, sizeof(*bp->frames));
    bp->memory = aligned_alloc(WDB_PAGE_SIZE, nframes * WDB_PAGE_SIZE);
    bp->buckets = malloc(nbuckets * sizeof(*bp->buckets));
    bp->nodes = malloc(2 * nframes * sizeof(*bp->nodes));
    bp->free_frames = malloc(nframes * sizeof(*bp->free_frames));
    bp->parts = aligned_alloc(_Alignof(part), PARTS * sizeof(*bp->parts));
    if (bp->parts)
        for (int i = 0; i < PARTS; i++) {
            pthread_mutex_init(&bp->parts[i].mu, NULL);
            bp->parts[i].hits = 0;
        }
    bp->replacer = policy->create(nframes);
    if (!bp->frames || !bp->memory || !bp->buckets || !bp->nodes || !bp->free_frames ||
        !bp->parts || !bp->replacer) {
        free_pool(bp, 0);
        return WDB_BP_NOMEM;
    }

    for (size_t i = 0; i < nbuckets; i++) bp->buckets[i] = NIL;
    for (size_t i = 0; i < 2 * nframes; i++)
        bp->nodes[i].next = i + 1 < 2 * nframes ? (uint32_t)(i + 1) : NIL;
    bp->free_node = 0;
    for (size_t i = 0; i < nframes; i++) {
        bp->frames[i].data = bp->memory + i * WDB_PAGE_SIZE;
        pthread_rwlock_init(&bp->frames[i].latch, NULL);
        bp->free_frames[i] = (uint32_t)(nframes - 1 - i); /* frame 0 is used first */
    }
    bp->nfree = nframes;
    *out = bp;
    return WDB_BP_OK;
}

void wdb_bp_set_wal_hook(wdb_bufpool *bp, wdb_wal_hook hook, void *ctx) {
    pthread_mutex_lock(&bp->mu);
    bp->hook = hook;
    bp->hook_ctx = ctx;
    pthread_mutex_unlock(&bp->mu);
}

int wdb_bp_destroy(wdb_bufpool *bp) {
    if (!bp) return WDB_BP_OK;
    pthread_mutex_lock(&bp->mu);
    int busy = 0;
    for (size_t i = 0; i < bp->nframes; i++) busy |= bp->frames[i].pins > 0;
    pthread_mutex_unlock(&bp->mu);
    if (busy) return WDB_BP_BUSY;
    int rc = wdb_bp_flush_all(bp);
    free_pool(bp, bp->nframes);
    return rc;
}

void wdb_bp_abandon(wdb_bufpool *bp) {
    if (bp) free_pool(bp, bp->nframes);
}

/* ---------- moving pages in and out ---------- */

/* Write one page image to the data file, log first (the WAL rule). */
static int write_page(wdb_bufpool *bp, wdb_pgno pgno, unsigned char *image) {
    if (bp->hook) {
        int rc = bp->hook(bp->hook_ctx, wdb_get64(image, WDB_PG_LSN));
        if (rc != 0) return rc;
    }
    return wdb_disk_write(bp->disk, pgno, image);
}

static void release_frame(wdb_bufpool *bp, uint32_t f) {
    wdb_page *pg = &bp->frames[f];
    pg->pgno = WDB_PGNO_NONE;
    pg->pins = 0;
    pg->dirty = 0;
    pg->rec_lsn = 0;
    bp->free_frames[bp->nfree++] = f;
}

/* Take frame f for another page if nobody has it pinned. Call with mu held. */
static int take_frame(void *ctx, uint32_t f) {
    wdb_bufpool *bp = ctx;
    wdb_page *pg = &bp->frames[f];
    if (pg->io || pg->pins || pg->pgno == WDB_PGNO_NONE) return 0;
    part *p = part_of(bp, pg->pgno);
    pthread_mutex_lock(&p->mu);
    int ok = pg->pins == 0;
    if (ok) pg->io = 1;
    pthread_mutex_unlock(&p->mu);
    return ok;
}

/* Bring page pgno, which is not in the page table, into a frame and pin it.
 * Reads it from disk, or zeroes it if fresh. Called with mu held; drops it
 * during I/O and returns with it held. */
static int load_page(wdb_bufpool *bp, wdb_pgno pgno, int fresh, wdb_page **out) {
    uint32_t f = bp->nfree > 0 ? bp->free_frames[--bp->nfree]
                               : bp->policy->victim(bp->replacer, take_frame, bp);
    if (f == WDB_NO_FRAME) return WDB_BP_FULL;

    wdb_page *pg = &bp->frames[f];
    wdb_pgno old = pg->pgno;
    int old_dirty = pg->dirty;
    uint64_t old_rec_lsn = pg->rec_lsn;
    if (old != WDB_PGNO_NONE && !old_dirty) {
        map_remove(bp, old);
        bp->evictions++;
    }
    pg->pgno = pgno;
    pg->pins = 1;
    pg->dirty = 0;
    pg->rec_lsn = 0;
    pg->io = 1;
    map_insert(bp, pgno, f);
    pthread_mutex_unlock(&bp->mu);

    /* No latch needed: the old page has no pins, and nobody can pin the new
     * one until io is cleared. */
    int rc = WDB_BP_OK, evict_failed = 0;
    if (old_dirty) {
        rc = write_page(bp, old, pg->data);
        evict_failed = rc != WDB_BP_OK;
    }
    if (rc == WDB_BP_OK) {
        if (fresh) {
            memset(pg->data, 0, WDB_PAGE_SIZE);
            wdb_put32(pg->data, WDB_PG_ID, pgno);
        } else {
            rc = wdb_disk_read(bp->disk, pgno, pg->data);
        }
    }

    pthread_mutex_lock(&bp->mu);
    if (evict_failed) {
        /* The only copy of the old page is still in the frame: keep it. */
        map_remove(bp, pgno);
        pg->pgno = old;
        pg->pins = 0;
        pg->dirty = 1;
        pg->rec_lsn = old_rec_lsn;
    } else {
        if (old_dirty) {
            map_remove(bp, old);
            bp->evictions++;
            bp->writebacks++;
        }
        if (rc != WDB_BP_OK) {
            map_remove(bp, pgno);
            release_frame(bp, f);
        } else {
            pg->dirty = fresh;
            bp->policy->loaded(bp->replacer, f);
            *out = pg;
        }
    }
    pg->io = 0; /* last: from here on other threads can pin the page */
    pthread_cond_broadcast(&bp->io_done);
    return rc;
}

/* Pin a page that is cached and not on the move, without the pool mutex. */
static wdb_page *pin_cached(wdb_bufpool *bp, wdb_pgno pgno) {
    part *p = part_of(bp, pgno);
    wdb_page *pg = NULL;
    pthread_mutex_lock(&p->mu);
    uint32_t f = map_find(bp, pgno);
    if (f != NIL && !bp->frames[f].io) {
        pg = &bp->frames[f];
        pg->pins++;
        p->hits++;
    }
    pthread_mutex_unlock(&p->mu);
    if (pg) bp->policy->hit(bp->replacer, f);
    return pg;
}

/* With fresh = 1, a page that is not cached is not read but starts zeroed. */
static int fetch(wdb_bufpool *bp, wdb_pgno pgno, int fresh, wdb_page **out) {
    *out = NULL;
    if (pgno == WDB_PGNO_NONE) return WDB_DISK_RANGE;
    if ((*out = pin_cached(bp, pgno)) != NULL) return WDB_BP_OK;
    int rc = WDB_BP_OK;
    pthread_mutex_lock(&bp->mu);
    uint32_t f;
    while ((f = map_find(bp, pgno)) != NIL && bp->frames[f].io)
        pthread_cond_wait(&bp->io_done, &bp->mu); /* then look again: it may be gone */
    if (f != NIL) {
        bp->frames[f].pins++;
        bp->hits++;
        bp->policy->hit(bp->replacer, f);
        *out = &bp->frames[f];
    } else {
        bp->misses++;
        rc = load_page(bp, pgno, fresh, out);
    }
    pthread_mutex_unlock(&bp->mu);
    return rc;
}

int wdb_bp_fetch(wdb_bufpool *bp, wdb_pgno pgno, wdb_page **out) {
    return fetch(bp, pgno, 0, out);
}

/* Forget any cached copy of pgno without writing it. Call with mu held. */
static int drop_page(wdb_bufpool *bp, wdb_pgno pgno) {
    uint32_t f;
    while ((f = map_find(bp, pgno)) != NIL && (bp->frames[f].io || bp->frames[f].flushing))
        pthread_cond_wait(&bp->io_done, &bp->mu);
    if (f == NIL) return WDB_BP_OK;
    if (!take_frame(bp, f)) return WDB_BP_BUSY;
    map_remove(bp, pgno);
    release_frame(bp, f);
    bp->frames[f].io = 0;
    return WDB_BP_OK;
}

int wdb_bp_new(wdb_bufpool *bp, wdb_page **out) {
    *out = NULL;
    wdb_pgno pgno;
    int rc = wdb_disk_alloc(bp->disk, &pgno);
    if (rc != WDB_DISK_OK) return rc;
    pthread_mutex_lock(&bp->mu);
    /* A reused page may still be cached as it was when it was free. */
    rc = drop_page(bp, pgno);
    if (rc == WDB_BP_OK) rc = load_page(bp, pgno, 1, out);
    pthread_mutex_unlock(&bp->mu);
    if (rc != WDB_BP_OK) (void)wdb_disk_free(bp->disk, pgno); /* give it back */
    return rc;
}

int wdb_bp_extend(wdb_bufpool *bp, wdb_page **out) {
    *out = NULL;
    wdb_pgno pgno;
    int rc = wdb_disk_extend(bp->disk, &pgno);
    if (rc != WDB_DISK_OK) return rc;
    pthread_mutex_lock(&bp->mu);
    rc = load_page(bp, pgno, 1, out);
    pthread_mutex_unlock(&bp->mu);
    return rc;
}

int wdb_bp_unpin(wdb_bufpool *bp, wdb_page *pg, int dirty) {
    unsigned pins = pg->pins;
    if (pins == 0) return WDB_DISK_INVAL;
    if (dirty) {
        wdb_page_rlock(pg);
        uint64_t lsn = wdb_get64(pg->data, WDB_PG_LSN);
        wdb_page_runlock(pg);
        pthread_mutex_lock(&bp->mu);
        if (!pg->rec_lsn) pg->rec_lsn = lsn;
        pg->dirty = 1;
        pthread_mutex_unlock(&bp->mu);
    }
    while (!atomic_compare_exchange_weak(&pg->pins, &pins, pins - 1))
        if (pins == 0) return WDB_DISK_INVAL;
    return WDB_BP_OK;
}

int wdb_bp_free_page(wdb_bufpool *bp, wdb_pgno pgno) {
    pthread_mutex_lock(&bp->mu);
    int rc = drop_page(bp, pgno);
    pthread_mutex_unlock(&bp->mu);
    return rc == WDB_BP_OK ? wdb_disk_free(bp->disk, pgno) : rc;
}

int wdb_bp_discard(wdb_bufpool *bp, wdb_pgno pgno) {
    pthread_mutex_lock(&bp->mu);
    int rc = drop_page(bp, pgno);
    pthread_mutex_unlock(&bp->mu);
    return rc;
}

/* Write the dirty pages. Call with flush_mu held: without it, a second flush
 * could find a page marked clean while the first is still writing it, and sync
 * too early. */
static int write_dirty(wdb_bufpool *bp) {
    int result = WDB_BP_OK;
    pthread_mutex_lock(&bp->mu);
    for (uint32_t f = 0; f < bp->nframes; f++) {
        wdb_page *pg = &bp->frames[f];
        while (pg->io) pthread_cond_wait(&bp->io_done, &bp->mu);
        if (!pg->dirty) continue;

        /* Clear dirty before copying: a change made after the copy sets it
         * again at unpin. The pin keeps the page in its frame, so no one
         * else writes it to disk meanwhile. */
        pg->pins++;
        uint64_t rec_lsn = pg->rec_lsn;
        pg->dirty = 0;
        pg->rec_lsn = 0;
        pg->flushing = 1;
        pthread_mutex_unlock(&bp->mu);

        unsigned char image[WDB_PAGE_SIZE]; /* the disk manager stamps its input */
        pthread_rwlock_rdlock(&pg->latch);
        memcpy(image, pg->data, WDB_PAGE_SIZE);
        pthread_rwlock_unlock(&pg->latch);
        int rc = write_page(bp, pg->pgno, image);

        pthread_mutex_lock(&bp->mu);
        if (rc == WDB_BP_OK) {
            bp->writebacks++;
        } else {
            pg->dirty = 1;
            if (rec_lsn) pg->rec_lsn = rec_lsn; /* older than any set meanwhile */
            if (result == WDB_BP_OK) result = rc;
        }
        pg->flushing = 0;
        pg->pins--;
        pthread_cond_broadcast(&bp->io_done);
    }
    pthread_mutex_unlock(&bp->mu);
    return result;
}

int wdb_bp_flush_pages(wdb_bufpool *bp) {
    pthread_mutex_lock(&bp->flush_mu);
    int rc = write_dirty(bp);
    if (rc == WDB_BP_OK) wdb_disk_sync_pages(bp->disk);
    pthread_mutex_unlock(&bp->flush_mu);
    return rc;
}

int wdb_bp_flush_all(wdb_bufpool *bp) {
    pthread_mutex_lock(&bp->flush_mu);
    int result = write_dirty(bp);
    /* The sync also writes the header, so the WAL rule applies to it too. */
    uint64_t lsn = wdb_disk_header_lsn(bp->disk); /* 0 if it never had a logged change */
    int rc = bp->hook && lsn ? bp->hook(bp->hook_ctx, lsn) : 0;
    if (rc == 0) rc = wdb_disk_sync(bp->disk);
    pthread_mutex_unlock(&bp->flush_mu);
    return result != WDB_BP_OK ? result : rc;
}

int wdb_bp_dirty_pages(wdb_bufpool *bp, wdb_dirty_page **out, size_t *n) {
    *n = 0;
    wdb_dirty_page *list = malloc(bp->nframes * sizeof(*list));
    *out = list;
    if (!list) return WDB_BP_NOMEM;
    pthread_mutex_lock(&bp->mu);
    for (size_t i = 0; i < bp->nframes; i++) {
        wdb_page *pg = &bp->frames[i];
        /* Someone may be evicting a dirty page to read another. */
        while (pg->io) pthread_cond_wait(&bp->io_done, &bp->mu);
        if (pg->dirty && pg->rec_lsn) list[(*n)++] = (wdb_dirty_page){ pg->pgno, pg->rec_lsn };
    }
    pthread_mutex_unlock(&bp->mu);
    return WDB_BP_OK;
}

int wdb_bp_set_checkpoint(wdb_bufpool *bp, uint64_t lsn) {
    wdb_disk_set_checkpoint_lsn(bp->disk, lsn);
    return wdb_disk_sync(bp->disk);
}

void wdb_bp_get_stats(wdb_bufpool *bp, wdb_bp_stats *out) {
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&bp->mu);
    out->hits = bp->hits;
    out->misses = bp->misses;
    out->evictions = bp->evictions;
    out->writebacks = bp->writebacks;
    out->frames = bp->nframes;
    for (size_t i = 0; i < bp->nframes; i++) {
        out->resident += bp->frames[i].pgno != WDB_PGNO_NONE;
        out->pinned += bp->frames[i].pins > 0;
        out->dirty += bp->frames[i].dirty != 0;
    }
    pthread_mutex_unlock(&bp->mu);
    for (int i = 0; i < PARTS; i++) {
        pthread_mutex_lock(&bp->parts[i].mu);
        out->hits += bp->parts[i].hits;
        pthread_mutex_unlock(&bp->parts[i].mu);
    }
}

wdb_pgno wdb_bp_root(wdb_bufpool *bp) { return wdb_disk_root(bp->disk); }
uint32_t wdb_bp_tree_height(wdb_bufpool *bp) { return wdb_disk_tree_height(bp->disk); }
void wdb_bp_set_tree(wdb_bufpool *bp, wdb_pgno root, uint32_t height) {
    wdb_disk_set_tree(bp->disk, root, height);
}

uint32_t wdb_bp_page_count(wdb_bufpool *bp) { return wdb_disk_page_count(bp->disk); }

void wdb_bp_get_header(wdb_bufpool *bp, unsigned char *page) {
    wdb_disk_get_header(bp->disk, page);
}
void wdb_bp_set_header(wdb_bufpool *bp, const unsigned char *page) {
    wdb_disk_set_header(bp->disk, page);
}

/* ---------- undo and redo ---------- */

int wdb_bp_restore_header(wdb_bufpool *bp, const unsigned char *page) {
    int rc = WDB_BP_OK;
    /* The pages go first: a flush must not try to write them once they are past
     * the end of the file. */
    wdb_pgno end = wdb_disk_page_count(bp->disk);
    for (wdb_pgno p = wdb_get32(page, WDB_HDR_PAGE_COUNT); p < end; p++) {
        int r = wdb_bp_discard(bp, p);
        if (rc == WDB_BP_OK) rc = r;
    }
    wdb_disk_set_header(bp->disk, page);
    return rc;
}

static void patch(unsigned char *page, const wdb_patch *patches, size_t n) {
    for (size_t i = 0; i < n; i++) memcpy(page + patches[i].off, patches[i].bytes, patches[i].len);
}

int wdb_bp_patch(wdb_bufpool *bp, wdb_pgno pgno, const wdb_patch *patches, size_t n, uint64_t lsn,
                 int flags) {
    for (size_t i = 0; i < n; i++)
        if (patches[i].off > WDB_PAGE_SIZE || patches[i].len > WDB_PAGE_SIZE - patches[i].off)
            return WDB_DISK_INVAL;
    if (pgno == 0) {
        unsigned char header[WDB_PAGE_SIZE];
        wdb_disk_get_header(bp->disk, header);
        if ((flags & WDB_PATCH_REDO) && wdb_get64(header, WDB_HDR_LSN) >= lsn) return WDB_BP_NOT_NEEDED;
        patch(header, patches, n);
        wdb_put64(header, WDB_HDR_LSN, lsn);
        return wdb_bp_restore_header(bp, header);
    }
    wdb_page *pg;
    int rc = fetch(bp, pgno, flags & WDB_PATCH_WHOLE, &pg);
    if (rc != WDB_BP_OK) return rc;
    int skip = (flags & WDB_PATCH_REDO) && wdb_get64(pg->data, WDB_PG_LSN) >= lsn;
    if (!skip) {
        wdb_page_wlock(pg);
        patch(pg->data, patches, n);
        wdb_put64(pg->data, WDB_PG_LSN, lsn);
        wdb_page_wunlock(pg);
    }
    rc = wdb_bp_unpin(bp, pg, !skip);
    return rc == WDB_BP_OK && skip ? WDB_BP_NOT_NEEDED : rc;
}

/* ---------- pinned pages ---------- */

unsigned char *wdb_page_data(wdb_page *pg) { return pg->data; }
wdb_pgno wdb_page_no(const wdb_page *pg) { return pg->pgno; }

void wdb_page_rlock(wdb_page *pg) { pthread_rwlock_rdlock(&pg->latch); }
void wdb_page_runlock(wdb_page *pg) { pthread_rwlock_unlock(&pg->latch); }
void wdb_page_wlock(wdb_page *pg) { pthread_rwlock_wrlock(&pg->latch); }
void wdb_page_wunlock(wdb_page *pg) { pthread_rwlock_unlock(&pg->latch); }
