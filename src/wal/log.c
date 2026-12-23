#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/failpoint.h"
#include "../common/io.h"
#include "../storage/crc32.h"

/* File header: magic (8), version (4), reserved (4), base LSN (8), reserved (4),
 * CRC32 of the 28 bytes before it (4). */
#define LOG_MAGIC "WALRUSLG"
#define LOG_VERSION 1u

/* wdb_log_reserve writes the buffer out once it holds this much. */
#define WRITE_AT (1u << 20)

/* Part of the log held in memory. */
typedef struct {
    unsigned char *data;
    size_t len, cap;
    uint64_t start; /* LSN of data[0] */
} chunk;

/* The log is in three parts, in LSN order: what is only in the file, then
 * `written` (being written, or already written and kept for reading), then
 * `active` (new records). A flush swaps the two buffers.
 *
 * flush_mu is held while writing and syncing, mu only for short memory copies;
 * flush_mu is taken first. Changing `written` takes both. */
struct wdb_log {
    int fd;
    pthread_mutex_t flush_mu;
    pthread_mutex_t mu;
    uint64_t base;
    chunk active, written;
    int to_write; /* `written` is not in the file yet; guarded by flush_mu */
    atomic_uint_fast64_t durable; /* every record before this LSN is on disk */
    atomic_int stopped;
    atomic_uint_fast64_t syncs;
};

static off_t file_offset(const wdb_log *log, uint64_t lsn) {
    return (off_t)(lsn - log->base) + WDB_LOG_FILE_HEADER;
}

/* ---------- the file header ---------- */

static int write_file_header(int fd, uint64_t base) {
    unsigned char h[WDB_LOG_FILE_HEADER] = { 0 };
    memcpy(h, LOG_MAGIC, 8);
    wdb_put32(h, 8, LOG_VERSION);
    wdb_put64(h, 16, base);
    wdb_put32(h, 28, wdb_crc32(h, 28));
    return wdb_pwrite_full(fd, h, sizeof(h), 0) == WDB_IO_OK ? WDB_LOG_OK : WDB_LOG_IO;
}

static int read_file_header(int fd, uint64_t *base) {
    unsigned char h[WDB_LOG_FILE_HEADER];
    int rc = wdb_pread_full(fd, h, sizeof(h), 0);
    if (rc == WDB_IO_ERR) return WDB_LOG_IO;
    if (rc != WDB_IO_OK || memcmp(h, LOG_MAGIC, 8) != 0 || wdb_get32(h, 8) != LOG_VERSION ||
        wdb_get32(h, 28) != wdb_crc32(h, 28))
        return WDB_LOG_CORRUPT;
    *base = wdb_get64(h, 16);
    return *base >= WDB_LOG_FILE_HEADER ? WDB_LOG_OK : WDB_LOG_CORRUPT;
}

/* Make the file an empty log starting at base. Cutting the file first means a
 * crash in between leaves an empty log with its old base, never old records
 * under a new base. */
static int start_empty(wdb_log *log, uint64_t base) {
    if (ftruncate(log->fd, WDB_LOG_FILE_HEADER) != 0) return WDB_LOG_IO;
    int rc = write_file_header(log->fd, base);
    if (rc != WDB_LOG_OK) return rc;
    wdb_sync_or_die(log->fd, "log reset");
    atomic_fetch_add(&log->syncs, 1);
    log->base = base;
    log->active.len = log->written.len = 0;
    log->active.start = log->written.start = base;
    atomic_store(&log->durable, base);
    return WDB_LOG_OK;
}

/* ---------- open / close ---------- */

static void sync_parent_dir(const char *path) {
    char *dir = strdup(path), *slash = dir ? strrchr(dir, '/') : NULL;
    const char *name = ".";
    if (slash == dir) name = "/";
    else if (slash) { *slash = '\0'; name = dir; }
    int rc = dir ? wdb_fsync_dir(name) : -1, saved = errno;
    free(dir);
    if (rc != 0) wdb_fatal_io("log directory sync", saved);
}

/* Find where the log ends: after the last whole record. */
static int find_end(wdb_log *log, uint64_t *end) {
    unsigned char *buf = malloc(WRITE_AT + WDB_LOGREC_MAX);
    if (!buf) return WDB_LOG_NOMEM;
    uint64_t lsn = log->base;
    size_t have = 0, used = 0;
    int rc = WDB_LOG_OK, eof = 0;
    for (;;) {
        if (!eof && have - used < WDB_LOGREC_MAX) {
            memmove(buf, buf + used, have - used);
            have -= used;
            used = 0;
            while (have < WRITE_AT) {
                ssize_t n = pread(log->fd, buf + have, WRITE_AT - have,
                                  file_offset(log, lsn) + (off_t)have);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) {
                    rc = WDB_LOG_IO;
                    goto out;
                }
                if (n == 0) {
                    eof = 1;
                    break;
                }
                have += (size_t)n;
            }
        }
        wdb_logrec rec;
        if (wdb_logrec_decode(buf + used, have - used, lsn, &rec) != 0) break;
        used += rec.length;
        lsn += rec.length;
    }
    *end = lsn;
out:
    free(buf);
    return rc;
}

int wdb_log_open(const char *path, uint64_t checkpoint_lsn, wdb_log **out, int *pending) {
    *out = NULL;
    *pending = 0;
    wdb_log *log = calloc(1, sizeof(*log));
    if (!log) return WDB_LOG_NOMEM;
    pthread_mutex_init(&log->flush_mu, NULL);
    pthread_mutex_init(&log->mu, NULL);

    int rc = WDB_LOG_IO;
    struct stat st;
    log->fd = open(path, O_RDWR | O_CLOEXEC);
    if (log->fd < 0 && errno == ENOENT) {
        /* A checkpoint can only have happened with a log. Without it we cannot
         * tell whether changes are missing. */
        if (checkpoint_lsn != 0) {
            rc = WDB_LOG_CORRUPT;
            goto fail;
        }
        log->fd = open(path, O_RDWR | O_CLOEXEC | O_CREAT, 0600);
        if (log->fd >= 0) sync_parent_dir(path);
    }
    if (log->fd < 0 || fstat(log->fd, &st) != 0) goto fail;

    uint64_t end = 0;
    rc = read_file_header(log->fd, &log->base);
    if (rc == WDB_LOG_OK) {
        rc = find_end(log, &end);
        if (rc != WDB_LOG_OK) goto fail;
        if (end > log->base && end > checkpoint_lsn) *pending = 1;
    } else if (rc == WDB_LOG_CORRUPT && st.st_size <= WDB_LOG_FILE_HEADER) {
        log->base = WDB_LOG_FILE_HEADER; /* a crash while the file was being set up */
    } else {
        goto fail;
    }
    if (*pending) {
        log->active.start = log->written.start = end;
        atomic_store(&log->durable, end);
    } else {
        rc = start_empty(log, checkpoint_lsn > log->base ? checkpoint_lsn : log->base);
        if (rc != WDB_LOG_OK) goto fail;
    }
    *out = log;
    return WDB_LOG_OK;

fail:;
    int saved = errno;
    wdb_log_close(log);
    errno = saved;
    return rc;
}

void wdb_log_close(wdb_log *log) {
    if (!log) return;
    if (log->fd >= 0) close(log->fd);
    free(log->active.data);
    free(log->written.data);
    pthread_mutex_destroy(&log->mu);
    pthread_mutex_destroy(&log->flush_mu);
    free(log);
}

/* ---------- appending ---------- */

uint64_t wdb_log_append(wdb_log *log, wdb_logrec *rec) {
    size_t size = wdb_logrec_size(rec);
    pthread_mutex_lock(&log->mu);
    chunk *c = &log->active;
    if (c->cap - c->len < size) {
        size_t cap = c->cap ? 2 * c->cap : 64 * 1024;
        while (cap - c->len < size) cap *= 2;
        unsigned char *data = realloc(c->data, cap);
        /* A half-logged change cannot be taken back, so there is no way to go
         * on. Everything committed is in the log. */
        if (!data) wdb_fatal_io("log buffer", ENOMEM);
        c->data = data;
        c->cap = cap;
    }
    rec->lsn = c->start + c->len;
    rec->length = (uint32_t)size;
    wdb_logrec_encode(rec, c->data + c->len);
    c->len += size;
    pthread_mutex_unlock(&log->mu);
    WDB_FAILPOINT("after_log_append");
    return rec->lsn;
}

/* ---------- writing and syncing ---------- */

/* Write all records appended so far to the file. Call with flush_mu held. Sets
 * *end to where they end. */
static int write_out(wdb_log *log, uint64_t *end) {
    if (atomic_load(&log->stopped)) return WDB_LOG_IO;
    pthread_mutex_lock(&log->mu);
    if (log->active.len > 0) {
        chunk full = log->active;
        log->active = log->written;
        log->active.len = 0;
        log->active.start = full.start + full.len;
        log->written = full;
        log->to_write = 1;
    }
    *end = log->active.start;
    chunk w = log->written;
    pthread_mutex_unlock(&log->mu);

    if (!log->to_write) return WDB_LOG_OK;
    if (wdb_pwrite_full(log->fd, w.data, w.len, file_offset(log, w.start)) != WDB_IO_OK) {
        atomic_store(&log->stopped, 1);
        return WDB_LOG_IO;
    }
    log->to_write = 0;
    return WDB_LOG_OK;
}

int wdb_log_reserve(wdb_log *log) {
    if (atomic_load(&log->stopped)) return WDB_LOG_IO;
    pthread_mutex_lock(&log->mu);
    int full = log->active.len >= WRITE_AT;
    pthread_mutex_unlock(&log->mu);
    if (!full) return WDB_LOG_OK;
    uint64_t end;
    pthread_mutex_lock(&log->flush_mu);
    int rc = write_out(log, &end);
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

int wdb_log_is_durable(wdb_log *log, uint64_t lsn) { return lsn < atomic_load(&log->durable); }

int wdb_log_flush(wdb_log *log, uint64_t lsn) {
    if (wdb_log_is_durable(log, lsn)) return WDB_LOG_OK;
    pthread_mutex_lock(&log->flush_mu);
    int rc = WDB_LOG_OK;
    /* Another thread's sync may have covered us while we waited. */
    if (!wdb_log_is_durable(log, lsn)) {
        uint64_t end = 0;
        rc = write_out(log, &end);
        if (rc == WDB_LOG_OK) {
            wdb_sync_or_die(log->fd, "log sync");
            atomic_fetch_add(&log->syncs, 1);
            atomic_store(&log->durable, end);
            /* A page newer than the whole log: the files do not match. */
            if (lsn >= end) rc = WDB_LOG_CORRUPT;
        }
    }
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

int wdb_log_flush_all(wdb_log *log) {
    if (atomic_load(&log->stopped)) return WDB_LOG_IO;
    return wdb_log_flush(log, wdb_log_end(log) - 1);
}

void wdb_log_stop(wdb_log *log) { atomic_store(&log->stopped, 1); }
int wdb_log_stopped(wdb_log *log) { return atomic_load(&log->stopped); }

/* ---------- reading ---------- */

static size_t copy_from(const chunk *c, uint64_t lsn, unsigned char *buf) {
    size_t off = (size_t)(lsn - c->start), n = c->len - off;
    if (n > WDB_LOGREC_MAX) n = WDB_LOGREC_MAX;
    memcpy(buf, c->data + off, n);
    return n;
}

int wdb_log_read(wdb_log *log, uint64_t lsn, unsigned char *buf, wdb_logrec *rec) {
    size_t have = 0;
    pthread_mutex_lock(&log->mu);
    if (lsn < log->base || lsn >= log->active.start + log->active.len) {
        pthread_mutex_unlock(&log->mu);
        return WDB_LOG_CORRUPT;
    }
    if (lsn >= log->active.start) have = copy_from(&log->active, lsn, buf);
    else if (log->written.len && lsn >= log->written.start)
        have = copy_from(&log->written, lsn, buf);
    pthread_mutex_unlock(&log->mu);

    if (have == 0) {
        off_t off = file_offset(log, lsn);
        ssize_t n;
        /* The length field first, then the rest: less to read, and a short read
         * at the end of the file needs no special case. */
        unsigned char head[WDB_LOGREC_HEADER];
        n = wdb_pread_full(log->fd, head, sizeof(head), off);
        if (n != WDB_IO_OK) return n == WDB_IO_ERR ? WDB_LOG_IO : WDB_LOG_CORRUPT;
        uint32_t length = wdb_get32(head, 32);
        if (length < WDB_LOGREC_MIN || length > WDB_LOGREC_MAX) return WDB_LOG_CORRUPT;
        n = wdb_pread_full(log->fd, buf, length, off);
        if (n != WDB_IO_OK) return n == WDB_IO_ERR ? WDB_LOG_IO : WDB_LOG_CORRUPT;
        have = length;
    }
    return wdb_logrec_decode(buf, have, lsn, rec) == 0 ? WDB_LOG_OK : WDB_LOG_CORRUPT;
}

uint64_t wdb_log_base(wdb_log *log) {
    pthread_mutex_lock(&log->mu);
    uint64_t v = log->base;
    pthread_mutex_unlock(&log->mu);
    return v;
}

uint64_t wdb_log_end(wdb_log *log) {
    pthread_mutex_lock(&log->mu);
    uint64_t v = log->active.start + log->active.len;
    pthread_mutex_unlock(&log->mu);
    return v;
}

/* ---------- after a checkpoint ---------- */

int wdb_log_reset(wdb_log *log) {
    pthread_mutex_lock(&log->flush_mu);
    int rc = atomic_load(&log->stopped) ? WDB_LOG_IO : WDB_LOG_OK;
    if (rc == WDB_LOG_OK) {
        pthread_mutex_lock(&log->mu);
        rc = start_empty(log, log->active.start + log->active.len);
        pthread_mutex_unlock(&log->mu);
        if (rc != WDB_LOG_OK) atomic_store(&log->stopped, 1);
    }
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

void wdb_log_get_stats(wdb_log *log, wdb_log_stats *out) {
    out->syncs = atomic_load(&log->syncs);
    pthread_mutex_lock(&log->mu);
    out->bytes = log->active.start + log->active.len - log->base;
    pthread_mutex_unlock(&log->mu);
}
