#define _DEFAULT_SOURCE /* flock */
#include "disk.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/failpoint.h"
#include "../common/io.h"
#include "crc32.h"

#define MAX_PAGES 0xFFFFFFFFu

struct wdb_disk {
    int fd;

    /* Header fields, guarded by mu. page_count is also atomic so that reads
     * and writes can range-check without taking the mutex. */
    pthread_mutex_t mu;
    atomic_uint page_count;
    wdb_pgno freelist_head;
    wdb_pgno root_page;
    uint32_t tree_height;
    uint64_t checkpoint_lsn;
    uint32_t free_pages;
    uint64_t header_lsn;
    int header_dirty;
    int freelist_dropped; /* the free list was malformed at open and dropped */

    atomic_uint_fast64_t reads, writes, allocs, frees, syncs, checksum_errors;
};

/* ---------- checksums ---------- */

static uint32_t checksum_skipping(const void *page, unsigned field) {
    static const unsigned char zeros[4] = { 0 };
    const unsigned char *p = page;
    uint32_t c = wdb_crc32_update(0, p, field);
    c = wdb_crc32_update(c, zeros, 4);
    return wdb_crc32_update(c, p + field + 4, WDB_PAGE_SIZE - field - 4);
}

uint32_t wdb_page_checksum(const void *page) {
    return checksum_skipping(page, WDB_PG_CHECKSUM);
}

uint32_t wdb_header_checksum(const void *page) {
    return checksum_skipping(page, WDB_HDR_CHECKSUM);
}

const char *wdb_disk_strerror(int rc) {
    switch (rc) {
    case WDB_DISK_OK: return "ok";
    case WDB_DISK_IO: return "I/O error";
    case WDB_DISK_CORRUPT: return "corrupt page or header";
    case WDB_DISK_RANGE: return "page number out of range";
    case WDB_DISK_INVAL: return "invalid argument";
    case WDB_DISK_BUSY: return "database file is already open";
    case WDB_DISK_FULL: return "database file is full";
    default: return "unknown error";
    }
}

/* ---------- raw page I/O ---------- */

static int write_raw(wdb_disk *d, wdb_pgno pgno, void *buf) {
    wdb_put32(buf, WDB_PG_ID, pgno);
    wdb_put32(buf, WDB_PG_CHECKSUM, wdb_page_checksum(buf));
    if (wdb_pwrite_full(d->fd, buf, WDB_PAGE_SIZE, (off_t)pgno * WDB_PAGE_SIZE) != WDB_IO_OK)
        return WDB_DISK_IO;
    atomic_fetch_add(&d->writes, 1);
    return WDB_DISK_OK;
}

static int read_raw(wdb_disk *d, wdb_pgno pgno, void *buf) {
    int rc = wdb_pread_full(d->fd, buf, WDB_PAGE_SIZE, (off_t)pgno * WDB_PAGE_SIZE);
    if (rc == WDB_IO_ERR) return WDB_DISK_IO;
    atomic_fetch_add(&d->reads, 1);
    if (rc == WDB_IO_SHORT) return WDB_DISK_CORRUPT; /* file shorter than the header says */
    if (wdb_get32(buf, WDB_PG_ID) != pgno ||
        wdb_get32(buf, WDB_PG_CHECKSUM) != wdb_page_checksum(buf)) {
        atomic_fetch_add(&d->checksum_errors, 1);
        return WDB_DISK_CORRUPT;
    }
    return WDB_DISK_OK;
}

static void format_page(void *buf, uint8_t type, wdb_pgno link) {
    memset(buf, 0, WDB_PAGE_SIZE);
    ((unsigned char *)buf)[WDB_PG_TYPE] = type;
    wdb_put32(buf, WDB_PG_LINK, link);
}

/* ---------- header ---------- */

static void build_header(wdb_disk *d, unsigned char *buf) {
    memset(buf, 0, WDB_PAGE_SIZE);
    memcpy(buf + WDB_HDR_MAGIC, WDB_MAGIC, 8);
    wdb_put32(buf, WDB_HDR_VERSION, WDB_FORMAT_VERSION);
    wdb_put32(buf, WDB_HDR_PAGE_SIZE, WDB_PAGE_SIZE);
    wdb_put32(buf, WDB_HDR_PAGE_COUNT, atomic_load(&d->page_count));
    wdb_put32(buf, WDB_HDR_FREELIST_HEAD, d->freelist_head);
    wdb_put32(buf, WDB_HDR_ROOT_PAGE, d->root_page);
    wdb_put32(buf, WDB_HDR_TREE_HEIGHT, d->tree_height);
    wdb_put64(buf, WDB_HDR_CHECKPOINT_LSN, d->checkpoint_lsn);
    wdb_put32(buf, WDB_HDR_FREE_PAGES, d->free_pages);
    wdb_put64(buf, WDB_HDR_LSN, d->header_lsn);
    wdb_put32(buf, WDB_HDR_CHECKSUM, wdb_header_checksum(buf));
}

static int write_header_locked(wdb_disk *d) {
    unsigned char buf[WDB_PAGE_SIZE];
    build_header(d, buf);
    if (wdb_pwrite_full(d->fd, buf, WDB_PAGE_SIZE, 0) != WDB_IO_OK) return WDB_DISK_IO;
    atomic_fetch_add(&d->writes, 1);
    return WDB_DISK_OK;
}

static void parse_header(wdb_disk *d, const unsigned char *buf) {
    atomic_store(&d->page_count, wdb_get32(buf, WDB_HDR_PAGE_COUNT));
    d->freelist_head = wdb_get32(buf, WDB_HDR_FREELIST_HEAD);
    d->root_page = wdb_get32(buf, WDB_HDR_ROOT_PAGE);
    d->tree_height = wdb_get32(buf, WDB_HDR_TREE_HEIGHT);
    d->checkpoint_lsn = wdb_get64(buf, WDB_HDR_CHECKPOINT_LSN);
    d->free_pages = wdb_get32(buf, WDB_HDR_FREE_PAGES);
    d->header_lsn = wdb_get64(buf, WDB_HDR_LSN);
}

static int load_header(wdb_disk *d, off_t file_size) {
    unsigned char buf[WDB_PAGE_SIZE];
    int rc = wdb_pread_full(d->fd, buf, WDB_PAGE_SIZE, 0);
    if (rc == WDB_IO_ERR) return WDB_DISK_IO;
    if (rc == WDB_IO_SHORT) return WDB_DISK_CORRUPT;
    if (memcmp(buf + WDB_HDR_MAGIC, WDB_MAGIC, 8) != 0) return WDB_DISK_CORRUPT;
    if (wdb_get32(buf, WDB_HDR_CHECKSUM) != wdb_header_checksum(buf)) {
        atomic_fetch_add(&d->checksum_errors, 1);
        return WDB_DISK_CORRUPT;
    }
    if (wdb_get32(buf, WDB_HDR_VERSION) != WDB_FORMAT_VERSION ||
        wdb_get32(buf, WDB_HDR_PAGE_SIZE) != WDB_PAGE_SIZE)
        return WDB_DISK_CORRUPT;

    uint32_t count = wdb_get32(buf, WDB_HDR_PAGE_COUNT);
    if (count < 1 || (off_t)count * WDB_PAGE_SIZE > file_size) return WDB_DISK_CORRUPT;
    parse_header(d, buf);
    if (d->freelist_head >= count || d->root_page >= count) return WDB_DISK_CORRUPT;
    return WDB_DISK_OK;
}

/* Walk the free list once at open to count free pages and prove the list is
 * well formed: every entry in range, marked free, valid checksum, no cycle.
 *
 * Reusing a free page overwrites it straight away, before the header (or the
 * log) says it is in use, so a crash in between can leave a header whose free
 * list points at a page that is no longer marked free. If the list is not well
 * formed, it is dropped: its pages are leaked (never handed out again) rather
 * than risk giving away a page that is in use. Only an I/O error fails. */
static int check_freelist(wdb_disk *d) {
    unsigned char buf[WDB_PAGE_SIZE];
    uint32_t count = atomic_load(&d->page_count), n = 0;
    int ok = 1;
    for (wdb_pgno p = d->freelist_head; p != WDB_PGNO_NONE;) {
        if (p >= count || n >= count) { ok = 0; break; } /* out of range or a cycle */
        int rc = read_raw(d, p, buf);
        if (rc == WDB_DISK_IO) return rc;
        if (rc != WDB_DISK_OK || wdb_page_type(buf) != WDB_PAGE_FREE) { ok = 0; break; }
        p = wdb_get32(buf, WDB_PG_LINK);
        n++;
    }
    if (ok) {
        d->free_pages = n;
    } else {
        d->freelist_head = WDB_PGNO_NONE;
        d->free_pages = 0;
        d->freelist_dropped = 1;
        d->header_dirty = 1;
    }
    return WDB_DISK_OK;
}

/* ---------- open / close ---------- */

int wdb_disk_open(const char *path, int flags, wdb_disk **out) {
    *out = NULL;
    wdb_disk *d = calloc(1, sizeof(*d));
    if (!d) return WDB_DISK_IO;
    pthread_mutex_init(&d->mu, NULL);

    int oflags = O_RDWR | O_CLOEXEC | ((flags & WDB_DISK_CREATE) ? O_CREAT : 0);
    d->fd = open(path, oflags, 0600);
    if (d->fd < 0) goto fail_io;
    if (flock(d->fd, LOCK_EX | LOCK_NB) != 0) {
        int busy = errno == EWOULDBLOCK;
        if (busy) {
            close(d->fd);
            pthread_mutex_destroy(&d->mu);
            free(d);
            return WDB_DISK_BUSY;
        }
        goto fail_io;
    }

    struct stat st;
    if (fstat(d->fd, &st) != 0) goto fail_io;
    int rc;
    if (st.st_size == 0) {
        if (!(flags & WDB_DISK_CREATE)) {
            rc = WDB_DISK_CORRUPT; /* an empty file is not a database */
            goto fail;
        }
        /* New database: just the header page. Sync the file, then the
         * directory, so the file's existence is durable too. */
        atomic_store(&d->page_count, 1);
        if (write_header_locked(d) != WDB_DISK_OK) goto fail_io;
        wdb_sync_or_die(d->fd, "data file create");
        char *dir = strdup(path), *slash = dir ? strrchr(dir, '/') : NULL;
        const char *dpath = ".";
        if (slash == dir) dpath = "/";
        else if (slash) { *slash = '\0'; dpath = dir; }
        int drc = dir ? wdb_fsync_dir(dpath) : -1;
        int derr = errno;
        free(dir);
        if (drc != 0) wdb_fatal_io("data directory sync", derr);
    } else {
        rc = load_header(d, st.st_size);
        if (rc != WDB_DISK_OK) goto fail;
        rc = check_freelist(d);
        if (rc != WDB_DISK_OK) goto fail;
    }
    *out = d;
    return WDB_DISK_OK;

fail_io:
    rc = WDB_DISK_IO;
fail:;
    int saved = errno;
    if (d->fd >= 0) close(d->fd);
    pthread_mutex_destroy(&d->mu);
    free(d);
    errno = saved;
    return rc;
}

void wdb_disk_abandon(wdb_disk *d) {
    if (!d) return;
    close(d->fd); /* also releases the flock */
    pthread_mutex_destroy(&d->mu);
    free(d);
}

int wdb_disk_close(wdb_disk *d) {
    if (!d) return WDB_DISK_OK;
    int rc = wdb_disk_sync(d);
    wdb_disk_abandon(d);
    return rc;
}

/* ---------- page operations ---------- */

static int check_range(wdb_disk *d, wdb_pgno pgno) {
    return (pgno == 0 || pgno >= atomic_load(&d->page_count)) ? WDB_DISK_RANGE : WDB_DISK_OK;
}

int wdb_disk_read(wdb_disk *d, wdb_pgno pgno, void *buf) {
    int rc = check_range(d, pgno);
    return rc != WDB_DISK_OK ? rc : read_raw(d, pgno, buf);
}

int wdb_disk_write(wdb_disk *d, wdb_pgno pgno, void *buf) {
    int rc = check_range(d, pgno);
    return rc != WDB_DISK_OK ? rc : write_raw(d, pgno, buf);
}

/* Add a page at the end. Call with mu held. */
static int extend_locked(wdb_disk *d, wdb_pgno *out) {
    unsigned char buf[WDB_PAGE_SIZE];
    uint32_t count = atomic_load(&d->page_count);
    if (count == MAX_PAGES) return WDB_DISK_FULL;
    /* Write the page before publishing the new count, so a concurrent reader
     * can never see a page number whose bytes are not there. */
    format_page(buf, WDB_PAGE_NEW, WDB_PGNO_NONE);
    int rc = write_raw(d, count, buf);
    if (rc != WDB_DISK_OK) return rc;
    atomic_store(&d->page_count, count + 1);
    d->header_dirty = 1;
    atomic_fetch_add(&d->allocs, 1);
    *out = count;
    return WDB_DISK_OK;
}

int wdb_disk_extend(wdb_disk *d, wdb_pgno *out) {
    pthread_mutex_lock(&d->mu);
    int rc = extend_locked(d, out);
    pthread_mutex_unlock(&d->mu);
    return rc;
}

int wdb_disk_alloc(wdb_disk *d, wdb_pgno *out) {
    unsigned char buf[WDB_PAGE_SIZE];
    int rc = WDB_DISK_OK;
    pthread_mutex_lock(&d->mu);
    wdb_pgno pgno;
    if (d->freelist_head != WDB_PGNO_NONE) {
        pgno = d->freelist_head;
        rc = read_raw(d, pgno, buf);
        if (rc == WDB_DISK_OK && wdb_page_type(buf) != WDB_PAGE_FREE) rc = WDB_DISK_CORRUPT;
        if (rc != WDB_DISK_OK) goto out;
        wdb_pgno next = wdb_get32(buf, WDB_PG_LINK);
        format_page(buf, WDB_PAGE_NEW, WDB_PGNO_NONE);
        rc = write_raw(d, pgno, buf);
        if (rc != WDB_DISK_OK) goto out;
        d->freelist_head = next;
        d->free_pages--;
        d->header_dirty = 1;
        atomic_fetch_add(&d->allocs, 1);
        *out = pgno;
    } else {
        rc = extend_locked(d, out);
    }
out:
    pthread_mutex_unlock(&d->mu);
    return rc;
}

int wdb_disk_free(wdb_disk *d, wdb_pgno pgno) {
    int rc = check_range(d, pgno);
    if (rc != WDB_DISK_OK) return pgno == 0 ? WDB_DISK_INVAL : rc;
    unsigned char buf[WDB_PAGE_SIZE];
    pthread_mutex_lock(&d->mu);
    rc = read_raw(d, pgno, buf);
    if (rc == WDB_DISK_OK && wdb_page_type(buf) == WDB_PAGE_FREE) rc = WDB_DISK_INVAL;
    if (rc == WDB_DISK_OK) {
        format_page(buf, WDB_PAGE_FREE, d->freelist_head);
        rc = write_raw(d, pgno, buf);
    }
    if (rc == WDB_DISK_OK) {
        d->freelist_head = pgno;
        d->free_pages++;
        d->header_dirty = 1;
        atomic_fetch_add(&d->frees, 1);
    }
    pthread_mutex_unlock(&d->mu);
    return rc;
}

int wdb_disk_sync(wdb_disk *d) {
    int rc = WDB_DISK_OK;
    pthread_mutex_lock(&d->mu);
    /* Data pages reach disk before the header that refers to them: a header
     * must never point at a free-list page or a page count whose bytes could
     * still be lost. */
    wdb_sync_or_die(d->fd, "data file sync");
    atomic_fetch_add(&d->syncs, 1);
    if (d->header_dirty) {
        WDB_FAILPOINT("disk_before_header_write");
        rc = write_header_locked(d);
        if (rc == WDB_DISK_OK) {
            wdb_sync_or_die(d->fd, "data file header sync");
            atomic_fetch_add(&d->syncs, 1);
            d->header_dirty = 0;
            WDB_FAILPOINT("disk_after_header_write");
        }
    }
    pthread_mutex_unlock(&d->mu);
    return rc;
}

void wdb_disk_sync_pages(wdb_disk *d) {
    wdb_sync_or_die(d->fd, "data file sync");
    atomic_fetch_add(&d->syncs, 1);
}

/* ---------- header accessors ---------- */

#define HDR_GET(type, field)                    \
    type v;                                     \
    pthread_mutex_lock(&d->mu);                 \
    v = d->field;                               \
    pthread_mutex_unlock(&d->mu);               \
    return v

#define HDR_SET(field, value)                   \
    pthread_mutex_lock(&d->mu);                 \
    if (d->field != (value)) {                  \
        d->field = (value);                     \
        d->header_dirty = 1;                    \
    }                                           \
    pthread_mutex_unlock(&d->mu)

wdb_pgno wdb_disk_root(wdb_disk *d) { HDR_GET(wdb_pgno, root_page); }
uint32_t wdb_disk_tree_height(wdb_disk *d) { HDR_GET(uint32_t, tree_height); }
void wdb_disk_set_tree(wdb_disk *d, wdb_pgno root, uint32_t height) {
    pthread_mutex_lock(&d->mu);
    d->root_page = root;
    d->tree_height = height;
    d->header_dirty = 1;
    pthread_mutex_unlock(&d->mu);
}
uint64_t wdb_disk_checkpoint_lsn(wdb_disk *d) { HDR_GET(uint64_t, checkpoint_lsn); }
void wdb_disk_set_checkpoint_lsn(wdb_disk *d, uint64_t lsn) { HDR_SET(checkpoint_lsn, lsn); }

void wdb_disk_get_header(wdb_disk *d, unsigned char *page) {
    pthread_mutex_lock(&d->mu);
    build_header(d, page);
    pthread_mutex_unlock(&d->mu);
}

void wdb_disk_set_header(wdb_disk *d, const unsigned char *page) {
    pthread_mutex_lock(&d->mu);
    parse_header(d, page);
    d->header_dirty = 1;
    pthread_mutex_unlock(&d->mu);
}

uint64_t wdb_disk_header_lsn(wdb_disk *d) { HDR_GET(uint64_t, header_lsn); }

uint32_t wdb_disk_page_count(wdb_disk *d) { return atomic_load(&d->page_count); }

void wdb_disk_get_stats(wdb_disk *d, wdb_disk_stats *out) {
    out->reads = atomic_load(&d->reads);
    out->writes = atomic_load(&d->writes);
    out->allocs = atomic_load(&d->allocs);
    out->frees = atomic_load(&d->frees);
    out->syncs = atomic_load(&d->syncs);
    out->checksum_errors = atomic_load(&d->checksum_errors);
    pthread_mutex_lock(&d->mu);
    out->page_count = atomic_load(&d->page_count);
    out->free_pages = d->free_pages;
    out->freelist_dropped = d->freelist_dropped;
    pthread_mutex_unlock(&d->mu);
}
