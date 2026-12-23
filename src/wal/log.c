#include "log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../common/failpoint.h"
#include "../common/io.h"
#include "../storage/crc32.h"

/* Segment header: magic (8), version (4), reserved (4), base LSN (8), reserved (4),
 * CRC32 of the 28 bytes before it (4). */
#define LOG_MAGIC "WALRUSLG"
#define LOG_VERSION 1u

/* wdb_log_reserve writes the buffer out once it holds this much. */
#define WRITE_AT (1u << 20)

/* Small writes make the file longer by this much at a time. */
#define GROW_BY (256 * 1024)

/* The longest a leader waits for others to join its sync. */
#define GATHER_MAX_NS 1000000

typedef struct {
    uint64_t base; /* LSN of its first record */
    int fd;
    char *path;
} segment;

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
 * flush_mu is taken first. Changing `written` or the list of segments takes
 * both. */
struct wdb_log {
    char *stem; /* what every file name starts with */
    uint64_t segment_size;
    pthread_mutex_t flush_mu;
    pthread_mutex_t mu;
    segment *segs; /* oldest first; the last one is written to */
    size_t nsegs;
    chunk active, written;
    int to_write; /* `written` is not in the file yet; guarded by flush_mu */
    off_t grown_to; /* the last segment is this long, if not longer; the same */
    atomic_uint_fast64_t durable; /* every record before this LSN is on disk */
    atomic_int stopped;
    atomic_uint_fast64_t syncs;

    /* Group commit. Everything here is guarded by group_mu, which is taken after
     * flush_mu and never held during I/O. */
    int group_commit;
    pthread_mutex_t group_mu;
    pthread_cond_t synced; /* a leader is done */
    pthread_cond_t joined; /* enough are waiting for the leader to go ahead */
    int leading;           /* a thread is in lead() */
    uint64_t covers;       /* its sync covers every record before this LSN; 0 = not known yet */
    unsigned waiting;      /* threads that need a sync later than that one */
    unsigned group;        /* threads that this sync, or the last one, is for */
    unsigned expected;     /* how many the next sync will probably be for */
    int64_t sync_ns;       /* what a sync takes, on average */
};

static off_t offset_in(const segment *seg, uint64_t lsn) {
    return (off_t)(lsn - seg->base) + WDB_LOG_FILE_HEADER;
}

static segment *last_segment(wdb_log *log) { return &log->segs[log->nsegs - 1]; }

/* ---------- segment files ---------- */

static int sync_dir(const wdb_log *log) {
    char *dir = strdup(log->stem), *slash = dir ? strrchr(dir, '/') : NULL;
    const char *name = ".";
    if (slash == dir) name = "/";
    else if (slash) { *slash = '\0'; name = dir; }
    int rc = dir ? wdb_fsync_dir(name) : -1, saved = errno;
    free(dir);
    if (rc != 0) wdb_fatal_io("log directory sync", saved);
    return WDB_LOG_OK;
}

/* Returns 0, WDB_LOG_IO, or WDB_LOG_CORRUPT if this is no segment header. */
static int read_header(int fd, uint64_t *base) {
    unsigned char h[WDB_LOG_FILE_HEADER];
    int rc = wdb_pread_full(fd, h, sizeof(h), 0);
    if (rc == WDB_IO_ERR) return WDB_LOG_IO;
    if (rc != WDB_IO_OK || memcmp(h, LOG_MAGIC, 8) != 0 || wdb_get32(h, 8) != LOG_VERSION ||
        wdb_get32(h, 28) != wdb_crc32(h, 28))
        return WDB_LOG_CORRUPT;
    *base = wdb_get64(h, 16);
    return *base >= WDB_LOG_FILE_HEADER ? WDB_LOG_OK : WDB_LOG_CORRUPT;
}

/* Put a segment at the end of the list. Takes over path. */
static int add_segment(wdb_log *log, uint64_t base, int fd, char *path) {
    pthread_mutex_lock(&log->mu);
    segment *segs = realloc(log->segs, (log->nsegs + 1) * sizeof(*segs));
    if (segs) {
        log->segs = segs;
        segs[log->nsegs++] = (segment){ base, fd, path };
    }
    pthread_mutex_unlock(&log->mu);
    return segs ? WDB_LOG_OK : WDB_LOG_NOMEM;
}

/* Create an empty segment starting at base and make it the last one. It is set
 * up under another name first, so a crash never leaves half a header. */
static int create_segment(wdb_log *log, uint64_t base) {
    size_t size = strlen(log->stem) + 32;
    char *path = malloc(size), *tmp = malloc(size);
    int fd = -1, rc = WDB_LOG_NOMEM;
    if (!path || !tmp) goto fail;
    snprintf(path, size, "%s-%016llx.wal", log->stem, (unsigned long long)base);
    snprintf(tmp, size, "%s-new.tmp", log->stem);

    unsigned char h[WDB_LOG_FILE_HEADER] = { 0 };
    memcpy(h, LOG_MAGIC, 8);
    wdb_put32(h, 8, LOG_VERSION);
    wdb_put64(h, 16, base);
    wdb_put32(h, 28, wdb_crc32(h, 28));
    rc = WDB_LOG_IO;
    fd = open(tmp, O_RDWR | O_CLOEXEC | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || wdb_pwrite_full(fd, h, sizeof(h), 0) != WDB_IO_OK) goto fail;
    wdb_sync_or_die(fd, "log segment create");
    if (rename(tmp, path) != 0) goto fail;
    sync_dir(log);
    rc = add_segment(log, base, fd, path);
    if (rc != WDB_LOG_OK) goto fail;
    free(tmp);
    log->grown_to = 0;
    return WDB_LOG_OK;

fail:;
    int saved = errno;
    if (fd >= 0) close(fd);
    free(path);
    free(tmp);
    errno = saved;
    return rc;
}

/* Delete the oldest segment. The directory is synced each time, so that even a
 * power failure cannot leave a gap in the middle. */
static int delete_oldest(wdb_log *log) {
    pthread_mutex_lock(&log->mu);
    segment old = log->segs[0];
    memmove(log->segs, log->segs + 1, --log->nsegs * sizeof(*log->segs));
    pthread_mutex_unlock(&log->mu);
    WDB_FAILPOINT("during_log_drop");
    int rc = unlink(old.path) == 0 || errno == ENOENT ? sync_dir(log) : WDB_LOG_IO;
    close(old.fd);
    free(old.path);
    return rc;
}

/* Replace everything by one empty segment starting at base. */
static int start_empty(wdb_log *log, uint64_t base) {
    if (log->nsegs == 0 || last_segment(log)->base != base) {
        int rc = create_segment(log, base);
        if (rc != WDB_LOG_OK) return rc;
    }
    while (log->nsegs > 1) {
        int rc = delete_oldest(log);
        if (rc != WDB_LOG_OK) return rc;
    }
    /* A torn record may still be there. Nothing of it may survive behind the
     * records to come. */
    segment *seg = last_segment(log);
    if (ftruncate(seg->fd, WDB_LOG_FILE_HEADER) != 0) return WDB_LOG_IO;
    log->grown_to = 0;
    wdb_sync_or_die(seg->fd, "log truncate");
    pthread_mutex_lock(&log->mu);
    log->active.len = log->written.len = 0;
    log->active.start = log->written.start = base;
    pthread_mutex_unlock(&log->mu);
    atomic_store(&log->durable, base);
    return WDB_LOG_OK;
}

/* ---------- open / close ---------- */

static int by_base(const void *a, const void *b) {
    uint64_t x = ((const segment *)a)->base, y = ((const segment *)b)->base;
    return x < y ? -1 : x > y;
}

/* Is name (without its directory) one of ours? prefix is "walrus". */
static int is_segment_name(const char *name, const char *prefix) {
    size_t n = strlen(prefix);
    if (strncmp(name, prefix, n) != 0) return 0;
    name += n;
    if (strcmp(name, ".wal") == 0) return 1;
    return name[0] == '-' && strspn(name + 1, "0123456789abcdef") == 16 &&
           strcmp(name + 17, ".wal") == 0;
}

/* Open every segment there is, in order. */
static int open_segments(wdb_log *log) {
    char *dir = strdup(log->stem);
    if (!dir) return WDB_LOG_NOMEM;
    char *slash = strrchr(dir, '/');
    const char *prefix = slash ? slash + 1 : dir, *where = slash ? dir : ".";
    if (slash) *slash = '\0';
    if (slash == dir) where = "/";
    DIR *d = opendir(where);
    int rc = d ? WDB_LOG_OK : WDB_LOG_IO;
    struct dirent *e;
    while (rc == WDB_LOG_OK && (e = readdir(d)) != NULL) {
        if (!is_segment_name(e->d_name, prefix)) continue;
        size_t size = strlen(where) + strlen(e->d_name) + 2;
        char *path = malloc(size);
        if (!path) {
            rc = WDB_LOG_NOMEM;
            break;
        }
        snprintf(path, size, "%s/%s", where, e->d_name);
        uint64_t base = 0;
        struct stat st;
        int fd = open(path, O_RDWR | O_CLOEXEC);
        rc = fd >= 0 && fstat(fd, &st) == 0 ? read_header(fd, &base) : WDB_LOG_IO;
        if (rc == WDB_LOG_OK) rc = add_segment(log, base, fd, path);
        if (rc == WDB_LOG_OK) continue;
        /* Stage 5 set its file up in place: a crash could leave it empty. */
        if (rc == WDB_LOG_CORRUPT && st.st_size <= WDB_LOG_FILE_HEADER && !strchr(e->d_name, '-'))
            rc = WDB_LOG_OK;
        if (fd >= 0) close(fd);
        free(path);
    }
    if (d) closedir(d);
    free(dir);
    if (log->nsegs) qsort(log->segs, log->nsegs, sizeof(*log->segs), by_base);
    return rc;
}

/* Reads the records of one segment in order. */
typedef struct {
    const segment *seg;
    uint64_t lsn; /* next record */
    unsigned char *buf;
    size_t have, used;
    int eof;
} seg_reader;

static void reader_start(seg_reader *r, const segment *seg, uint64_t lsn) {
    r->seg = seg;
    r->lsn = lsn;
    r->have = r->used = 0;
    r->eof = 0;
}

/* WDB_LOG_EOF where there is no whole, undamaged record. */
static int reader_next(seg_reader *r, wdb_logrec *rec) {
    if (!r->eof && r->have - r->used < WDB_LOGREC_MAX) {
        memmove(r->buf, r->buf + r->used, r->have - r->used);
        r->have -= r->used;
        r->used = 0;
        while (r->have < WRITE_AT) {
            ssize_t n = pread(r->seg->fd, r->buf + r->have, WRITE_AT - r->have,
                              offset_in(r->seg, r->lsn) + (off_t)r->have);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return WDB_LOG_IO;
            if (n == 0) {
                r->eof = 1;
                break;
            }
            r->have += (size_t)n;
        }
    }
    if (wdb_logrec_decode(r->buf + r->used, r->have - r->used, r->lsn, rec) != 0) return WDB_LOG_EOF;
    r->used += rec->length;
    r->lsn += rec->length;
    return WDB_LOG_OK;
}

/* Check the records of a segment. Sets *end to the LSN after the last whole one. */
static int find_end(const segment *seg, uint64_t *end) {
    seg_reader r = { .buf = malloc(WRITE_AT) };
    if (!r.buf) return WDB_LOG_NOMEM;
    wdb_logrec rec;
    int rc;
    reader_start(&r, seg, seg->base);
    while ((rc = reader_next(&r, &rec)) == WDB_LOG_OK);
    free(r.buf);
    *end = r.lsn;
    return rc == WDB_LOG_EOF ? WDB_LOG_OK : rc;
}

/* Check the whole log and find its end. */
static int check_segments(wdb_log *log, uint64_t *end) {
    for (size_t i = 0; i < log->nsegs; i++) {
        int rc = find_end(&log->segs[i], end);
        if (rc != WDB_LOG_OK) return rc;
        if (i + 1 == log->nsegs || *end == log->segs[i + 1].base) continue;
        /* Only the last segment may end early, or one that never held a record. */
        struct stat st;
        if (fstat(log->segs[i].fd, &st) != 0) return WDB_LOG_IO;
        if (st.st_size > WDB_LOG_FILE_HEADER) return WDB_LOG_CORRUPT;
    }
    return WDB_LOG_OK;
}

int wdb_log_open(const char *path, uint64_t segment_size, uint64_t checkpoint_lsn, wdb_log **out,
                 int *pending) {
    *out = NULL;
    *pending = 0;
    wdb_log *log = calloc(1, sizeof(*log));
    if (!log) return WDB_LOG_NOMEM;
    pthread_mutex_init(&log->flush_mu, NULL);
    pthread_mutex_init(&log->mu, NULL);
    pthread_mutex_init(&log->group_mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&log->synced, &attr);
    pthread_cond_init(&log->joined, &attr);
    pthread_condattr_destroy(&attr);
    log->group_commit = 1;
    log->segment_size = segment_size;
    log->stem = strdup(path);

    uint64_t end = 0;
    int rc = log->stem ? open_segments(log) : WDB_LOG_NOMEM;
    if (rc == WDB_LOG_OK) rc = check_segments(log, &end);
    if (rc != WDB_LOG_OK) goto fail;

    uint64_t base = log->nsegs ? log->segs[0].base : 0;
    int empty = end == base;
    if (log->nsegs == 0) {
        /* A checkpoint can only have happened with a log. Without it we cannot
         * tell whether changes are missing. */
        rc = checkpoint_lsn == 0 ? start_empty(log, WDB_LOG_FILE_HEADER) : WDB_LOG_CORRUPT;
    } else if (checkpoint_lsn == 0 ? base != WDB_LOG_FILE_HEADER
                                   : base > checkpoint_lsn || (end < checkpoint_lsn && !empty)) {
        rc = WDB_LOG_CORRUPT; /* part of the log is missing */
    } else if (empty || end == checkpoint_lsn) {
        rc = start_empty(log, checkpoint_lsn > end ? checkpoint_lsn : end);
    } else {
        *pending = 1;
        log->active.start = log->written.start = end;
        atomic_store(&log->durable, end);
        /* New records go right after the last whole one. */
        segment *last = last_segment(log);
        if (ftruncate(last->fd, offset_in(last, end)) != 0) rc = WDB_LOG_IO;
        else wdb_sync_or_die(last->fd, "log tail repair");
    }
    if (rc != WDB_LOG_OK) goto fail;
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
    for (size_t i = 0; i < log->nsegs; i++) {
        close(log->segs[i].fd);
        free(log->segs[i].path);
    }
    free(log->segs);
    free(log->stem);
    free(log->active.data);
    free(log->written.data);
    pthread_cond_destroy(&log->joined);
    pthread_cond_destroy(&log->synced);
    pthread_mutex_destroy(&log->group_mu);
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

/* A sync takes about twice as long if the file has grown, because its new length
 * has to be saved as well. So make room for the writes to come. The zeros end the
 * log just as the end of the file does. Only the last segment has any: a segment
 * is full once records have taken all of its room. If this fails, it was only an
 * attempt. */
static void grow(wdb_log *log, off_t from, size_t len) {
    static const unsigned char zeros[GROW_BY];
    off_t to = from + GROW_BY, full = (off_t)log->segment_size + WDB_LOG_FILE_HEADER;
    if (to > full) to = full;
    if (len > GROW_BY / 4 || from + (off_t)len <= log->grown_to || from + (off_t)len >= to) return;
    if (wdb_pwrite_full(last_segment(log)->fd, zeros, (size_t)(to - from), from) == WDB_IO_OK)
        log->grown_to = to;
}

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
    int rc = WDB_LOG_OK;
    if (w.start - last_segment(log)->base >= log->segment_size) {
        /* The full segment has to be safe before anything after it is. */
        wdb_sync_or_die(last_segment(log)->fd, "log segment sync");
        atomic_fetch_add(&log->syncs, 1);
        rc = create_segment(log, w.start);
    }
    const segment *seg = last_segment(log);
    if (rc == WDB_LOG_OK) grow(log, offset_in(seg, w.start), w.len);
    if (rc != WDB_LOG_OK ||
        wdb_pwrite_full(seg->fd, w.data, w.len, offset_in(seg, w.start)) != WDB_IO_OK) {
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

/* Sync what write_out wrote. Call with flush_mu held. */
static void sync_to(wdb_log *log, uint64_t end) {
    wdb_sync_or_die(last_segment(log)->fd, "log sync");
    atomic_fetch_add(&log->syncs, 1);
    atomic_store(&log->durable, end);
}

static int sync_alone(wdb_log *log) {
    uint64_t end;
    pthread_mutex_lock(&log->flush_mu);
    int rc = write_out(log, &end);
    if (rc == WDB_LOG_OK) sync_to(log, end);
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* Give the others a moment to join. Call with group_mu held. */
static void gather(wdb_log *log) {
    int64_t wait = log->sync_ns / 2;
    int64_t until = now_ns() + (wait < GATHER_MAX_NS ? wait : GATHER_MAX_NS);
    struct timespec t = { .tv_sec = until / 1000000000, .tv_nsec = until % 1000000000 };
    while (log->waiting < log->expected &&
           pthread_cond_timedwait(&log->joined, &log->group_mu, &t) == 0);
}

/* Write and sync the log for everyone waiting. Call with group_mu held; drops it
 * meanwhile. */
static int lead(wdb_log *log) {
    uint64_t end;
    int64_t took = 0;
    log->leading = 1;
    if (!atomic_load(&log->stopped)) gather(log);
    pthread_mutex_unlock(&log->group_mu);

    pthread_mutex_lock(&log->flush_mu);
    int rc = write_out(log, &end);
    if (rc == WDB_LOG_OK) {
        pthread_mutex_lock(&log->group_mu);
        log->covers = end;
        log->group = log->waiting;
        log->waiting = 0;
        pthread_mutex_unlock(&log->group_mu);
        took = now_ns();
        sync_to(log, end);
        took = now_ns() - took;
    }
    pthread_mutex_unlock(&log->flush_mu);

    pthread_mutex_lock(&log->group_mu);
    if (rc == WDB_LOG_OK) {
        /* Those who came during the sync are waiting already, and the ones it was
         * for are likely to be back soon with their next commit. */
        log->expected = log->waiting + log->group;
        log->sync_ns += (took - log->sync_ns) / 4;
    }
    log->covers = 0;
    log->leading = 0;
    pthread_cond_broadcast(&log->synced);
    return rc;
}

int wdb_log_flush(wdb_log *log, uint64_t lsn) {
    if (wdb_log_is_durable(log, lsn)) return WDB_LOG_OK;
    /* A page newer than the whole log: the files do not match. */
    if (lsn >= wdb_log_end(log)) return WDB_LOG_CORRUPT;
    if (!log->group_commit) return sync_alone(log);

    int rc = WDB_LOG_OK;
    pthread_mutex_lock(&log->group_mu);
    if (lsn < log->covers) log->group++;
    else if (!wdb_log_is_durable(log, lsn)) log->waiting++;
    if (log->leading && log->waiting >= log->expected) pthread_cond_signal(&log->joined);
    while (rc == WDB_LOG_OK && !wdb_log_is_durable(log, lsn)) {
        if (log->leading) pthread_cond_wait(&log->synced, &log->group_mu);
        else rc = lead(log);
    }
    pthread_mutex_unlock(&log->group_mu);
    return rc;
}

void wdb_log_set_group_commit(wdb_log *log, int on) { log->group_commit = on; }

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
    segment seg = { 0 };
    pthread_mutex_lock(&log->mu);
    if (lsn < log->segs[0].base || lsn >= log->active.start + log->active.len) {
        pthread_mutex_unlock(&log->mu);
        return WDB_LOG_CORRUPT;
    }
    if (lsn >= log->active.start) have = copy_from(&log->active, lsn, buf);
    else if (log->written.len && lsn >= log->written.start)
        have = copy_from(&log->written, lsn, buf);
    else
        for (size_t i = log->nsegs; i-- > 0 && !seg.base;)
            if (log->segs[i].base <= lsn) seg = log->segs[i];
    pthread_mutex_unlock(&log->mu);

    if (have == 0) {
        off_t off = offset_in(&seg, lsn);
        ssize_t n;
        /* The length field first, then the rest: less to read, and a short read
         * at the end of the file needs no special case. */
        unsigned char head[WDB_LOGREC_HEADER];
        n = wdb_pread_full(seg.fd, head, sizeof(head), off);
        if (n != WDB_IO_OK) return n == WDB_IO_ERR ? WDB_LOG_IO : WDB_LOG_CORRUPT;
        uint32_t length = wdb_get32(head, 32);
        if (length < WDB_LOGREC_MIN || length > WDB_LOGREC_MAX) return WDB_LOG_CORRUPT;
        n = wdb_pread_full(seg.fd, buf, length, off);
        if (n != WDB_IO_OK) return n == WDB_IO_ERR ? WDB_LOG_IO : WDB_LOG_CORRUPT;
        have = length;
    }
    return wdb_logrec_decode(buf, have, lsn, rec) == 0 ? WDB_LOG_OK : WDB_LOG_CORRUPT;
}

struct wdb_log_scan {
    wdb_log *log;
    size_t seg; /* index of the segment being read */
    seg_reader r;
};

int wdb_log_scan_open(wdb_log *log, uint64_t lsn, wdb_log_scan **out) {
    *out = NULL;
    if (lsn < log->segs[0].base || lsn > wdb_log_end(log)) return WDB_LOG_CORRUPT;
    wdb_log_scan *s = calloc(1, sizeof(*s));
    if (!s || !(s->r.buf = malloc(WRITE_AT))) {
        free(s);
        return WDB_LOG_NOMEM;
    }
    s->log = log;
    s->seg = log->nsegs - 1;
    while (log->segs[s->seg].base > lsn) s->seg--;
    reader_start(&s->r, &log->segs[s->seg], lsn);
    *out = s;
    return WDB_LOG_OK;
}

int wdb_log_scan_next(wdb_log_scan *s, wdb_logrec *rec) {
    const wdb_log *log = s->log;
    if (s->seg + 1 < log->nsegs && s->r.lsn == log->segs[s->seg + 1].base) {
        s->seg++;
        reader_start(&s->r, &log->segs[s->seg], s->r.lsn);
    }
    return reader_next(&s->r, rec);
}

void wdb_log_scan_close(wdb_log_scan *s) {
    if (!s) return;
    free(s->r.buf);
    free(s);
}

uint64_t wdb_log_base(wdb_log *log) {
    pthread_mutex_lock(&log->mu);
    uint64_t v = log->segs[0].base;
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

int wdb_log_drop_before(wdb_log *log, uint64_t lsn) {
    int rc = WDB_LOG_OK;
    pthread_mutex_lock(&log->flush_mu);
    while (rc == WDB_LOG_OK && log->nsegs > 1 && log->segs[1].base <= lsn) rc = delete_oldest(log);
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

int wdb_log_reset(wdb_log *log) {
    pthread_mutex_lock(&log->flush_mu);
    int rc = atomic_load(&log->stopped) ? WDB_LOG_IO : start_empty(log, wdb_log_end(log));
    if (rc != WDB_LOG_OK) atomic_store(&log->stopped, 1);
    pthread_mutex_unlock(&log->flush_mu);
    return rc;
}

void wdb_log_get_stats(wdb_log *log, wdb_log_stats *out) {
    out->syncs = atomic_load(&log->syncs);
    pthread_mutex_lock(&log->mu);
    out->bytes = log->active.start + log->active.len - log->segs[0].base;
    pthread_mutex_unlock(&log->mu);
}
