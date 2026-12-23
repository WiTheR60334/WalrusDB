#define _POSIX_C_SOURCE 200809L
#include "../../src/common/failpoint.h"
#include "../../src/common/io.h"
#include "../../src/storage/crc32.h"
#include "../../src/storage/disk.h"
#include "check.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/wait.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-disk-XXXXXX";

static const char *db_path(const char *name) {
    static char path[256];
    snprintf(path, sizeof(path), "%s/%s", tmpdir, name);
    unlink(path);
    return path;
}

static uint64_t splitmix(uint64_t *s) {
    uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

/* Fill the page body (everything after the 32-byte header) from a seed, so a
 * page's expected contents can be regenerated instead of stored. */
static void fill_page(unsigned char *page, uint64_t seed) {
    memset(page, 0, WDB_PG_HEADER_SIZE);
    page[WDB_PG_TYPE] = WDB_PAGE_LEAF;
    wdb_put64(page, WDB_PG_LSN, seed);
    for (unsigned i = WDB_PG_HEADER_SIZE; i < WDB_PAGE_SIZE; i += 8) {
        uint64_t r = splitmix(&seed);
        memcpy(page + i, &r, 8);
    }
}

static int body_matches(const unsigned char *page, uint64_t seed) {
    unsigned char want[WDB_PAGE_SIZE];
    fill_page(want, seed);
    return page[WDB_PG_TYPE] == WDB_PAGE_LEAF && wdb_get64(page, WDB_PG_LSN) == seed &&
           memcmp(page + WDB_PG_HEADER_SIZE, want + WDB_PG_HEADER_SIZE,
                  WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE) == 0;
}

static void flip_byte_on_disk(const char *path, off_t off) {
    int fd = open(path, O_RDWR);
    unsigned char b = 0;
    CHECK(fd >= 0 && wdb_pread_full(fd, &b, 1, off) == WDB_IO_OK);
    b ^= 0x40;
    CHECK(wdb_pwrite_full(fd, &b, 1, off) == WDB_IO_OK);
    close(fd);
}

/* ---------- tests ---------- */

/* Long inputs may take a faster way. It has to agree with the definition for any
 * length, alignment and starting value. */
static void test_crc32_long_inputs(void) {
    static unsigned char data[WDB_PAGE_SIZE + 16];
    uint32_t x = 1;
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (unsigned char)((x = x * 1103515245 + 12345) >> 16);
    int ok = 1;
    for (size_t len = 0; len <= WDB_PAGE_SIZE; len += len < 300 ? 1 : 331) {
        size_t start = len % 16;
        uint32_t seed = len % 2 ? 0 : x + (uint32_t)len, want = ~seed;
        for (size_t i = start; i < start + len; i++) {
            want ^= data[i];
            for (int bit = 0; bit < 8; bit++) want = (want >> 1) ^ (want & 1 ? 0xEDB88320u : 0);
        }
        ok &= wdb_crc32_update(seed, data + start, len) == ~want;
    }
    CHECK(ok);
}

static void test_crc32_known_vectors(void) {
    CHECK(wdb_crc32("123456789", 9) == 0xCBF43926u);
    CHECK(wdb_crc32("", 0) == 0);
    CHECK(wdb_crc32("a", 1) == 0xE8B7BE43u);
    const char *s = "The quick brown fox jumps over the lazy dog";
    CHECK(wdb_crc32(s, strlen(s)) == 0x414FA339u);
    /* incremental == one shot, across every split point */
    int ok = 1;
    for (size_t cut = 0; cut <= strlen(s); cut++)
        ok &= wdb_crc32_update(wdb_crc32_update(0, s, cut), s + cut, strlen(s) - cut) ==
              wdb_crc32(s, strlen(s));
    CHECK(ok);
}

static void test_create_and_reopen_header(void) {
    const char *path = db_path("header.db");
    wdb_disk *d = NULL;
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_IO); /* no CREATE, no file */
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    CHECK(wdb_disk_page_count(d) == 1);
    CHECK(wdb_disk_root(d) == 0 && wdb_disk_tree_height(d) == 0);
    wdb_pgno p1 = 0, p2 = 0;
    CHECK(wdb_disk_alloc(d, &p1) == WDB_DISK_OK && p1 == 1);
    CHECK(wdb_disk_alloc(d, &p2) == WDB_DISK_OK && p2 == 2);
    wdb_disk_set_tree(d, p2, 3);
    wdb_disk_set_checkpoint_lsn(d, 0x0123456789ABCDEFull);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size == 3 * WDB_PAGE_SIZE);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    CHECK(wdb_disk_page_count(d) == 3);
    CHECK(wdb_disk_root(d) == 2);
    CHECK(wdb_disk_tree_height(d) == 3);
    CHECK(wdb_disk_checkpoint_lsn(d) == 0x0123456789ABCDEFull);
    unsigned char page[WDB_PAGE_SIZE];
    CHECK(wdb_disk_read(d, 1, page) == WDB_DISK_OK);
    CHECK(wdb_page_type(page) == WDB_PAGE_NEW);
    int zero = 1;
    for (unsigned i = WDB_PG_HEADER_SIZE; i < WDB_PAGE_SIZE; i++) zero &= page[i] == 0;
    CHECK(zero);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_rejects_foreign_files(void) {
    wdb_disk *d = NULL;

    const char *path = db_path("empty.db");
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    close(fd);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_CORRUPT); /* empty, no CREATE */

    path = db_path("text.db");
    fd = open(path, O_RDWR | O_CREAT, 0600);
    unsigned char junk[WDB_PAGE_SIZE];
    memset(junk, 'x', sizeof(junk));
    CHECK(wdb_pwrite_full(fd, junk, sizeof(junk), 0) == WDB_IO_OK);
    close(fd);
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_CORRUPT);

    /* A valid header claiming more pages than the file holds. */
    path = db_path("short.db");
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    wdb_pgno p;
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    CHECK(truncate(path, WDB_PAGE_SIZE + 100) == 0);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_CORRUPT);
    CHECK(truncate(path, 100) == 0);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_CORRUPT);
}

/* Stage 1 gate: write then read 10,000 random pages. */
#define NPAGES 10000
static void test_10000_random_pages(void) {
    const char *path = db_path("random.db");
    wdb_disk *d = NULL;
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    uint64_t *seed = calloc(NPAGES + 1, sizeof(*seed));
    unsigned char page[WDB_PAGE_SIZE];
    uint64_t rng = 12345;

    int ok = 1;
    for (int i = 1; i <= NPAGES; i++) {
        wdb_pgno p = 0;
        ok &= wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == (wdb_pgno)i;
    }
    CHECK(ok);

    /* Write every page once in random order, then rewrite random pages, so
     * some pages are written many times and the last write must win. */
    for (int i = 0; i < 3 * NPAGES; i++) {
        wdb_pgno p = (wdb_pgno)(i < NPAGES ? (uint64_t)NPAGES - (uint64_t)i
                                           : 1 + splitmix(&rng) % NPAGES);
        seed[p] = splitmix(&rng) | 1;
        fill_page(page, seed[p]);
        ok &= wdb_disk_write(d, p, page) == WDB_DISK_OK;
    }
    CHECK(ok);

    /* Read back in random order before closing (OS cache)... */
    for (int i = 0; i < NPAGES; i++) {
        wdb_pgno p = (wdb_pgno)(1 + splitmix(&rng) % NPAGES);
        ok &= wdb_disk_read(d, p, page) == WDB_DISK_OK && body_matches(page, seed[p]);
    }
    CHECK(ok);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    /* ...and every page after reopening. */
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    CHECK(wdb_disk_page_count(d) == NPAGES + 1);
    for (wdb_pgno p = 1; p <= NPAGES; p++)
        ok &= wdb_disk_read(d, p, page) == WDB_DISK_OK && body_matches(page, seed[p]);
    CHECK(ok);
    wdb_disk_stats st;
    wdb_disk_get_stats(d, &st);
    CHECK(st.checksum_errors == 0);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    free(seed);
}

/* Stage 1 gate: flip one byte on disk and the checksum catches it. */
static void test_flipped_byte_is_caught(void) {
    const char *path = db_path("flip.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    for (int i = 1; i <= 8; i++) {
        wdb_pgno p;
        CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
        fill_page(page, (uint64_t)i);
        CHECK(wdb_disk_write(d, p, page) == WDB_DISK_OK);
    }
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    /* One flipped byte per page, in different places: body, header fields,
     * the checksum itself, the very last byte. */
    const unsigned offsets[] = { 2000, WDB_PG_TYPE, WDB_PG_LSN + 3, WDB_PG_CHECKSUM + 1,
                                 WDB_PG_ID, WDB_PAGE_SIZE - 1 };
    const int nflips = (int)(sizeof(offsets) / sizeof(offsets[0]));
    for (int i = 0; i < nflips; i++)
        flip_byte_on_disk(path, (off_t)(i + 1) * WDB_PAGE_SIZE + offsets[i]);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    for (int i = 0; i < nflips; i++)
        CHECK(wdb_disk_read(d, (wdb_pgno)(i + 1), page) == WDB_DISK_CORRUPT);
    /* untouched pages still read fine */
    CHECK(wdb_disk_read(d, 7, page) == WDB_DISK_OK && body_matches(page, 7));
    CHECK(wdb_disk_read(d, 8, page) == WDB_DISK_OK && body_matches(page, 8));
    wdb_disk_stats st;
    wdb_disk_get_stats(d, &st);
    CHECK(st.checksum_errors == (uint64_t)nflips);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    /* A flipped byte in the header page stops the open. */
    flip_byte_on_disk(path, WDB_HDR_ROOT_PAGE);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_CORRUPT);
}

/* A page written to the wrong place (a misdirected write) has a valid
 * checksum but the wrong page id. */
static void test_misplaced_page_is_caught(void) {
    const char *path = db_path("misplaced.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    for (int i = 1; i <= 2; i++) {
        wdb_pgno p;
        CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
        fill_page(page, (uint64_t)i);
        CHECK(wdb_disk_write(d, p, page) == WDB_DISK_OK);
    }
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    int fd = open(path, O_RDWR);
    CHECK(wdb_pread_full(fd, page, WDB_PAGE_SIZE, 1 * WDB_PAGE_SIZE) == WDB_IO_OK);
    CHECK(wdb_pwrite_full(fd, page, WDB_PAGE_SIZE, 2 * WDB_PAGE_SIZE) == WDB_IO_OK);
    close(fd);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    CHECK(wdb_disk_read(d, 1, page) == WDB_DISK_OK);
    CHECK(wdb_disk_read(d, 2, page) == WDB_DISK_CORRUPT);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* Stage 1 gate: freed pages are reused. */
static void test_freed_pages_are_reused(void) {
    const char *path = db_path("free.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    wdb_pgno p;
    for (int i = 0; i < 100; i++) CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
    CHECK(wdb_disk_page_count(d) == 101);

    /* free the even pages */
    for (wdb_pgno q = 2; q <= 100; q += 2) CHECK(wdb_disk_free(d, q) == WDB_DISK_OK);
    wdb_disk_stats st;
    wdb_disk_get_stats(d, &st);
    CHECK(st.free_pages == 50);
    CHECK(wdb_disk_read(d, 2, page) == WDB_DISK_OK && wdb_page_type(page) == WDB_PAGE_FREE);

    /* the free list survives a reopen */
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    wdb_disk_get_stats(d, &st);
    CHECK(st.free_pages == 50);

    /* 50 allocations hand back exactly the freed pages, newest first, and the
     * file does not grow */
    int lifo = 1, seen[101] = { 0 };
    for (int i = 0; i < 50; i++) {
        CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
        lifo &= p == (wdb_pgno)(100 - 2 * i);
        if (p <= 100) seen[p]++;
        CHECK(wdb_disk_read(d, p, page) == WDB_DISK_OK && wdb_page_type(page) == WDB_PAGE_NEW);
    }
    CHECK(lifo);
    int all = 1;
    for (wdb_pgno q = 2; q <= 100; q += 2) all &= seen[q] == 1;
    CHECK(all);
    CHECK(wdb_disk_page_count(d) == 101);

    /* the next one grows the file */
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == 101);
    wdb_disk_get_stats(d, &st);
    CHECK(st.free_pages == 0);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_invalid_arguments(void) {
    const char *path = db_path("inval.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    memset(page, 0, sizeof(page));
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    wdb_pgno p;
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == 1);
    CHECK(wdb_disk_read(d, 0, page) == WDB_DISK_RANGE);  /* header is private */
    CHECK(wdb_disk_write(d, 0, page) == WDB_DISK_RANGE);
    CHECK(wdb_disk_read(d, 2, page) == WDB_DISK_RANGE);  /* past the end */
    CHECK(wdb_disk_write(d, 2, page) == WDB_DISK_RANGE);
    CHECK(wdb_disk_free(d, 0) == WDB_DISK_INVAL);
    CHECK(wdb_disk_free(d, 5) == WDB_DISK_RANGE);
    CHECK(wdb_disk_free(d, 1) == WDB_DISK_OK);
    CHECK(wdb_disk_free(d, 1) == WDB_DISK_INVAL);        /* double free */
    CHECK(strcmp(wdb_disk_strerror(WDB_DISK_CORRUPT), "corrupt page or header") == 0);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

static void test_second_open_is_busy(void) {
    const char *path = db_path("busy.db");
    wdb_disk *a = NULL, *b = NULL;
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &a) == WDB_DISK_OK);
    CHECK(wdb_disk_open(path, 0, &b) == WDB_DISK_BUSY);
    CHECK(b == NULL);
    CHECK(wdb_disk_close(a) == WDB_DISK_OK);
    CHECK(wdb_disk_open(path, 0, &b) == WDB_DISK_OK);
    CHECK(wdb_disk_close(b) == WDB_DISK_OK);
}

/* Threads allocating, writing, reading and freeing at once: no page is handed
 * out twice and every page reads back what its owner wrote. */
#define THREADS 8
#define PER_THREAD 300
struct worker { wdb_disk *d; int id; int ok; wdb_pgno pages[PER_THREAD]; };

static void *worker_main(void *arg) {
    struct worker *w = arg;
    unsigned char page[WDB_PAGE_SIZE];
    w->ok = 1;
    for (int i = 0; i < PER_THREAD; i++) {
        if (wdb_disk_alloc(w->d, &w->pages[i]) != WDB_DISK_OK) { w->ok = 0; return NULL; }
        fill_page(page, (uint64_t)w->id << 32 | (uint64_t)i);
        if (wdb_disk_write(w->d, w->pages[i], page) != WDB_DISK_OK) w->ok = 0;
        /* free every third page right away, so allocation mixes reuse and growth */
        if (i % 3 == 2) {
            if (wdb_disk_free(w->d, w->pages[i]) != WDB_DISK_OK) w->ok = 0;
            w->pages[i] = WDB_PGNO_NONE;
        }
    }
    for (int i = 0; i < PER_THREAD; i++) {
        if (w->pages[i] == WDB_PGNO_NONE) continue;
        if (wdb_disk_read(w->d, w->pages[i], page) != WDB_DISK_OK ||
            !body_matches(page, (uint64_t)w->id << 32 | (uint64_t)i))
            w->ok = 0;
    }
    return NULL;
}

static void test_concurrent_alloc_write_free(void) {
    const char *path = db_path("concurrent.db");
    wdb_disk *d = NULL;
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    pthread_t th[THREADS];
    static struct worker w[THREADS];
    for (int i = 0; i < THREADS; i++) {
        w[i] = (struct worker){ .d = d, .id = i };
        CHECK(pthread_create(&th[i], NULL, worker_main, &w[i]) == 0);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].ok);
    }
    uint32_t count = wdb_disk_page_count(d);
    unsigned char *owner = calloc(count, 1);
    int unique = 1;
    for (int i = 0; i < THREADS; i++)
        for (int j = 0; j < PER_THREAD; j++) {
            wdb_pgno p = w[i].pages[j];
            if (p == WDB_PGNO_NONE) continue;
            if (p >= count || owner[p]) unique = 0;
            else owner[p] = 1;
        }
    CHECK(unique);
    wdb_disk_stats st;
    wdb_disk_get_stats(d, &st);
    CHECK(st.allocs == THREADS * PER_THREAD);
    CHECK(st.frees == THREADS * (PER_THREAD / 3));
    CHECK(st.page_count == 1 + st.allocs - st.frees + st.free_pages);
    free(owner);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK); /* free list still well formed */
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* A crash after the data pages are synced but before the new header is
 * written leaves the old header, which is still valid: the database opens,
 * and the pages allocated since the last header write are simply not part
 * of it yet (the WAL in stage 5 makes those changes recoverable). */
static void test_crash_before_header_write(void) {
    const char *path = db_path("crash.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    wdb_pgno p;
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == 1);
    fill_page(page, 1);
    CHECK(wdb_disk_write(d, 1, page) == WDB_DISK_OK);
    wdb_disk_set_tree(d, 1, 1);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        setenv("WALRUS_FAILPOINT", "disk_before_header_write", 1);
        wdb_failpoint_reset(); /* the parent already read the (unset) variable */
        wdb_disk *c = NULL;
        unsigned char pg[WDB_PAGE_SIZE];
        if (wdb_disk_open(path, 0, &c) != WDB_DISK_OK) _exit(1);
        for (int i = 0; i < 5; i++) {
            wdb_pgno q;
            if (wdb_disk_alloc(c, &q) != WDB_DISK_OK) _exit(1);
            fill_page(pg, 100 + (uint64_t)i);
            if (wdb_disk_write(c, q, pg) != WDB_DISK_OK) _exit(1);
        }
        wdb_disk_set_tree(c, 3, 2);
        wdb_disk_sync(c); /* crashes at the failpoint */
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == WDB_EXIT_FAILPOINT);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    CHECK(wdb_disk_page_count(d) == 2);
    CHECK(wdb_disk_root(d) == 1);
    CHECK(wdb_disk_read(d, 1, page) == WDB_DISK_OK && body_matches(page, 1));
    /* the file keeps growing past the leaked pages */
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == 2);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

/* A crash after a page is taken off the free list and reused, but before the
 * header is rewritten, leaves a header whose free list starts at a page that
 * is no longer free. The database must still open, and must never hand that
 * page out again. */
static void test_stale_freelist_is_dropped(void) {
    const char *path = db_path("stale.db");
    wdb_disk *d = NULL;
    unsigned char page[WDB_PAGE_SIZE];
    wdb_pgno p;
    CHECK(wdb_disk_open(path, WDB_DISK_CREATE, &d) == WDB_DISK_OK);
    for (int i = 0; i < 4; i++) CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK);
    CHECK(wdb_disk_free(d, 2) == WDB_DISK_OK);
    CHECK(wdb_disk_free(d, 4) == WDB_DISK_OK); /* list: 4 -> 2 */
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        setenv("WALRUS_FAILPOINT", "disk_before_header_write", 1);
        wdb_failpoint_reset();
        wdb_disk *c = NULL;
        unsigned char pg[WDB_PAGE_SIZE];
        wdb_pgno q;
        if (wdb_disk_open(path, 0, &c) != WDB_DISK_OK || wdb_disk_alloc(c, &q) != WDB_DISK_OK ||
            q != 4)
            _exit(1);
        fill_page(pg, 44); /* page 4 is now in use */
        if (wdb_disk_write(c, q, pg) != WDB_DISK_OK) _exit(1);
        wdb_disk_sync(c); /* crashes before the header says the head is 2 */
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == WDB_EXIT_FAILPOINT);

    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    wdb_disk_stats st;
    wdb_disk_get_stats(d, &st);
    CHECK(st.freelist_dropped == 1 && st.free_pages == 0);
    CHECK(wdb_disk_read(d, 4, page) == WDB_DISK_OK && body_matches(page, 44));
    CHECK(wdb_disk_alloc(d, &p) == WDB_DISK_OK && p == 5); /* not 4, not 2 */
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
    /* the dropped list was written back, so the next open is clean */
    CHECK(wdb_disk_open(path, 0, &d) == WDB_DISK_OK);
    wdb_disk_get_stats(d, &st);
    CHECK(st.freelist_dropped == 0);
    CHECK(wdb_disk_close(d) == WDB_DISK_OK);
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_crc32_known_vectors);
    RUN(test_crc32_long_inputs);
    RUN(test_create_and_reopen_header);
    RUN(test_rejects_foreign_files);
    RUN(test_10000_random_pages);
    RUN(test_flipped_byte_is_caught);
    RUN(test_misplaced_page_is_caught);
    RUN(test_freed_pages_are_reused);
    RUN(test_invalid_arguments);
    RUN(test_second_open_is_busy);
    RUN(test_concurrent_alloc_write_free);
    RUN(test_crash_before_header_write);
    RUN(test_stale_freelist_is_dropped);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_disk");
}
