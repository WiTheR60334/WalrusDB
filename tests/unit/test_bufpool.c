#define _POSIX_C_SOURCE 200809L
#include "../../src/buffer/bufpool.h"
#include "../../src/common/io.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-bufpool-XXXXXX";
static char path[256];

/* A page's body is one 64-bit value repeated, so a half-written page shows. */
static void set_body(unsigned char *data, uint64_t v) {
    data[WDB_PG_TYPE] = WDB_PAGE_LEAF;
    for (unsigned off = WDB_PG_HEADER_SIZE; off < WDB_PAGE_SIZE; off += 8)
        wdb_put64(data, off, v);
}

static int body_is(const unsigned char *data, uint64_t v) {
    for (unsigned off = WDB_PG_HEADER_SIZE; off < WDB_PAGE_SIZE; off += 8)
        if (wdb_get64(data, off) != v) return 0;
    return 1;
}

/* A new data file whose pages 1..npages hold their own page number. */
static wdb_disk *make_disk(const char *name, int npages) {
    snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
    unlink(path); /* from the run with the other policy */
    wdb_disk *d = NULL;
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    int ok = 1;
    for (int i = 1; i <= npages; i++) {
        unsigned char page[WDB_PAGE_SIZE] = { 0 };
        wdb_pgno p = 0;
        ok &= wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == (wdb_pgno)i;
        set_body(page, p);
        ok &= wdb_disk_write(d, p, page) == WDB_DISK_OK;
    }
    CHECK(ok);
    return d;
}

/* Every test of the pool runs with both. */
static const wdb_replacer *policy = &wdb_replacer_lru;

static wdb_bufpool *make_pool(wdb_disk *d, size_t frames) {
    wdb_bufpool *bp = NULL;
    CHECK(wdb_bp_create(d, frames, policy, &bp) == WDB_BP_OK);
    return bp;
}

static wdb_bp_stats stats(wdb_bufpool *bp) {
    wdb_bp_stats s;
    wdb_bp_get_stats(bp, &s);
    return s;
}

/* Fetch and unpin; returns 1 if it was a hit, 0 if a miss, -1 on error. */
static int touch(wdb_bufpool *bp, wdb_pgno p) {
    uint64_t hits = stats(bp).hits;
    wdb_page *pg;
    if (wdb_bp_fetch(bp, p, &pg) != WDB_BP_OK) return -1;
    if (wdb_bp_unpin(bp, pg, 0) != WDB_BP_OK) return -1;
    return stats(bp).hits > hits;
}

/* Fetch a page, overwrite its body and unpin it dirty. */
static int modify(wdb_bufpool *bp, wdb_pgno p, uint64_t v) {
    wdb_page *pg;
    int rc = wdb_bp_fetch(bp, p, &pg);
    if (rc != WDB_BP_OK) return rc;
    wdb_page_wlock(pg);
    set_body(wdb_page_data(pg), v);
    wdb_put64(wdb_page_data(pg), WDB_PG_LSN, v);
    wdb_page_wunlock(pg);
    return wdb_bp_unpin(bp, pg, 1);
}

static int on_disk(wdb_disk *d, wdb_pgno p, uint64_t v) {
    unsigned char page[WDB_PAGE_SIZE];
    return wdb_disk_read(d, p, page) == WDB_DISK_OK && body_is(page, v);
}

/* ---------- tests ---------- */

/* Frames that the test does not want evicted. */
static int take(void *ctx, uint32_t f) { return !((unsigned *)ctx)[f]; }

static void test_lru_replacer(void) {
    const wdb_replacer *lru = &wdb_replacer_lru;
    unsigned pinned[5] = { 0 };
    void *r = lru->create(5);
    CHECK(r != NULL);
    for (uint32_t f = 0; f < 5; f++) lru->loaded(r, f);
    CHECK(lru->victim(r, take, pinned) == 0);
    lru->loaded(r, 0); /* now the newest */
    lru->hit(r, 2);    /* from the middle: 1 3 4 0 2 */
    lru->hit(r, 1);    /* from the end:    3 4 0 2 1 */
    lru->hit(r, 1);    /* the newest already */
    CHECK(lru->victim(r, take, pinned) == 3);
    pinned[3] = pinned[4] = 1;
    CHECK(lru->victim(r, take, pinned) == 0);
    pinned[0] = pinned[2] = 1;
    CHECK(lru->victim(r, take, pinned) == 1);
    pinned[1] = 1;
    CHECK(lru->victim(r, take, pinned) == WDB_NO_FRAME);
    pinned[4] = 0; /* kept its place */
    CHECK(lru->victim(r, take, pinned) == 4);
    lru->destroy(r);
    lru->destroy(NULL);

    unsigned one = 0;
    r = lru->create(1);
    lru->loaded(r, 0);
    lru->hit(r, 0);
    CHECK(lru->victim(r, take, &one) == 0);
    lru->destroy(r);
}

static void test_clock_replacer(void) {
    const wdb_replacer *clock = &wdb_replacer_clock;
    unsigned pinned[5] = { 0 };
    void *r = clock->create(5);
    CHECK(r != NULL);
    for (uint32_t f = 0; f < 5; f++) clock->loaded(r, f);
    clock->hit(r, 0);
    clock->hit(r, 2);
    CHECK(clock->victim(r, take, pinned) == 1); /* used only once; clears 0 */
    clock->loaded(r, 1);
    CHECK(clock->victim(r, take, pinned) == 3); /* clears 2 */
    clock->loaded(r, 3);
    CHECK(clock->victim(r, take, pinned) == 4);
    clock->loaded(r, 4);
    CHECK(clock->victim(r, take, pinned) == 0); /* its second chance is over */
    clock->hit(r, 0);
    clock->loaded(r, 0); /* a new page does not inherit the bit */
    for (uint32_t f = 1; f < 5; f++) clock->hit(r, f);
    CHECK(clock->victim(r, take, pinned) == 0);
    for (uint32_t f = 0; f < 5; f++) clock->hit(r, f); /* all used: a full round, then */
    CHECK(clock->victim(r, take, pinned) == 1);
    for (int f = 0; f < 5; f++) pinned[f] = f != 1;
    CHECK(clock->victim(r, take, pinned) == 1);
    pinned[1] = 1;
    CHECK(clock->victim(r, take, pinned) == WDB_NO_FRAME);
    clock->destroy(r);
    clock->destroy(NULL);
}

static void test_hits_and_misses(void) {
    wdb_disk *d = make_disk("hits.db", 3);
    wdb_bufpool *bp = make_pool(d, 4);
    wdb_page *a, *b;
    CHECK(wdb_bp_fetch(bp, 1, &a) == WDB_BP_OK);
    CHECK(wdb_page_no(a) == 1 && body_is(wdb_page_data(a), 1));
    CHECK(wdb_bp_fetch(bp, 1, &b) == WDB_BP_OK && a == b); /* same frame, two pins */
    CHECK(touch(bp, 2) == 0 && touch(bp, 2) == 1);
    wdb_bp_stats s = stats(bp);
    CHECK(s.hits == 2 && s.misses == 2 && s.evictions == 0);
    CHECK(s.frames == 4 && s.resident == 2 && s.pinned == 1 && s.dirty == 0);

    CHECK(wdb_bp_destroy(bp) == WDB_BP_BUSY); /* still pinned, still usable */
    CHECK(wdb_bp_unpin(bp, a, 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, b, 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, b, 0) == WDB_DISK_INVAL); /* one unpin too many */
    CHECK(wdb_bp_fetch(bp, 0, &a) == WDB_DISK_RANGE);
    CHECK(wdb_bp_fetch(bp, 99, &a) == WDB_DISK_RANGE && a == NULL);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_pinned_page_is_never_evicted(void) {
    wdb_disk *d = make_disk("pinned.db", 50);
    wdb_bufpool *bp = make_pool(d, 4);
    wdb_page *pin[4], *extra;
    for (wdb_pgno p = 1; p <= 3; p++) CHECK(wdb_bp_fetch(bp, p, &pin[p - 1]) == WDB_BP_OK);

    /* Push 47 other pages through the one frame that is left. */
    int ok = 1;
    for (wdb_pgno p = 4; p <= 50; p++) ok &= touch(bp, p) == 0;
    CHECK(ok);
    for (wdb_pgno p = 1; p <= 3; p++) {
        CHECK(wdb_page_no(pin[p - 1]) == p && body_is(wdb_page_data(pin[p - 1]), p));
        CHECK(touch(bp, p) == 1);
    }

    /* With every frame pinned there is no room, and nothing is evicted. */
    CHECK(wdb_bp_fetch(bp, 50, &pin[3]) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 10, &extra) == WDB_BP_FULL && extra == NULL);
    uint32_t pages = wdb_disk_page_count(d);
    CHECK(wdb_bp_new(bp, &extra) == WDB_BP_FULL);
    wdb_disk_stats ds;
    wdb_disk_get_stats(d, &ds);
    CHECK(ds.page_count == pages + 1 && ds.free_pages == 1); /* handed back, not leaked */

    CHECK(wdb_bp_unpin(bp, pin[1], 0) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 10, &extra) == WDB_BP_OK && extra == pin[1]);
    CHECK(wdb_bp_unpin(bp, extra, 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, pin[0], 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, pin[2], 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, pin[3], 0) == WDB_BP_OK);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_eviction_follows_lru_order(void) {
    if (policy != &wdb_replacer_lru) return;
    wdb_disk *d = make_disk("lru.db", 8);
    wdb_bufpool *bp = make_pool(d, 4);
    for (wdb_pgno p = 1; p <= 4; p++) CHECK(touch(bp, p) == 0);
    CHECK(touch(bp, 1) == 1); /* oldest to newest: 2 3 4 1 */
    CHECK(touch(bp, 3) == 1); /* 2 4 1 3 */
    CHECK(touch(bp, 5) == 0); /* evicts 2: 4 1 3 5 */
    CHECK(touch(bp, 6) == 0); /* evicts 4: 1 3 5 6 */
    CHECK(touch(bp, 1) == 1); /* 3 5 6 1 */
    CHECK(touch(bp, 7) == 0); /* evicts 3: 5 6 1 7 */
    CHECK(touch(bp, 5) == 1 && touch(bp, 6) == 1 && touch(bp, 1) == 1 && touch(bp, 7) == 1);
    CHECK(stats(bp).evictions == 3);
    CHECK(touch(bp, 2) == 0); /* 2 was indeed evicted; takes 5's frame */
    CHECK(touch(bp, 5) == 0);

    /* What counts is when a page was last fetched, not when it was unpinned. */
    wdb_page *a, *b;
    CHECK(wdb_bp_fetch(bp, 3, &a) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 4, &b) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, b, 0) == WDB_BP_OK);
    CHECK(wdb_bp_unpin(bp, a, 0) == WDB_BP_OK); /* 2 5 3 4 */
    CHECK(touch(bp, 6) == 0 && touch(bp, 7) == 0 && touch(bp, 8) == 0);
    CHECK(touch(bp, 4) == 1);
    CHECK(touch(bp, 3) == 0);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* Pages used again and again survive a scan of many pages that are used once. */
static void test_clock_keeps_pages_in_use(void) {
    if (policy != &wdb_replacer_clock) return;
    wdb_disk *d = make_disk("clock.db", 40);
    wdb_bufpool *bp = make_pool(d, 8);
    int kept = 0;
    for (wdb_pgno p = 1; p <= 3; p++) CHECK(touch(bp, p) == 0 && touch(bp, p) == 1);
    for (wdb_pgno p = 4; p <= 40; p++) {
        CHECK(touch(bp, p) == 0);
        kept += touch(bp, 1 + p % 3);
    }
    CHECK(kept == 37);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_dirty_page_is_written_before_reuse(void) {
    wdb_disk *d = make_disk("dirty.db", 3);
    wdb_bufpool *bp = make_pool(d, 1);
    CHECK(modify(bp, 1, 111) == WDB_BP_OK);
    CHECK(touch(bp, 1) == 1); /* a later clean unpin must not lose the dirty flag */
    CHECK(stats(bp).dirty == 1);
    CHECK(on_disk(d, 1, 1)); /* not written yet */
    CHECK(touch(bp, 2) == 0); /* reuses the only frame */
    CHECK(on_disk(d, 1, 111));
    CHECK(stats(bp).writebacks == 1);

    wdb_page *pg;
    CHECK(wdb_bp_fetch(bp, 1, &pg) == WDB_BP_OK && body_is(wdb_page_data(pg), 111));
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(stats(bp).evictions == 2 && stats(bp).writebacks == 1); /* clean: no write */
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_flush_and_reopen(void) {
    wdb_disk *d = make_disk("flush.db", 5);
    wdb_bufpool *bp = make_pool(d, 8);
    wdb_page *pg;
    CHECK(wdb_bp_new(bp, &pg) == WDB_BP_OK && wdb_page_no(pg) == 6);
    CHECK(wdb_page_type(wdb_page_data(pg)) == WDB_PAGE_NEW && body_is(wdb_page_data(pg), 0));
    set_body(wdb_page_data(pg), 666);
    CHECK(modify(bp, 2, 222) == WDB_BP_OK);
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK); /* includes page 6, still pinned */
    CHECK(on_disk(d, 2, 222) && on_disk(d, 6, 666));
    CHECK(stats(bp).dirty == 0 && stats(bp).writebacks == 2);
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK && stats(bp).writebacks == 2);
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(modify(bp, 3, 333) == WDB_BP_OK);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK); /* flushes page 3 */
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    CHECK(on_disk(d, 1, 1) && on_disk(d, 2, 222) && on_disk(d, 3, 333) && on_disk(d, 6, 666));
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_free_page(void) {
    wdb_disk *d = make_disk("freepage.db", 3);
    wdb_bufpool *bp = make_pool(d, 4);
    wdb_page *pg;
    CHECK(modify(bp, 2, 222) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 2, &pg) == WDB_BP_OK);
    CHECK(wdb_bp_free_page(bp, 2) == WDB_BP_BUSY);
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(wdb_bp_free_page(bp, 2) == WDB_BP_OK);
    CHECK(wdb_bp_free_page(bp, 2) == WDB_DISK_INVAL); /* double free */
    CHECK(stats(bp).resident == 0 && stats(bp).writebacks == 0);
    CHECK(touch(bp, 2) == 0); /* caches the free page */
    CHECK(wdb_bp_new(bp, &pg) == WDB_BP_OK && wdb_page_no(pg) == 2);
    CHECK(wdb_page_type(wdb_page_data(pg)) == WDB_PAGE_NEW && body_is(wdb_page_data(pg), 0));
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* A page that fails its checksum is reported and does not use up a frame. */
static void test_failed_read_releases_the_frame(void) {
    wdb_disk *d = make_disk("badread.db", 3);
    unsigned char junk = 0xAB;
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0 && wdb_pwrite_full(fd, &junk, 1, 2 * WDB_PAGE_SIZE + 500) == WDB_IO_OK);
    close(fd);
    wdb_bufpool *bp = make_pool(d, 1);
    wdb_page *pg;
    for (int i = 0; i < 3; i++) CHECK(wdb_bp_fetch(bp, 2, &pg) == WDB_DISK_CORRUPT);
    CHECK(stats(bp).resident == 0 && stats(bp).pinned == 0);
    CHECK(modify(bp, 1, 111) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 2, &pg) == WDB_DISK_CORRUPT); /* page 1 written out first */
    CHECK(on_disk(d, 1, 111));
    CHECK(touch(bp, 3) == 0);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

struct hook_state { uint64_t lsn; int calls, result, written_too_early; wdb_disk *d; };

static int wal_hook(void *ctx, uint64_t lsn) {
    struct hook_state *h = ctx;
    h->calls++;
    h->lsn = lsn;
    h->written_too_early |= !on_disk(h->d, 1, 1);
    return h->result;
}

static uint64_t disk_syncs(wdb_disk *d) {
    wdb_disk_stats s;
    wdb_disk_get_stats(d, &s);
    return s.syncs;
}

/* The log hook runs before the write, and if it fails the page is kept. */
static void test_wal_hook(void) {
    wdb_disk *d = make_disk("wal.db", 3);
    wdb_bufpool *bp = make_pool(d, 1);
    struct hook_state h = { .d = d, .result = -77 };
    wdb_bp_set_wal_hook(bp, wal_hook, &h);
    CHECK(modify(bp, 1, 111) == WDB_BP_OK);
    CHECK(h.calls == 0);
    wdb_page *pg;
    CHECK(wdb_bp_fetch(bp, 2, &pg) == -77);
    CHECK(wdb_bp_flush_all(bp) == -77);
    CHECK(h.calls == 2 && h.lsn == 111);
    CHECK(on_disk(d, 1, 1));   /* nothing was written */
    CHECK(touch(bp, 1) == 1 && stats(bp).dirty == 1); /* and nothing was lost */
    h.result = 0;
    CHECK(touch(bp, 2) == 0);
    CHECK(h.calls == 3 && !h.written_too_early && on_disk(d, 1, 111));

    /* the file header follows the same rule */
    unsigned char header[WDB_PAGE_SIZE];
    wdb_bp_get_header(bp, header);
    wdb_put64(header, WDB_HDR_LSN, 222);
    wdb_bp_set_header(bp, header);
    h.result = -77;
    uint64_t syncs = disk_syncs(d);
    CHECK(wdb_bp_flush_all(bp) == -77 && h.calls == 4 && h.lsn == 222 && disk_syncs(d) == syncs);
    h.result = 0;
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK && h.calls == 5 && disk_syncs(d) > syncs);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* Is the only dirty page pgno, with this rec_lsn? */
static int only_dirty(wdb_bufpool *bp, wdb_pgno pgno, uint64_t rec_lsn) {
    wdb_dirty_page *list;
    size_t n;
    int ok = wdb_bp_dirty_pages(bp, &list, &n) == WDB_BP_OK &&
             (pgno ? n == 1 && list[0].pgno == pgno && list[0].rec_lsn == rec_lsn : n == 0);
    free(list);
    return ok;
}

/* The list of dirty pages says since when each one is, whatever goes wrong. */
static void test_dirty_pages(void) {
    wdb_disk *d = make_disk("dirtylist.db", 3);
    wdb_bufpool *bp = make_pool(d, 1);
    struct hook_state h = { .d = d, .result = -77 };
    wdb_bp_set_wal_hook(bp, wal_hook, &h);
    wdb_page *pg;
    CHECK(only_dirty(bp, 0, 0));
    CHECK(modify(bp, 1, 100) == WDB_BP_OK && only_dirty(bp, 1, 100));
    CHECK(modify(bp, 1, 200) == WDB_BP_OK && only_dirty(bp, 1, 100));
    CHECK(touch(bp, 1) == 1 && only_dirty(bp, 1, 100));
    CHECK(wdb_bp_fetch(bp, 2, &pg) == -77 && only_dirty(bp, 1, 100)); /* failed eviction */
    CHECK(wdb_bp_flush_pages(bp) == -77 && only_dirty(bp, 1, 100));   /* failed flush */
    CHECK(wdb_bp_flush_all(bp) == -77 && only_dirty(bp, 1, 100));
    h.result = 0;
    CHECK(wdb_bp_flush_pages(bp) == WDB_BP_OK && only_dirty(bp, 0, 0) && on_disk(d, 1, 200));
    CHECK(modify(bp, 1, 300) == WDB_BP_OK && only_dirty(bp, 1, 300));
    CHECK(wdb_bp_fetch(bp, 2, &pg) == WDB_BP_OK && only_dirty(bp, 0, 0));
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

struct lister { wdb_bufpool *bp; atomic_int in_hook, listed, ok, may_go; };

static int slow_hook(void *ctx, uint64_t lsn) {
    struct lister *l = ctx;
    (void)lsn;
    atomic_store(&l->in_hook, 1);
    while (!atomic_load(&l->may_go)) sched_yield();
    return 0;
}

static void *list_dirty(void *arg) {
    struct lister *l = arg;
    while (!atomic_load(&l->in_hook)) sched_yield();
    atomic_store(&l->ok, only_dirty(l->bp, 0, 0));
    atomic_store(&l->listed, 1);
    return NULL;
}

static void *let_go(void *arg) {
    struct lister *l = arg;
    while (!atomic_load(&l->in_hook)) sched_yield();
    nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    if (atomic_load(&l->listed)) atomic_store(&l->ok, -1); /* too early: not on disk yet */
    atomic_store(&l->may_go, 1);
    return NULL;
}

/* A page on its way out is not called clean before it has been written. */
static void test_dirty_pages_waits_for_eviction(void) {
    wdb_disk *d = make_disk("evicting.db", 2);
    wdb_bufpool *bp = make_pool(d, 1);
    struct lister l = { .bp = bp };
    wdb_bp_set_wal_hook(bp, slow_hook, &l);
    CHECK(modify(bp, 1, 111) == WDB_BP_OK);
    pthread_t a, b;
    CHECK(pthread_create(&a, NULL, list_dirty, &l) == 0);
    CHECK(pthread_create(&b, NULL, let_go, &l) == 0);
    CHECK(touch(bp, 2) == 0);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK(atomic_load(&l.listed) && atomic_load(&l.ok) == 1);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_patch(void) {
    wdb_disk *d = make_disk("patch.db", 3);
    wdb_bufpool *bp = make_pool(d, 4);
    static unsigned char bytes[WDB_PAGE_SIZE];
    memset(bytes, 0x5A, sizeof(bytes));
    wdb_patch two[] = { { 100, 3, bytes }, { 4090, 6, bytes } }, bad = { 4090, 7, bytes };
    wdb_page *pg;
    CHECK(modify(bp, 1, 50) == WDB_BP_OK);
    CHECK(wdb_bp_patch(bp, 1, two, 2, 40, WDB_PATCH_REDO) == WDB_BP_NOT_NEEDED);
    CHECK(wdb_bp_patch(bp, 1, two, 2, 50, WDB_PATCH_REDO) == WDB_BP_NOT_NEEDED);
    CHECK(wdb_bp_patch(bp, 1, &bad, 1, 60, 0) == WDB_DISK_INVAL);
    CHECK(wdb_bp_patch(bp, 9, two, 2, 60, 0) == WDB_DISK_RANGE);
    CHECK(wdb_bp_fetch(bp, 1, &pg) == WDB_BP_OK && body_is(wdb_page_data(pg), 50));
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);
    CHECK(wdb_bp_patch(bp, 1, two, 2, 60, WDB_PATCH_REDO) == WDB_BP_OK);
    CHECK(wdb_bp_fetch(bp, 1, &pg) == WDB_BP_OK);
    const unsigned char *p = wdb_page_data(pg);
    CHECK(wdb_get64(p, WDB_PG_LSN) == 60 && memcmp(p + 100, bytes, 3) == 0 && p[103] != 0x5A &&
          p[99] != 0x5A && memcmp(p + 4090, bytes, 6) == 0);
    CHECK(wdb_bp_unpin(bp, pg, 0) == WDB_BP_OK);

    /* a whole page needs no readable old one */
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0 && wdb_pwrite_full(fd, bytes, 100, 3 * WDB_PAGE_SIZE) == WDB_IO_OK);
    close(fd);
    wdb_patch whole = { WDB_PG_HEADER_SIZE, WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE, bytes };
    CHECK(wdb_bp_patch(bp, 3, two, 2, 70, WDB_PATCH_REDO) == WDB_DISK_CORRUPT);
    CHECK(wdb_bp_patch(bp, 3, &whole, 1, 70, WDB_PATCH_REDO | WDB_PATCH_WHOLE) == WDB_BP_OK);
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK);

    /* a header that counts fewer pages takes the others out of the pool */
    unsigned char count[4];
    wdb_put32(count, 0, 2);
    wdb_patch shorter = { WDB_HDR_PAGE_COUNT, 4, count };
    CHECK(wdb_bp_patch(bp, 0, &shorter, 1, 80, 0) == WDB_BP_OK && wdb_bp_page_count(bp) == 2);
    CHECK(wdb_bp_patch(bp, 0, &shorter, 1, 80, WDB_PATCH_REDO) == WDB_BP_NOT_NEEDED);
    CHECK(stats(bp).resident == 1 && wdb_bp_fetch(bp, 3, &pg) == WDB_DISK_RANGE);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

struct racer { wdb_bufpool *bp; int calls; };

static int modify_during_write(void *ctx, uint64_t lsn) {
    struct racer *r = ctx;
    (void)lsn;
    return r->calls++ == 0 ? modify(r->bp, 1, 222) : 0;
}

/* A change made while a flush is writing the same page is not marked clean by
 * that flush. The log hook runs at exactly that moment. */
static void test_change_during_flush_stays_dirty(void) {
    wdb_disk *d = make_disk("race.db", 2);
    wdb_bufpool *bp = make_pool(d, 2);
    struct racer r = { .bp = bp };
    wdb_bp_set_wal_hook(bp, modify_during_write, &r);
    CHECK(modify(bp, 1, 111) == WDB_BP_OK);
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK);
    CHECK(on_disk(d, 1, 111) && stats(bp).dirty == 1);
    CHECK(wdb_bp_flush_all(bp) == WDB_BP_OK);
    CHECK(on_disk(d, 1, 222) && stats(bp).dirty == 0);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* ---------- threads ---------- */

#define THREADS 8
#define OPS 4000
#define PAGES 64
#define FRAMES 12 /* far fewer than PAGES, so evictions are constant */

struct worker { wdb_bufpool *bp; uint64_t rng; uint64_t adds; int errors; };
static atomic_int stop_flusher;

static uint64_t next_random(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

/* Random pages: half the time check the page is whole, half the time add 1. */
static void *worker_main(void *arg) {
    struct worker *w = arg;
    for (int i = 0; i < OPS; i++) {
        uint64_t r = next_random(&w->rng);
        wdb_pgno p = (wdb_pgno)(1 + (r >> 8) % PAGES);
        wdb_page *pg;
        if (wdb_bp_fetch(w->bp, p, &pg) != WDB_BP_OK) { w->errors++; continue; }
        if (wdb_page_no(pg) != p) w->errors++;
        int write = r & 1;
        if (write) wdb_page_wlock(pg);
        else wdb_page_rlock(pg);
        unsigned char *data = wdb_page_data(pg);
        uint64_t v = wdb_get64(data, WDB_PG_HEADER_SIZE);
        if (!body_is(data, v)) w->errors++;
        if (write) {
            set_body(data, v + 1);
            w->adds++;
            wdb_page_wunlock(pg);
        } else {
            wdb_page_runlock(pg);
        }
        if (wdb_bp_unpin(w->bp, pg, write) != WDB_BP_OK) w->errors++;
    }
    return NULL;
}

static void *flusher_main(void *arg) {
    struct worker *w = arg;
    while (!atomic_load(&stop_flusher))
        if (wdb_bp_flush_all(w->bp) != WDB_BP_OK) w->errors++;
    return NULL;
}

/* 8 threads on random pages with a flush running alongside: no torn page and
 * no lost update, in memory or on disk. */
static void test_concurrent_random_pages(void) {
    wdb_disk *d = make_disk("threads.db", PAGES);
    wdb_bufpool *bp = make_pool(d, FRAMES);
    pthread_t th[THREADS], flusher;
    struct worker w[THREADS], fw = { .bp = bp };
    atomic_store(&stop_flusher, 0);
    CHECK(pthread_create(&flusher, NULL, flusher_main, &fw) == 0);
    for (int i = 0; i < THREADS; i++) {
        w[i] = (struct worker){ .bp = bp, .rng = 0x9e3779b97f4a7c15ull * (uint64_t)(i + 1) };
        CHECK(pthread_create(&th[i], NULL, worker_main, &w[i]) == 0);
    }
    uint64_t want = PAGES * (PAGES + 1) / 2; /* the pages start as 1..PAGES */
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].errors == 0);
        want += w[i].adds;
    }
    atomic_store(&stop_flusher, 1);
    pthread_join(flusher, NULL);
    CHECK(fw.errors == 0);

    wdb_bp_stats s = stats(bp);
    CHECK(s.hits + s.misses == THREADS * OPS);
    CHECK(s.pinned == 0 && s.resident == FRAMES);
    CHECK(s.evictions == s.misses - FRAMES);
    CHECK(wdb_bp_destroy(bp) == WDB_BP_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    uint64_t total = 0;
    for (wdb_pgno p = 1; p <= PAGES; p++) {
        unsigned char page[WDB_PAGE_SIZE];
        CHECK(wdb_disk_read(d, p, page) == WDB_DISK_OK);
        total += wdb_get64(page, WDB_PG_HEADER_SIZE);
    }
    CHECK(total == want);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_lru_replacer);
    RUN(test_clock_replacer);
    const wdb_replacer *policies[] = { &wdb_replacer_lru, &wdb_replacer_clock };
    for (int i = 0; i < 2; i++) {
        policy = policies[i];
        printf("with %s:\n", policy->name);
        RUN(test_hits_and_misses);
        RUN(test_pinned_page_is_never_evicted);
        RUN(test_eviction_follows_lru_order);
        RUN(test_clock_keeps_pages_in_use);
        RUN(test_dirty_page_is_written_before_reuse);
        RUN(test_flush_and_reopen);
        RUN(test_free_page);
        RUN(test_failed_read_releases_the_frame);
        RUN(test_wal_hook);
        RUN(test_dirty_pages);
        RUN(test_dirty_pages_waits_for_eviction);
        RUN(test_patch);
        RUN(test_change_during_flush_stays_dirty);
        RUN(test_concurrent_random_pages);
    }

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_bufpool");
}
