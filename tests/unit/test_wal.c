/* The log on its own: record encoding, and the log manager. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* ftruncate, RLIMIT_FSIZE */
#include "../../src/wal/log.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-wal-XXXXXX";

/* Takes the place of the C library's, so that a test can hold a sync up. */
static atomic_int hold_syncs, syncs_begun;

static void nap(void) { nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL); }

int fdatasync(int fd) {
    atomic_fetch_add(&syncs_begun, 1);
    while (atomic_load(&hold_syncs)) nap();
    return fsync(fd);
}

static const char *file(const char *name) {
    static char path[256];
    snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
    return path;
}

/* The segment of log name that starts at base. */
static const char *segment(const char *name, uint64_t base) {
    static char path[300];
    snprintf(path, sizeof(path), "%s/%s-%016llx.wal", tmpdir, name, (unsigned long long)base);
    return path;
}

static off_t size_of(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? st.st_size : -1;
}

/* How many segments log name has. */
static int segments(const char *name) {
    char cmd[400];
    int n = -1;
    snprintf(cmd, sizeof(cmd), "ls '%s' | grep -c '^%s-.*wal$'", tmpdir, name);
    FILE *f = popen(cmd, "r");
    if (!f || fscanf(f, "%d", &n) != 1) n = -1;
    if (f) pclose(f);
    return n;
}

#define BIG (1u << 30) /* a segment size nothing here reaches */

static uint32_t rng = 12345;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng % n;
}

static void apply(const wdb_logrec *rec, unsigned char *page, int undo) {
    wdb_logrange r;
    for (size_t pos = 0; wdb_logrec_next(rec, &pos, &r);)
        memcpy(page + r.off, undo ? r.before : r.after, r.len);
}

/* page id, LSN and checksum are not logged */
static int same_page(const unsigned char *a, const unsigned char *b) {
    return memcmp(a + 4, b + 4, 4) == 0 && memcmp(a + 20, b + 20, WDB_PAGE_SIZE - 20) == 0;
}

/* ---------- records ---------- */

static void test_diff_redo_undo(void) {
    unsigned char before[WDB_PAGE_SIZE], after[WDB_PAGE_SIZE], work[WDB_PAGE_SIZE];
    static unsigned char ranges[WDB_LOGREC_MAX], comp[WDB_LOGREC_MAX];
    int redo = 1, undo = 1, clr_undo = 1, whole = 1, sizes = 1, stamps = 1, tight = 1;
    for (int round = 0; round < 3000; round++) {
        for (unsigned i = 0; i < WDB_PAGE_SIZE; i++) before[i] = (unsigned char)rnd(4);
        memcpy(after, before, WDB_PAGE_SIZE);
        /* from a few scattered bytes to everything, the ends of the page included */
        int edits = round % 3 == 0 ? (int)rnd(5) : round % 3 == 1 ? (int)rnd(3000) : 1;
        for (int e = 0; e < edits; e++) {
            unsigned len = 1 + rnd(round % 3 == 2 ? WDB_PAGE_SIZE : 12), off = rnd(WDB_PAGE_SIZE);
            for (unsigned i = off; i < off + len && i < WDB_PAGE_SIZE; i++) after[i] ^= 0x55;
        }
        if (round % 7 == 0) after[WDB_PAGE_SIZE - 1] ^= 1;
        wdb_logrec rec = { .type = WDB_LOG_UPDATE, .page = 9 }, clr;
        wdb_logrec_diff(&rec, before, after, 0, ranges);
        sizes &= wdb_logrec_size(&rec) <= WDB_LOGREC_MAX;
        wdb_logrange r;
        for (size_t pos = 0; wdb_logrec_next(&rec, &pos, &r);)
        {
            unsigned last = r.off + r.len - 1;
            stamps &= (r.off >= 4 && last < 8) || r.off >= 20;
            tight &= before[r.off] != after[r.off] && before[last] != after[last];
        }

        memcpy(work, before, WDB_PAGE_SIZE);
        apply(&rec, work, 0);
        redo &= same_page(work, after);
        wdb_logrec_compensate(&rec, &clr, comp);
        apply(&rec, work, 1);
        undo &= same_page(work, before);
        memcpy(work, after, WDB_PAGE_SIZE);
        apply(&clr, work, 0);
        clr_undo &= same_page(work, before);

        /* a whole-page record rebuilds the page from any starting point */
        wdb_logrec_diff(&rec, before, after, 1, ranges);
        sizes &= wdb_logrec_size(&rec) <= WDB_LOGREC_MAX;
        memset(work, 0xEE, WDB_PAGE_SIZE);
        apply(&rec, work, 0);
        whole &= same_page(work, after);
    }
    CHECK(redo);
    CHECK(undo);
    CHECK(clr_undo);
    CHECK(whole);
    CHECK(sizes);
    CHECK(stamps);
    CHECK(tight);

    /* a small change makes a small record */
    memcpy(after, before, WDB_PAGE_SIZE);
    after[100] ^= 1;
    after[3000] ^= 1;
    wdb_logrec rec = { .type = WDB_LOG_UPDATE, .page = 9 };
    wdb_logrec_diff(&rec, before, after, 0, ranges);
    CHECK(rec.nranges == 2 && wdb_logrec_size(&rec) == WDB_LOGREC_MIN + 2 * (4 + 2));

    /* on page 0 the checksum and the header's own LSN are left out instead */
    memset(before, 0, sizeof(before));
    memset(after, 1, sizeof(after));
    rec.page = 0;
    wdb_logrec_diff(&rec, before, after, 0, ranges);
    memcpy(work, before, WDB_PAGE_SIZE);
    apply(&rec, work, 0);
    CHECK(work[0] == 1 && work[WDB_HDR_ROOT_PAGE] == 1 && work[WDB_HDR_FREE_PAGES] == 1);
    CHECK(work[WDB_HDR_CHECKSUM] == 0 && work[WDB_HDR_CHECKSUM + 3] == 0);
    CHECK(work[WDB_HDR_LSN] == 0 && work[WDB_HDR_LSN + 7] == 0 && work[WDB_HDR_LSN + 8] == 1);
}

static void test_record_damage_is_caught(void) {
    unsigned char before[WDB_PAGE_SIZE] = { 0 }, after[WDB_PAGE_SIZE] = { 0 };
    static unsigned char ranges[WDB_LOGREC_MAX], buf[WDB_LOGREC_MAX];
    memset(after + 200, 7, 30);
    after[4000] = 9;
    wdb_logrec rec = { .lsn = 777, .prev_lsn = 700, .undo_next_lsn = 5, .txn_id = 42, .page = 3,
                       .type = WDB_LOG_UPDATE }, got;
    wdb_logrec_diff(&rec, before, after, 0, ranges);
    size_t n = wdb_logrec_size(&rec);
    wdb_logrec_encode(&rec, buf);
    CHECK(wdb_logrec_decode(buf, sizeof(buf), 777, &got) == 0);
    CHECK(got.lsn == 777 && got.prev_lsn == 700 && got.undo_next_lsn == 5 && got.txn_id == 42);
    CHECK(got.page == 3 && got.type == WDB_LOG_UPDATE && got.nranges == 2 && got.length == n);
    CHECK(got.ranges_len == rec.ranges_len && memcmp(got.ranges, ranges, got.ranges_len) == 0);

    CHECK(wdb_logrec_decode(buf, sizeof(buf), 778, &got) != 0); /* left over from elsewhere */
    int caught = 1, torn = 1;
    for (size_t i = 0; i < n; i++) {
        buf[i] ^= 0x10;
        caught &= wdb_logrec_decode(buf, sizeof(buf), 777, &got) != 0;
        buf[i] ^= 0x10;
        torn &= wdb_logrec_decode(buf, i, 777, &got) != 0;
    }
    CHECK(caught);
    CHECK(torn);
    CHECK(wdb_logrec_decode(buf, n, 777, &got) == 0);
}

/* ---------- the log manager ---------- */

/* A record of n payload bytes that all say tag. */
static uint64_t add(wdb_log *log, uint64_t tag, unsigned n) {
    unsigned char before[WDB_PAGE_SIZE] = { 0 }, after[WDB_PAGE_SIZE] = { 0 };
    unsigned char ranges[WDB_LOGREC_MAX];
    memset(after + 100, (int)(tag % 255) + 1, n);
    wdb_logrec rec = { .txn_id = tag, .page = 1, .type = WDB_LOG_UPDATE };
    wdb_logrec_diff(&rec, before, after, 0, ranges);
    return wdb_log_append(log, &rec);
}

static int is(wdb_log *log, uint64_t lsn, uint64_t tag) {
    unsigned char buf[WDB_LOGREC_MAX];
    wdb_logrec rec;
    wdb_logrange r;
    size_t pos = 0;
    return wdb_log_read(log, lsn, buf, &rec) == WDB_LOG_OK && rec.txn_id == tag && rec.lsn == lsn &&
           wdb_logrec_next(&rec, &pos, &r) && r.off == 100 && r.after[0] == tag % 255 + 1;
}

#define MANY 4000
static void test_append_flush_read(void) {
    wdb_log *log;
    int pending;
    static uint64_t lsn[MANY];
    CHECK(wdb_log_open(file("a"), BIG, 0, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == WDB_LOG_FILE_HEADER);
    /* Records end up in the file, in the buffer written last and in the active
     * one; read them back from all three. */
    int ascending = 1;
    for (int i = 0; i < MANY; i++) {
        CHECK(wdb_log_reserve(log) == WDB_LOG_OK);
        lsn[i] = add(log, (uint64_t)i, 1 + rnd(900));
        ascending &= i == 0 || lsn[i] > lsn[i - 1];
    }
    CHECK(ascending && lsn[0] == WDB_LOG_FILE_HEADER);
    int ok = 1;
    for (int i = 0; i < MANY; i++) ok &= is(log, lsn[i], (uint64_t)i);
    CHECK(ok);

    /* reserve writes, but only a flush makes durable */
    CHECK(size_of(segment("a", 32)) > (1 << 20));
    CHECK(!wdb_log_is_durable(log, lsn[0]));
    CHECK(wdb_log_flush(log, lsn[10]) == WDB_LOG_OK);
    CHECK(wdb_log_is_durable(log, lsn[10]));
    wdb_log_stats s;
    wdb_log_get_stats(log, &s);
    uint64_t syncs = s.syncs;
    CHECK(wdb_log_flush(log, lsn[5]) == WDB_LOG_OK); /* nothing to do */
    wdb_log_get_stats(log, &s);
    CHECK(s.syncs == syncs && s.bytes == wdb_log_end(log) - WDB_LOG_FILE_HEADER);
    CHECK(wdb_log_flush_all(log) == WDB_LOG_OK && wdb_log_is_durable(log, lsn[MANY - 1]));
    CHECK(wdb_log_flush(log, wdb_log_end(log)) == WDB_LOG_CORRUPT); /* a page from the future */
    for (int i = 0; i < MANY; i++) ok &= is(log, lsn[i], (uint64_t)i);
    CHECK(ok);
    unsigned char buf[WDB_LOGREC_MAX];
    wdb_logrec rec;
    CHECK(wdb_log_read(log, wdb_log_end(log), buf, &rec) == WDB_LOG_CORRUPT);
    CHECK(wdb_log_read(log, lsn[1] + 1, buf, &rec) == WDB_LOG_CORRUPT);
    CHECK(wdb_log_read(log, 3, buf, &rec) == WDB_LOG_CORRUPT);
    uint64_t end = wdb_log_end(log);
    add(log, 1, 5); /* not flushed: lost */
    wdb_log_close(log);

    /* everything flushed is found again */
    CHECK(wdb_log_open(file("a"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end && is(log, lsn[MANY - 1], MANY - 1) && is(log, lsn[0], 0));
    wdb_log_close(log);
    /* after a checkpoint at the end, nothing is pending and LSNs go on */
    CHECK(wdb_log_open(file("a"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_base(log) == end && add(log, 5, 5) == end);
    wdb_log_close(log);
}

static void put_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "w");
    CHECK(f && fwrite(data, 1, n, f) == n && fclose(f) == 0);
}

/* Cut the file at every length inside the last record, and damage it: the log
 * must end just before it. */
static void test_torn_tail(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("t"), BIG, 0, &log, &pending) == WDB_LOG_OK);
    uint64_t first = add(log, 1, 50), last = add(log, 2, 60);
    uint64_t end = wdb_log_end(log);
    CHECK(wdb_log_flush_all(log) == WDB_LOG_OK);
    wdb_log_close(log);

    int fd = open(segment("t", 32), O_RDWR);
    unsigned char saved[1000];
    CHECK(pread(fd, saved, (size_t)end, 0) == (ssize_t)end);
    static const unsigned char zeros[1000];
    int cut_ok = 1, zero_ok = 1, flip_ok = 1, removed = 1;
    for (uint64_t at = last; at < end; at++) {
        CHECK(ftruncate(fd, (off_t)at) == 0);
        cut_ok &= wdb_log_open(file("t"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending &&
                  wdb_log_end(log) == last && is(log, first, 1);
        wdb_log_close(log);
        removed &= size_of(segment("t", 32)) == (off_t)last;

        CHECK(pwrite(fd, saved, (size_t)at, 0) == (ssize_t)at);
        CHECK(pwrite(fd, zeros, sizeof(zeros), (off_t)at) == sizeof(zeros));
        zero_ok &= wdb_log_open(file("t"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending &&
                   wdb_log_end(log) == last && is(log, first, 1);
        wdb_log_close(log);
        removed &= size_of(segment("t", 32)) == (off_t)last;

        CHECK(pwrite(fd, saved, end, 0) == (ssize_t)end);
        unsigned char bad = saved[at] ^ 0x40;
        CHECK(pwrite(fd, &bad, 1, (off_t)at) == 1);
        flip_ok &= wdb_log_open(file("t"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending &&
                   wdb_log_end(log) == last;
        wdb_log_close(log);
        CHECK(pwrite(fd, saved, end, 0) == (ssize_t)end);
    }
    CHECK(cut_ok);
    CHECK(zero_ok);
    CHECK(flip_ok);
    CHECK(removed); /* or it could end up behind a new record */

    close(fd);

    /* A crash in a reset, before the old segment was deleted. */
    CHECK(wdb_log_open(file("t"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    wdb_log_close(log);
    CHECK(size_of(segment("t", 32)) == -1 && size_of(segment("t", end)) == WDB_LOG_FILE_HEADER);
    unsigned char header[WDB_LOG_FILE_HEADER];
    fd = open(segment("t", end), O_RDWR);
    CHECK(pread(fd, header, sizeof(header), 0) == sizeof(header));
    put_file(segment("t", 32), saved, end);
    CHECK(wdb_log_open(file("t"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end && wdb_log_base(log) == end && segments("t") == 1);
    wdb_log_close(log);

    /* The first record is torn: nothing of it may stay. */
    CHECK(pwrite(fd, saved + 40, 60, WDB_LOG_FILE_HEADER) == 60);
    CHECK(wdb_log_open(file("t"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end && size_of(segment("t", end)) == WDB_LOG_FILE_HEADER);
    wdb_log_close(log);

    /* not a log */
    CHECK(pwrite(fd, "something else entirely, and longer than a header", 49, 0) == 49);
    CHECK(wdb_log_open(file("t"), BIG, 0, &log, &pending) == WDB_LOG_CORRUPT && log == NULL);
    close(fd);

    /* The single file of older versions: with records, with old records under a
     * new base, emptied but with the old base, and cut short while being made. */
    put_file(file("s5.wal"), saved, end);
    CHECK(wdb_log_open(file("s5"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end && is(log, first, 1) && is(log, last, 2));
    CHECK(wdb_log_reset(log) == WDB_LOG_OK && access(file("s5.wal"), F_OK) != 0);
    wdb_log_close(log);
    CHECK(wdb_log_open(file("s5"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    wdb_log_close(log);
    CHECK(unlink(segment("s5", end)) == 0);
    memcpy(saved, header, sizeof(header));
    put_file(file("s5.wal"), saved, end);
    CHECK(wdb_log_open(file("s5"), BIG, end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end);
    wdb_log_close(log);
    put_file(file("s5.wal"), saved, WDB_LOG_FILE_HEADER);
    CHECK(wdb_log_open(file("s5"), BIG, end + 100, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end + 100);
    wdb_log_close(log);
    CHECK(unlink(segment("s5", end + 100)) == 0);
    put_file(file("s5.wal"), saved, 0);
    CHECK(wdb_log_open(file("s5"), BIG, 0, &log, &pending) == WDB_LOG_OK && !pending);
    wdb_log_close(log);

    /* a missing log is fine for a new database only */
    CHECK(wdb_log_open(file("none"), BIG, 500, &log, &pending) == WDB_LOG_CORRUPT);
    CHECK(segments("none") == 0);
}

/* Record i of the segment test. */
static uint64_t add_some(wdb_log *log, uint64_t *lsn, int from, int to) {
    for (int i = from; i < to; i++) {
        lsn[i] = add(log, (uint64_t)i, 1 + rnd(300));
        CHECK(wdb_log_flush(log, lsn[i]) == WDB_LOG_OK);
    }
    return wdb_log_end(log);
}

/* Read everything from record i on, in order. */
static int scan_ok(wdb_log *log, const uint64_t *lsn, int i, int n) {
    wdb_log_scan *scan;
    wdb_logrec rec;
    int rc;
    if (wdb_log_scan_open(log, lsn[i], &scan) != WDB_LOG_OK) return 0;
    for (; (rc = wdb_log_scan_next(scan, &rec)) == WDB_LOG_OK; i++)
        if (i >= n || rec.lsn != lsn[i] || rec.txn_id != (uint64_t)i) break;
    wdb_log_scan_close(scan);
    return rc == WDB_LOG_EOF && i == n;
}

/* A log in many files: it reads as one, its old end can be dropped, and a file
 * that is missing or damaged in the middle does not go unnoticed. */
static void test_segments(void) {
    wdb_log *log;
    int pending;
    uint64_t lsn[600];
    CHECK(wdb_log_open(file("s"), 4096, 0, &log, &pending) == WDB_LOG_OK);
    uint64_t end = add_some(log, lsn, 0, 300);
    int before = segments("s");
    CHECK(before > 5);
    int ok = 1;
    for (int i = 0; i < 300; i++) ok &= is(log, lsn[i], (uint64_t)i);
    CHECK(ok);
    wdb_log_close(log);
    CHECK(wdb_log_open(file("s"), 4096, 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end);
    CHECK(scan_ok(log, lsn, 0, 300) && scan_ok(log, lsn, 123, 300) && scan_ok(log, lsn, 299, 300));

    CHECK(wdb_log_drop_before(log, lsn[0]) == WDB_LOG_OK && wdb_log_base(log) == lsn[0]);
    CHECK(wdb_log_drop_before(log, lsn[150]) == WDB_LOG_OK);
    CHECK(segments("s") < before && segments("s") > 1);
    CHECK(wdb_log_base(log) > lsn[0] && wdb_log_base(log) <= lsn[150]);
    for (int i = 150; i < 300; i++) ok &= is(log, lsn[i], (uint64_t)i);
    CHECK(ok);
    wdb_log_stats st;
    wdb_log_get_stats(log, &st);
    CHECK(st.bytes == end - wdb_log_base(log));
    end = add_some(log, lsn, 300, 600); /* it goes on where it was */
    wdb_log_close(log);
    CHECK(wdb_log_open(file("s"), 4096, 0, &log, &pending) == WDB_LOG_CORRUPT); /* from the start? */
    CHECK(wdb_log_open(file("s"), 4096, lsn[150], &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end && scan_ok(log, lsn, 150, 600));
    CHECK(wdb_log_drop_before(log, end) == WDB_LOG_OK && segments("s") == 1); /* never the last */
    CHECK(is(log, lsn[599], 599));
    CHECK(wdb_log_reset(log) == WDB_LOG_OK && segments("s") == 1 && wdb_log_base(log) == end);
    uint64_t more[300];
    add_some(log, more, 0, 300);
    wdb_log_close(log);

    /* damage: a flipped byte in the first segment, then no second one */
    int fd = open(segment("s", end), O_RDWR);
    unsigned char byte;
    CHECK(pread(fd, &byte, 1, 2000) == 1);
    byte ^= 1;
    CHECK(pwrite(fd, &byte, 1, 2000) == 1);
    CHECK(wdb_log_open(file("s"), 4096, end, &log, &pending) == WDB_LOG_CORRUPT);
    byte ^= 1;
    CHECK(pwrite(fd, &byte, 1, 2000) == 1);
    CHECK(wdb_log_open(file("s"), 4096, end, &log, &pending) == WDB_LOG_OK && pending);
    wdb_log_close(log);
    uint64_t second = end + (uint64_t)size_of(segment("s", end)) - WDB_LOG_FILE_HEADER;
    CHECK(unlink(segment("s", second)) == 0);
    CHECK(wdb_log_open(file("s"), 4096, end, &log, &pending) == WDB_LOG_CORRUPT);
    close(fd);
}

static void test_reset(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("r"), BIG, 0, &log, &pending) == WDB_LOG_OK);
    uint64_t prev = 0;
    int up = 1;
    for (int i = 0; i < 20; i++) {
        uint64_t lsn = add(log, (uint64_t)i, 500);
        up &= lsn > prev;
        prev = lsn;
        CHECK(is(log, lsn, (uint64_t)i));
        if (i % 3) CHECK(wdb_log_flush_all(log) == WDB_LOG_OK);
        CHECK(wdb_log_flush_all(log) == WDB_LOG_OK && wdb_log_reset(log) == WDB_LOG_OK);
        CHECK(wdb_log_is_durable(log, lsn));
        wdb_log_stats s;
        wdb_log_get_stats(log, &s);
        CHECK(s.bytes == 0);
    }
    CHECK(up);
    CHECK(segments("r") == 1 && size_of(segment("r", wdb_log_end(log))) == WDB_LOG_FILE_HEADER);
    wdb_log_close(log);
}

/* When the disk refuses a write, the log stops for good and says so. */
static void test_write_failure_stops_the_log(void) {
    pid_t pid = fork();
    if (pid == 0) {
        wdb_log *log;
        int pending;
        signal(SIGXFSZ, SIG_IGN);
        if (wdb_log_open(file("f"), BIG, 0, &log, &pending) != WDB_LOG_OK) _exit(1);
        uint64_t good = add(log, 1, 100);
        if (wdb_log_flush(log, good) != WDB_LOG_OK) _exit(2);
        struct rlimit lim = { 8192, RLIM_INFINITY };
        setrlimit(RLIMIT_FSIZE, &lim);
        uint64_t bad = 0;
        for (int i = 0; i < 20; i++) bad = add(log, 2, 900);
        if (wdb_log_flush(log, bad) != WDB_LOG_IO || !wdb_log_stopped(log)) _exit(3);
        if (wdb_log_is_durable(log, bad) || !wdb_log_is_durable(log, good)) _exit(4);
        lim.rlim_cur = RLIM_INFINITY; /* room again, but no going back */
        setrlimit(RLIMIT_FSIZE, &lim);
        bad = add(log, 3, 10);
        if (wdb_log_flush(log, bad) != WDB_LOG_IO || wdb_log_reserve(log) != WDB_LOG_IO) _exit(5);
        if (wdb_log_flush_all(log) != WDB_LOG_IO || wdb_log_reset(log) != WDB_LOG_IO) _exit(6);
        if (wdb_log_flush(log, good) != WDB_LOG_OK || !is(log, bad, 3)) _exit(7);
        _exit(0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

struct writer { wdb_log *log; int id, errors; };

static void *append_and_flush(void *arg) {
    struct writer *w = arg;
    uint64_t mine[300];
    for (int i = 0; i < 300; i++) {
        mine[i] = add(w->log, (uint64_t)(w->id * 1000 + i), 200);
        if (i % 3 == 0 && (wdb_log_flush(w->log, mine[i]) != WDB_LOG_OK ||
                           !wdb_log_is_durable(w->log, mine[i]))) w->errors++;
        int back = i / 2;
        if (!is(w->log, mine[back], (uint64_t)(w->id * 1000 + back))) w->errors++;
    }
    return NULL;
}

static void test_threads(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("th"), BIG, 0, &log, &pending) == WDB_LOG_OK);
    pthread_t th[4];
    struct writer w[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (struct writer){ log, i, 0 };
        CHECK(pthread_create(&th[i], NULL, append_and_flush, &w[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].errors == 0);
    }
    CHECK(wdb_log_flush_all(log) == WDB_LOG_OK);
    uint64_t end = wdb_log_end(log);
    wdb_log_close(log);
    CHECK(wdb_log_open(file("th"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end); /* no hole or overlap anywhere */
    wdb_log_close(log);
}

/* ---------- group commit ---------- */

struct committer {
    wdb_log *log;
    pthread_t th;
    uint64_t lsn;
    int rc;
    atomic_int appended, done;
};

static void *commit_one(void *arg) {
    struct committer *c = arg;
    c->lsn = add(c->log, 7, 50);
    atomic_store(&c->appended, 1);
    c->rc = wdb_log_flush(c->log, c->lsn);
    atomic_store(&c->done, 1);
    return NULL;
}

#define LATE 5

/* One thread is in the middle of a sync, and LATE others have appended a record
 * since and want it durable. Returns how many syncs they needed. */
static int late_committers(wdb_log *log, int stop, int *early, int *rcs) {
    struct committer first = { .log = log }, late[LATE];
    int before = atomic_load(&syncs_begun);
    atomic_store(&hold_syncs, 1);
    CHECK(pthread_create(&first.th, NULL, commit_one, &first) == 0);
    while (atomic_load(&syncs_begun) == before) nap();
    for (int i = 0; i < LATE; i++) {
        late[i] = (struct committer){ .log = log };
        CHECK(pthread_create(&late[i].th, NULL, commit_one, &late[i]) == 0);
    }
    for (int i = 0; i < LATE; i++)
        while (!atomic_load(&late[i].appended)) nap();
    for (int i = 0; i < 200; i++) nap(); /* until they all wait */
    *early = atomic_load(&first.done);
    for (int i = 0; i < LATE; i++) *early += atomic_load(&late[i].done);
    *early += wdb_log_is_durable(log, first.lsn);
    if (stop) wdb_log_stop(log);
    atomic_store(&hold_syncs, 0);
    pthread_join(first.th, NULL);
    CHECK(first.rc == WDB_LOG_OK);
    *rcs = 0;
    for (int i = 0; i < LATE; i++) {
        pthread_join(late[i].th, NULL);
        *rcs += late[i].rc == (stop ? WDB_LOG_IO : WDB_LOG_OK) &&
                wdb_log_is_durable(log, late[i].lsn) == !stop;
    }
    return atomic_load(&syncs_begun) - before - 1;
}

static void test_group_commit(void) {
    wdb_log *log;
    int pending, early, rcs;
    CHECK(wdb_log_open(file("g"), BIG, 0, &log, &pending) == WDB_LOG_OK);
    /* The sync under way began before their records were written, so it does not
     * count for them, but one more is enough for all. */
    CHECK(late_committers(log, 0, &early, &rcs) == 1);
    CHECK(early == 0);
    CHECK(rcs == LATE);

    wdb_log_set_group_commit(log, 0);
    CHECK(late_committers(log, 0, &early, &rcs) == LATE);
    CHECK(early == 0);
    CHECK(rcs == LATE);

    /* a thread on its own gets its own sync, and all of them are counted */
    wdb_log_set_group_commit(log, 1);
    wdb_log_stats s, t;
    wdb_log_get_stats(log, &s);
    for (int i = 0; i < 20; i++) CHECK(wdb_log_flush(log, add(log, 1, 50)) == WDB_LOG_OK);
    wdb_log_get_stats(log, &t);
    CHECK(t.syncs == s.syncs + 20);

    /* if the log stops, everyone waiting is told */
    CHECK(late_committers(log, 1, &early, &rcs) == 0);
    CHECK(early == 0);
    CHECK(rcs == LATE);
    wdb_log_close(log);
}

/* Small writes leave zeros behind the log's end. They are not part of it. */
static void test_room_for_more(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("room"), BIG, 0, &log, &pending) == WDB_LOG_OK);
    const char *path = segment("room", WDB_LOG_FILE_HEADER);
    uint64_t lsn[2000];
    off_t size = 0;
    int grown = 0;
    for (int i = 0; i < 2000; i++) {
        lsn[i] = add(log, (uint64_t)i, 200);
        if (wdb_log_flush(log, lsn[i]) != WDB_LOG_OK) break;
        off_t now = size_of(path);
        grown += now != size;
        size = now;
    }
    uint64_t end = wdb_log_end(log);
    CHECK((uint64_t)size > end && grown > 1 && grown < 10);
    wdb_log_close(log);
    CHECK(wdb_log_open(file("room"), BIG, 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end && (uint64_t)size_of(path) == end); /* cut off again */
    uint64_t more = add(log, 5, 200);
    CHECK(more == end && wdb_log_flush(log, more) == WDB_LOG_OK);
    int ok = 1;
    for (int i = 0; i < 2000; i++) ok &= is(log, lsn[i], (uint64_t)i);
    CHECK(ok && is(log, more, 5));
    CHECK(wdb_log_reset(log) == WDB_LOG_OK);
    CHECK(size_of(segment("room", wdb_log_end(log))) == WDB_LOG_FILE_HEADER);
    wdb_log_close(log);
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_diff_redo_undo);
    RUN(test_record_damage_is_caught);
    RUN(test_append_flush_read);
    RUN(test_torn_tail);
    RUN(test_segments);
    RUN(test_reset);
    RUN(test_write_failure_stops_the_log);
    RUN(test_threads);
    RUN(test_group_commit);
    RUN(test_room_for_more);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_wal");
}
