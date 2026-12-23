/* The log on its own: record encoding, and the log manager. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* ftruncate, RLIMIT_FSIZE */
#include "../../src/wal/log.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-wal-XXXXXX";

static const char *file(const char *name) {
    static char path[256];
    snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
    return path;
}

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
    int redo = 1, undo = 1, clr_undo = 1, whole = 1, sizes = 1, stamps = 1;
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
            stamps &= (r.off >= 4 && r.off + r.len <= 8) || r.off >= 20;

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
    CHECK(wdb_log_open(file("a.wal"), 0, &log, &pending) == WDB_LOG_OK && !pending);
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
    struct stat st;
    CHECK(stat(file("a.wal"), &st) == 0 && st.st_size > (1 << 20));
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
    CHECK(wdb_log_open(file("a.wal"), 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end && is(log, lsn[MANY - 1], MANY - 1) && is(log, lsn[0], 0));
    wdb_log_close(log);
    /* after a checkpoint at the end, nothing is pending and LSNs go on */
    CHECK(wdb_log_open(file("a.wal"), end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_base(log) == end && add(log, 5, 5) == end);
    wdb_log_close(log);
}

/* Cut the file at every length inside the last record, and damage it: the log
 * must end just before it. */
static void test_torn_tail(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("t.wal"), 0, &log, &pending) == WDB_LOG_OK);
    uint64_t first = add(log, 1, 50), last = add(log, 2, 60);
    uint64_t end = wdb_log_end(log);
    CHECK(wdb_log_flush_all(log) == WDB_LOG_OK);
    wdb_log_close(log);

    int fd = open(file("t.wal"), O_RDWR);
    unsigned char saved[1000];
    CHECK(pread(fd, saved, sizeof(saved), 0) == (ssize_t)end);
    int cut_ok = 1, flip_ok = 1, untouched = 1;
    for (uint64_t at = last; at < end; at++) {
        CHECK(ftruncate(fd, (off_t)at) == 0);
        cut_ok &= wdb_log_open(file("t.wal"), 0, &log, &pending) == WDB_LOG_OK && pending &&
                  wdb_log_end(log) == last && is(log, first, 1);
        wdb_log_close(log);
        struct stat st;
        untouched &= fstat(fd, &st) == 0 && st.st_size == (off_t)at;

        CHECK(pwrite(fd, saved, end, 0) == (ssize_t)end);
        unsigned char bad = saved[at] ^ 0x40;
        CHECK(pwrite(fd, &bad, 1, (off_t)at) == 1);
        flip_ok &= wdb_log_open(file("t.wal"), 0, &log, &pending) == WDB_LOG_OK && pending &&
                   wdb_log_end(log) == last;
        wdb_log_close(log);
        CHECK(pwrite(fd, saved, end, 0) == (ssize_t)end);
    }
    CHECK(cut_ok);
    CHECK(flip_ok);
    CHECK(untouched);

    /* Crashes around a reset. Old records under a new base are not taken for
     * new ones, and an old base moves up to the checkpoint. */
    CHECK(wdb_log_open(file("t.wal"), end, &log, &pending) == WDB_LOG_OK && !pending);
    wdb_log_close(log);
    CHECK(pwrite(fd, saved + WDB_LOG_FILE_HEADER, end - WDB_LOG_FILE_HEADER, WDB_LOG_FILE_HEADER) > 0);
    CHECK(wdb_log_open(file("t.wal"), end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end);
    wdb_log_close(log);
    CHECK(pwrite(fd, saved, WDB_LOG_FILE_HEADER, 0) > 0 && ftruncate(fd, WDB_LOG_FILE_HEADER) == 0);
    CHECK(wdb_log_open(file("t.wal"), end, &log, &pending) == WDB_LOG_OK && !pending);
    CHECK(wdb_log_end(log) == end);
    wdb_log_close(log);

    /* not a log */
    CHECK(pwrite(fd, "something else entirely, and longer than a header", 49, 0) == 49);
    CHECK(wdb_log_open(file("t.wal"), 0, &log, &pending) == WDB_LOG_CORRUPT && log == NULL);
    CHECK(ftruncate(fd, 0) == 0); /* a crash while creating it */
    CHECK(wdb_log_open(file("t.wal"), 0, &log, &pending) == WDB_LOG_OK && !pending);
    wdb_log_close(log);
    close(fd);
    /* a missing log is fine for a new database only */
    CHECK(wdb_log_open(file("none.wal"), 500, &log, &pending) == WDB_LOG_CORRUPT);
    CHECK(access(file("none.wal"), F_OK) != 0);
}

static void test_reset(void) {
    wdb_log *log;
    int pending;
    CHECK(wdb_log_open(file("r.wal"), 0, &log, &pending) == WDB_LOG_OK);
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
    struct stat st;
    CHECK(stat(file("r.wal"), &st) == 0 && st.st_size == WDB_LOG_FILE_HEADER);
    wdb_log_close(log);
}

/* When the disk refuses a write, the log stops for good and says so. */
static void test_write_failure_stops_the_log(void) {
    pid_t pid = fork();
    if (pid == 0) {
        wdb_log *log;
        int pending;
        signal(SIGXFSZ, SIG_IGN);
        if (wdb_log_open(file("f.wal"), 0, &log, &pending) != WDB_LOG_OK) _exit(1);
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
    CHECK(wdb_log_open(file("th.wal"), 0, &log, &pending) == WDB_LOG_OK);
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
    CHECK(wdb_log_open(file("th.wal"), 0, &log, &pending) == WDB_LOG_OK && pending);
    CHECK(wdb_log_end(log) == end); /* no hole or overlap anywhere */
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
    RUN(test_reset);
    RUN(test_write_failure_stops_the_log);
    RUN(test_threads);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_wal");
}
