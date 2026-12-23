/* Disk manager: the data file as an array of 4 KB pages.
 *
 * Owns page 0 (the file header) and the free list. Every other page belongs
 * to the layers above, except for two fields the disk manager stamps on every
 * write and checks on every read:
 *   - page_id  (WDB_PG_ID):       catches a page read from the wrong place
 *   - checksum (WDB_PG_CHECKSUM): CRC32 of the page, catches torn and corrupted
 *                                 pages
 *
 * Thread safety: reads and writes of different pages may run concurrently.
 * Allocation, freeing and header changes are serialized internally. Writing
 * the same page from two threads at once is the caller's bug (the buffer pool
 * prevents it with per-frame latches).
 *
 * Durability: writes go to the OS cache. Nothing is durable until
 * wdb_disk_sync returns, and a failed sync stops the process
 * (wdb_sync_or_die). Header and free-list changes are written by wdb_disk_sync
 * and wdb_disk_close.
 */
#ifndef WALRUS_DISK_H
#define WALRUS_DISK_H

#include <stdint.h>

#include "page.h"

typedef struct wdb_disk wdb_disk;

/* Return codes. */
#define WDB_DISK_OK       0
#define WDB_DISK_IO      -1 /* a system call failed; errno is set */
#define WDB_DISK_CORRUPT -2 /* bad checksum, wrong page id, bad header or short file */
#define WDB_DISK_RANGE   -3 /* page number is 0 or past the end of the file */
#define WDB_DISK_INVAL   -4 /* invalid argument, e.g. freeing a page that is already free */
#define WDB_DISK_BUSY    -5 /* another handle already has this file open */
#define WDB_DISK_FULL    -6 /* the file has reached the 2^32 - 1 page limit */

/* Flags for wdb_disk_open. */
#define WDB_DISK_CREATE 1 /* create the file if it does not exist */

typedef struct {
    uint64_t reads, writes, allocs, frees, syncs, checksum_errors;
    uint32_t page_count, free_pages;
    int freelist_dropped; /* 1 if the free list was malformed at open and dropped */
} wdb_disk_stats;

/* Open (or with WDB_DISK_CREATE, create) the data file at path. An existing
 * file must have a valid header. Takes an exclusive lock on the file, so a
 * second open of the same file fails with WDB_DISK_BUSY until the first is
 * closed. */
int wdb_disk_open(const char *path, int flags, wdb_disk **out);

/* Write the header if it changed, sync, release the lock and free d. Returns
 * WDB_DISK_OK or WDB_DISK_IO. A failed sync stops the process. */
int wdb_disk_close(wdb_disk *d);

/* Release the lock and free d without writing anything. */
void wdb_disk_abandon(wdb_disk *d);

/* Read page pgno into buf (WDB_PAGE_SIZE bytes) and verify its page id and
 * checksum. Page 0 cannot be read this way. */
int wdb_disk_read(wdb_disk *d, wdb_pgno pgno, void *buf);

/* Write buf (WDB_PAGE_SIZE bytes) to page pgno. Stamps the page id and the
 * checksum into buf before writing, so buf is modified. */
int wdb_disk_write(wdb_disk *d, wdb_pgno pgno, void *buf);

/* Allocate a page: reuse the most recently freed page if there is one,
 * otherwise grow the file. The page reads back as WDB_PAGE_NEW with an all-zero
 * body. */
int wdb_disk_alloc(wdb_disk *d, wdb_pgno *out);

/* Allocate a page at the end of the file, even if there are free ones. Only the
 * header and bytes past the old end change, so putting the old header back
 * undoes it. */
int wdb_disk_extend(wdb_disk *d, wdb_pgno *out);

/* Return a page to the free list. Freeing page 0, a page past the end, or a
 * page that is already free fails with WDB_DISK_INVAL / WDB_DISK_RANGE. */
int wdb_disk_free(wdb_disk *d, wdb_pgno pgno);

/* Make every write so far durable: data pages first, then the header if it
 * changed. A failed sync stops the process. Returns WDB_DISK_OK or
 * WDB_DISK_IO (a header write failed before any sync). */
int wdb_disk_sync(wdb_disk *d);

/* Make the pages written so far durable, but leave the header alone. */
void wdb_disk_sync_pages(wdb_disk *d);

/* Header fields owned by the layers above. Setters mark the header dirty;
 * the change is durable after the next wdb_disk_sync. */
wdb_pgno wdb_disk_root(wdb_disk *d);
uint32_t wdb_disk_tree_height(wdb_disk *d);
/* Root and height change together, so a sync never saves one without the
 * other. */
void     wdb_disk_set_tree(wdb_disk *d, wdb_pgno root, uint32_t height);
uint64_t wdb_disk_checkpoint_lsn(wdb_disk *d);
void     wdb_disk_set_checkpoint_lsn(wdb_disk *d, uint64_t lsn);

/* The header as a page image (WDB_PAGE_SIZE bytes, laid out as in page.h), so
 * that changes to it can be logged and undone like changes to any other page.
 * Setting it replaces every field: the caller must know that nothing else is
 * changing the header. */
void     wdb_disk_get_header(wdb_disk *d, unsigned char *page);
void     wdb_disk_set_header(wdb_disk *d, const unsigned char *page);
uint64_t wdb_disk_header_lsn(wdb_disk *d);

uint32_t wdb_disk_page_count(wdb_disk *d);
void     wdb_disk_get_stats(wdb_disk *d, wdb_disk_stats *out);

/* Checksum helpers, shared with offline tools such as walrus-check. */
uint32_t wdb_page_checksum(const void *page);   /* pages 1.. */
uint32_t wdb_header_checksum(const void *page); /* page 0 */

/* Human-readable name of a WDB_DISK_* code. */
const char *wdb_disk_strerror(int rc);

#endif
