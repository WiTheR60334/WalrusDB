/* Buffer pool: a fixed number of 4 KB frames caching pages of the data file.
 *
 * Usage:
 *
 *   wdb_page *pg;
 *   wdb_bp_fetch(bp, pgno, &pg);     pin: pg cannot be evicted from here on
 *   wdb_page_wlock(pg);              latch: exclusive access to the bytes
 *   ... change wdb_page_data(pg) ...
 *   wdb_page_wunlock(pg);
 *   wdb_bp_unpin(bp, pg, 1);         1 = I changed it
 *
 * Rules for callers:
 *   - Touch a page's bytes only while holding its latch (shared to read,
 *     exclusive to change), and release the latch before unpinning.
 *   - Do not call wdb_bp_flush_all while holding any latch.
 *   - The first 4 bytes (page_id) and the checksum field belong to the disk
 *     manager; it stamps them on every write.
 *
 * Thread-safe. Disk reads and eviction writes happen outside every mutex, so a
 * slow miss does not block hits on other pages. Hits on different pages do not
 * block each other either, with the CLOCK policy (see replacer.h).
 */
#ifndef WALRUS_BUFPOOL_H
#define WALRUS_BUFPOOL_H

#include <stddef.h>
#include <stdint.h>

#include "../storage/disk.h"
#include "replacer.h"

typedef struct wdb_bufpool wdb_bufpool;
typedef struct wdb_page wdb_page; /* a pinned frame */

/* Functions return WDB_DISK_* codes, or one of these. */
#define WDB_BP_OK     WDB_DISK_OK
#define WDB_BP_FULL  -20 /* every frame is pinned (or being loaded) */
#define WDB_BP_BUSY  -21 /* the page, or a page in the pool, is still pinned */
#define WDB_BP_NOMEM -22

typedef struct {
    uint64_t hits, misses;
    uint64_t evictions;  /* pages pushed out to make room */
    uint64_t writebacks; /* dirty pages written, by eviction or by a flush */
    size_t frames, resident, pinned, dirty;
} wdb_bp_stats;

/* The WAL rule. Called with a dirty page's page_lsn before that page (or the
 * file header) is written to the data file. It must return 0 only once the log
 * is durable up to and including the record at that LSN; any other value stops
 * the write and is returned to the caller. */
typedef int (*wdb_wal_hook)(void *ctx, uint64_t page_lsn);

/* The pool uses disk but does not own it: destroy the pool first. policy is
 * &wdb_replacer_clock or &wdb_replacer_lru. */
int wdb_bp_create(wdb_disk *disk, size_t nframes, const wdb_replacer *policy, wdb_bufpool **out);

/* Set before other threads use the pool. NULL removes the hook. */
void wdb_bp_set_wal_hook(wdb_bufpool *bp, wdb_wal_hook hook, void *ctx);

/* Flush everything and free the pool. If any page is still pinned, returns
 * WDB_BP_BUSY and the pool stays usable. If the flush fails, the pool is freed
 * anyway and the error is returned. No other thread may be using the pool. */
int wdb_bp_destroy(wdb_bufpool *bp);

/* Free the pool without writing anything: changes since the last flush are
 * lost. No page may be pinned. */
void wdb_bp_abandon(wdb_bufpool *bp);

/* Pin page pgno, reading it from disk if it is not cached. */
int wdb_bp_fetch(wdb_bufpool *bp, wdb_pgno pgno, wdb_page **out);

/* Allocate a new page and pin it. It starts dirty, and zeroed except for its
 * page id, so its type is WDB_PAGE_NEW. */
int wdb_bp_new(wdb_bufpool *bp, wdb_page **out);

/* The same, but always at the end of the file, never from the free list. If it
 * fails the file header may count one page too many: the caller restores the
 * header it had before. */
int wdb_bp_extend(wdb_bufpool *bp, wdb_page **out);

/* Drop one pin. Pass dirty = 1 if the page was changed while pinned; a page with
 * a page_lsn may be changed only once per pin. Unlatch it first. Returns
 * WDB_DISK_INVAL if the page was not pinned. */
int wdb_bp_unpin(wdb_bufpool *bp, wdb_page *pg, int dirty);

/* Drop page pgno from the pool without writing it, and return it to the disk
 * manager's free list. Fails with WDB_BP_BUSY if it is pinned. The change goes
 * straight to the data file and is not logged. */
int wdb_bp_free_page(wdb_bufpool *bp, wdb_pgno pgno);

/* Drop page pgno from the pool without writing it, leaving the file as it is.
 * Fails with WDB_BP_BUSY if it is pinned. */
int wdb_bp_discard(wdb_bufpool *bp, wdb_pgno pgno);

/* Write every page that was dirty when the call started, then sync the data
 * file. */
int wdb_bp_flush_all(wdb_bufpool *bp);

/* The same, except that the file header is not written. Other threads may go on
 * changing pages, and even discard them. */
int wdb_bp_flush_pages(wdb_bufpool *bp);

/* A page that may be newer in the pool than on disk. */
typedef struct {
    wdb_pgno pgno;
    uint64_t rec_lsn; /* page_lsn of the first change that may be missing on disk */
} wdb_dirty_page;

/* List the dirty pages that have a page_lsn. *out is malloc'ed. No other thread
 * may be changing pages. A page that is not listed has been written, though it
 * may still need a sync. */
int wdb_bp_dirty_pages(wdb_bufpool *bp, wdb_dirty_page **out, size_t *n);

/* New bytes for part of a page. */
typedef struct {
    unsigned off, len;
    const unsigned char *bytes;
} wdb_patch;

#define WDB_PATCH_WHOLE 1 /* the patches cover the page: do not read the old one */
#define WDB_PATCH_REDO  2 /* if page_lsn is lsn or more, only return WDB_BP_NOT_NEEDED */
#define WDB_BP_NOT_NEEDED 1

/* Apply patches to page pgno and set its page_lsn, all in one step. Page 0 is the
 * file header. If that makes the file shorter, the pages cut off leave the pool. */
int wdb_bp_patch(wdb_bufpool *bp, wdb_pgno pgno, const wdb_patch *patches, size_t n, uint64_t lsn,
                 int flags);

/* Put an older header back; the pages it does not count leave the pool. */
int wdb_bp_restore_header(wdb_bufpool *bp, const unsigned char *page);

/* Record lsn in the file header as the point where recovery starts reading the
 * log, and sync: the pages first, then the header. */
int wdb_bp_set_checkpoint(wdb_bufpool *bp, uint64_t lsn);

void wdb_bp_get_stats(wdb_bufpool *bp, wdb_bp_stats *out);

/* The B+tree's root page and height, kept in the data file header. */
wdb_pgno wdb_bp_root(wdb_bufpool *bp);
uint32_t wdb_bp_tree_height(wdb_bufpool *bp);
void     wdb_bp_set_tree(wdb_bufpool *bp, wdb_pgno root, uint32_t height);

uint32_t wdb_bp_page_count(wdb_bufpool *bp); /* pages in the file, header included */

/* The whole file header (page 0) as a page image; see disk.h. */
void wdb_bp_get_header(wdb_bufpool *bp, unsigned char *page);
void wdb_bp_set_header(wdb_bufpool *bp, const unsigned char *page);

/* ---- pinned pages ---- */
unsigned char *wdb_page_data(wdb_page *pg);
wdb_pgno       wdb_page_no(const wdb_page *pg);

void wdb_page_rlock(wdb_page *pg);
void wdb_page_runlock(wdb_page *pg);
void wdb_page_wlock(wdb_page *pg);
void wdb_page_wunlock(wdb_page *pg);

#endif
