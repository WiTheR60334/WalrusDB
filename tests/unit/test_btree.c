#define _POSIX_C_SOURCE 200809L
#include "../../src/btree/btree.h"
#include "check.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

/* The sanitizers are 5 to 15 times slower, so they get a tenth of the steps. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SLOW_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SLOW_BUILD 1
#endif
#endif
#ifdef SLOW_BUILD
#define STEPS 100000
#else
#define STEPS 1000000
#endif

static char tmpdir[] = "/tmp/walrus-test-btree-XXXXXX";

typedef struct {
    char path[256];
    wdb_disk *disk;
    wdb_bufpool *bp;
    wdb_btree *t;
} db;

static int db_open(db *d, const char *name, size_t frames) {
    snprintf(d->path, sizeof(d->path), "%s/%s", tmpdir, name);
    return wdb_disk_open(d->path, WDB_DISK_CREATE, &d->disk) == WDB_DISK_OK &&
           wdb_bp_create(d->disk, frames, &wdb_replacer_clock, &d->bp) == WDB_BP_OK &&
           wdb_bt_open(d->bp, &d->t) == WDB_BT_OK;
}

/* Fails if the tree left any page pinned. */
static int db_close(db *d) {
    wdb_bt_close(d->t);
    return wdb_bp_destroy(d->bp) == WDB_BP_OK && wdb_disk_close(d->disk) == WDB_DISK_OK;
}

/* The tree is valid and every page in the file is either in it or free. */
static int healthy(db *d, wdb_bt_report *r) {
    if (wdb_bt_check(d->t, r) != WDB_BT_OK) {
        fprintf(stderr, "  page %u: %s\n", r->bad_page, r->problem ? r->problem : "read error");
        return 0;
    }
    wdb_disk_stats s;
    wdb_disk_get_stats(d->disk, &s);
    return s.page_count == 1 + s.free_pages + r->leaves + r->internals;
}

static uint64_t next_random(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static int put_str(wdb_btree *t, const char *k, const char *v) {
    return wdb_bt_put(t, NULL, k, strlen(k), v, strlen(v));
}

static int get_is(wdb_btree *t, const char *k, const char *want) {
    char buf[WDB_MAX_VAL];
    size_t n = 0;
    return wdb_bt_get(t, NULL, k, strlen(k), buf, sizeof(buf), &n) == WDB_BT_OK && n == strlen(want) &&
           memcmp(buf, want, n) == 0;
}

/* ---------- basics ---------- */

static void test_put_get_delete(void) {
    db d;
    CHECK(db_open(&d, "basic.db", 16));
    char buf[8] = "-------";
    size_t n = 0;
    CHECK(wdb_bt_get(d.t, NULL, "k", 1, buf, 8, &n) == WDB_BT_NOTFOUND);
    CHECK(wdb_bt_delete(d.t, NULL, "k", 1) == WDB_BT_NOTFOUND);
    CHECK(put_str(d.t, "k", "hello") == WDB_BT_OK && get_is(d.t, "k", "hello"));
    CHECK(put_str(d.t, "k", "hi") == WDB_BT_OK && get_is(d.t, "k", "hi"));
    CHECK(put_str(d.t, "k", "") == WDB_BT_OK && get_is(d.t, "k", ""));

    /* A short buffer gets the start of the value and the full length. */
    CHECK(put_str(d.t, "k", "abcdef") == WDB_BT_OK);
    CHECK(wdb_bt_get(d.t, NULL, "k", 1, buf, 3, &n) == WDB_BT_OK && n == 6);
    CHECK(memcmp(buf, "abc----", 7) == 0);
    CHECK(wdb_bt_get(d.t, NULL, "k", 1, NULL, 0, &n) == WDB_BT_OK && n == 6);
    CHECK(wdb_bt_get(d.t, NULL, "k", 1, NULL, 0, NULL) == WDB_BT_OK);

    CHECK(wdb_bt_delete(d.t, NULL, "k", 1) == WDB_BT_OK);
    CHECK(wdb_bt_delete(d.t, NULL, "k", 1) == WDB_BT_NOTFOUND);

    /* Size limits, and keys containing zero bytes. */
    char big[WDB_MAX_VAL + 1];
    memset(big, 'x', sizeof(big));
    CHECK(wdb_bt_put(d.t, NULL, big, WDB_MAX_KEY, big, WDB_MAX_VAL) == WDB_BT_OK);
    CHECK(wdb_bt_get(d.t, NULL, big, WDB_MAX_KEY, NULL, 0, &n) == WDB_BT_OK && n == WDB_MAX_VAL);
    CHECK(wdb_bt_put(d.t, NULL, big, WDB_MAX_KEY + 1, "", 0) == WDB_BT_TOO_LARGE);
    CHECK(wdb_bt_put(d.t, NULL, "k", 1, big, WDB_MAX_VAL + 1) == WDB_BT_TOO_LARGE);
    CHECK(wdb_bt_get(d.t, NULL, big, WDB_MAX_KEY + 1, NULL, 0, NULL) == WDB_BT_TOO_LARGE);
    CHECK(wdb_bt_put(d.t, NULL, "", 0, "v", 1) == WDB_DISK_INVAL);
    CHECK(wdb_bt_put(d.t, NULL, "a\0b", 3, "1", 1) == WDB_BT_OK);
    CHECK(wdb_bt_put(d.t, NULL, "a\0c", 3, "2", 1) == WDB_BT_OK);
    CHECK(wdb_bt_get(d.t, NULL, "a\0b", 3, buf, 1, &n) == WDB_BT_OK && buf[0] == '1');
    wdb_bt_report r;
    CHECK(healthy(&d, &r) && r.keys == 3 && r.height == 1);
    CHECK(db_close(&d));
}

/* Count a scan's entries, checking that they ascend; -1 on error. */
static int count_scan(wdb_btree *t, const char *lo, const char *hi, char *first, char *last) {
    wdb_cursor *c;
    if (wdb_bt_scan(t, NULL, lo, lo ? strlen(lo) : 0, hi, hi ? strlen(hi) : 0, &c) != WDB_BT_OK) return -1;
    const void *k, *v;
    size_t kn, vn;
    int n = 0, rc;
    char prev[WDB_MAX_KEY + 1] = "";
    while ((rc = wdb_cursor_next(c, &k, &kn, &v, &vn)) == WDB_BT_OK) {
        char key[WDB_MAX_KEY + 1] = "";
        memcpy(key, k, kn);
        if (n && strcmp(prev, key) >= 0) n = -100000;
        if (n == 0 && first) strcpy(first, key);
        strcpy(prev, key);
        n++;
    }
    if (last) strcpy(last, prev);
    wdb_cursor_close(c);
    return rc == WDB_BT_NOTFOUND ? n : -1;
}

static void test_scan_ranges(void) {
    db d;
    CHECK(db_open(&d, "scan.db", 32));
    CHECK(count_scan(d.t, NULL, NULL, NULL, NULL) == 0);
    char k[16], first[65], last[65], val[100];
    memset(val, 'v', sizeof(val));
    int ok = 1;
    for (int i = 0; i < 2000; i += 2) { /* even numbers only */
        snprintf(k, sizeof(k), "key%05d", i);
        ok &= wdb_bt_put(d.t, NULL, k, strlen(k), val, sizeof(val)) == WDB_BT_OK;
    }
    CHECK(ok);
    CHECK(count_scan(d.t, NULL, NULL, first, last) == 1000);
    CHECK(!strcmp(first, "key00000") && !strcmp(last, "key01998"));
    CHECK(count_scan(d.t, "key00100", "key00200", first, last) == 50); /* hi not included */
    CHECK(!strcmp(first, "key00100") && !strcmp(last, "key00198"));
    CHECK(count_scan(d.t, "key00101", "key00103", first, last) == 1); /* bounds not present */
    CHECK(!strcmp(first, "key00102"));
    CHECK(count_scan(d.t, "key01990", NULL, NULL, NULL) == 5);
    CHECK(count_scan(d.t, NULL, "key00010", NULL, NULL) == 5);
    CHECK(count_scan(d.t, "z", NULL, NULL, NULL) == 0);
    CHECK(count_scan(d.t, "key00200", "key00100", NULL, NULL) == 0);

    /* Empty a stretch of leaves: scans pass over them, and they get reused. */
    wdb_bt_report before, r;
    CHECK(healthy(&d, &before));
    for (int i = 400; i < 1600; i += 2) {
        snprintf(k, sizeof(k), "key%05d", i);
        ok &= wdb_bt_delete(d.t, NULL, k, strlen(k)) == WDB_BT_OK;
    }
    CHECK(ok);
    CHECK(count_scan(d.t, NULL, NULL, NULL, NULL) == 400);
    CHECK(count_scan(d.t, "key00398", "key01602", first, last) == 2);
    CHECK(count_scan(d.t, "key00500", "key01500", NULL, NULL) == 0);
    CHECK(healthy(&d, &r) && r.keys == 400 && r.leaves == before.leaves);
    for (int i = 400; i < 1600; i += 2) {
        snprintf(k, sizeof(k), "key%05d", i);
        ok &= wdb_bt_put(d.t, NULL, k, strlen(k), val, sizeof(val)) == WDB_BT_OK;
    }
    CHECK(ok && healthy(&d, &r) && r.keys == 1000 && r.leaves == before.leaves);
    CHECK(db_close(&d));
}

/* Changing the tree in the middle of a scan: every key that was there all
 * along is returned once, in order. */
static void test_changes_during_scan(void) {
    db d;
    CHECK(db_open(&d, "scanmod.db", 32));
    char k[16], val[100];
    memset(val, 'v', sizeof(val));
    int ok = 1;
    for (int i = 0; i < 1000; i++) {
        snprintf(k, sizeof(k), "%05d", i * 10);
        ok &= wdb_bt_put(d.t, NULL, k, 5, val, sizeof(val)) == WDB_BT_OK;
    }
    wdb_cursor *c;
    CHECK(wdb_bt_scan(d.t, NULL, NULL, 0, NULL, 0, &c) == WDB_BT_OK);
    const void *kp, *vp;
    size_t kn, vn;
    int originals = 0, prev = -1;
    uint64_t rng = 7;
    while (wdb_cursor_next(c, &kp, &kn, &vp, &vn) == WDB_BT_OK) {
        char cur[6] = "";
        memcpy(cur, kp, 5);
        int n = atoi(cur);
        ok &= n > prev && kn == 5 && vn == sizeof(val);
        prev = n;
        if (n % 10 == 0) ok &= n == 10 * originals++;
        for (int j = 0; j < 5; j++) { /* splits leaves ahead, behind and here */
            snprintf(k, sizeof(k), "%05d", (int)(next_random(&rng) % 10000));
            if (k[4] != '0') ok &= wdb_bt_put(d.t, NULL, k, 5, val, sizeof(val)) == WDB_BT_OK;
        }
    }
    wdb_cursor_close(c);
    CHECK(ok && originals == 1000);
    wdb_bt_report r;
    CHECK(healthy(&d, &r));
    CHECK(db_close(&d));
}

/* ---------- a long run against a simple reference ---------- */

typedef enum { RANDOM, SEQUENTIAL, REVERSE } order;

/* The reference: every key the run may use, sorted, and what the tree should
 * hold for each. Values are generated from (key index, version). */
typedef struct {
    unsigned char key[WDB_MAX_KEY];
    unsigned klen;
    uint32_t version; /* 0 = not in the tree */
} ref_entry;

typedef struct {
    const char *name;
    order order;
    int mixed; /* keys of 1 to 64 bytes and values up to 1 KB, else 16 and 100 */
    uint32_t nkeys;
    size_t frames;
    char error[200];
    wdb_bt_report report;
} workload;

static size_t make_value(const workload *w, uint32_t key, uint32_t version, unsigned char *out) {
    uint64_t s = ((uint64_t)key << 32 | version) * 0x9e3779b97f4a7c15ull | 1;
    size_t n = 100;
    if (w->mixed) {
        uint64_t r = next_random(&s) >> 8;
        n = r % 4 == 0 ? (r >> 8) % (WDB_MAX_VAL + 1) : (r >> 8) % 200;
        if (r % 64 == 1) n = WDB_MAX_VAL;
    }
    for (size_t i = 0; i < n; i += 8) {
        uint64_t r = next_random(&s);
        memcpy(out + i, &r, n - i < 8 ? n - i : 8);
    }
    return n;
}

static int cmp_entry(const void *a, const void *b) {
    const ref_entry *x = a, *y = b;
    return wdb_key_cmp(x->key, x->klen, y->key, y->klen);
}

static ref_entry *make_reference(workload *w, uint64_t *rng) {
    ref_entry *ref = calloc(w->nkeys, sizeof(*ref));
    for (uint32_t i = 0; i < w->nkeys; i++) {
        ref_entry *e = &ref[i];
        if (w->mixed) {
            /* Few distinct bytes, so many keys share long prefixes. */
            uint64_t r = next_random(rng) >> 8;
            e->klen = r % 8 == 0 ? WDB_MAX_KEY : (unsigned)(1 + (r >> 8) % WDB_MAX_KEY);
            for (unsigned b = 0; b < e->klen; b++)
                e->key[b] = (unsigned char)("\x00" "a\xff")[(next_random(rng) >> 20) % 3];
        } else {
            char k[17];
            snprintf(k, sizeof(k), "user%012u", i * 7);
            memcpy(e->key, k, 16);
            e->klen = 16;
        }
    }
    qsort(ref, w->nkeys, sizeof(*ref), cmp_entry);
    uint32_t n = 1; /* drop duplicates */
    for (uint32_t i = 1; i < w->nkeys; i++)
        if (cmp_entry(&ref[n - 1], &ref[i]) != 0) ref[n++] = ref[i];
    w->nkeys = n;
    return ref;
}

static int same_value(const workload *w, const ref_entry *ref, uint32_t i, const void *v, size_t n) {
    unsigned char want[WDB_MAX_VAL];
    return n == make_value(w, i, ref[i].version, want) && memcmp(v, want, n) == 0;
}

static int get_matches(const workload *w, wdb_btree *t, const ref_entry *ref, uint32_t i) {
    unsigned char got[WDB_MAX_VAL];
    size_t n = 0;
    int rc = wdb_bt_get(t, NULL, ref[i].key, ref[i].klen, got, sizeof(got), &n);
    if (ref[i].version == 0) return rc == WDB_BT_NOTFOUND;
    return rc == WDB_BT_OK && same_value(w, ref, i, got, n);
}

/* A full scan returns exactly the reference's contents, in order. */
static int scan_matches(const workload *w, wdb_btree *t, const ref_entry *ref) {
    wdb_cursor *c;
    if (wdb_bt_scan(t, NULL, NULL, 0, NULL, 0, &c) != WDB_BT_OK) return 0;
    const void *k, *v;
    size_t kn, vn;
    int ok = 1;
    for (uint32_t i = 0; i < w->nkeys && ok; i++) {
        if (ref[i].version == 0) continue;
        ok = wdb_cursor_next(c, &k, &kn, &v, &vn) == WDB_BT_OK && kn == ref[i].klen &&
             memcmp(k, ref[i].key, kn) == 0 && same_value(w, ref, i, v, vn);
    }
    ok = ok && wdb_cursor_next(c, &k, &kn, &v, &vn) == WDB_BT_NOTFOUND;
    wdb_cursor_close(c);
    return ok;
}

#define FAIL_AT(what)                                                                 \
    do {                                                                              \
        snprintf(w->error, sizeof(w->error), "%s: step %d: %s", w->name, step, what); \
        goto out;                                                                     \
    } while (0)

/* Runs on its own thread, so it reports through w->error instead of CHECK. */
static void *run_workload(void *arg) {
    workload *w = arg;
    uint64_t rng = 0x2545F4914F6CDD1Dull ^ ((uint64_t)w->order << 8) ^ (uint64_t)w->mixed;
    ref_entry *ref = make_reference(w, &rng);
    unsigned char val[WDB_MAX_VAL];
    uint64_t live = 0;
    int step = 0;
    db d;
    if (!db_open(&d, w->name, w->frames)) FAIL_AT("open");

    for (step = 1; step <= STEPS; step++) {
        uint32_t pos = (uint32_t)(step - 1) % w->nkeys;
        uint32_t i = w->order == SEQUENTIAL ? pos
                   : w->order == REVERSE    ? w->nkeys - 1 - pos
                                            : (uint32_t)((next_random(&rng) >> 16) % w->nkeys);
        /* Phases that mostly add and phases that mostly delete, so the tree
         * both grows and empties. Ordered runs start with one pass of puts. */
        int first_pass = w->order != RANDOM && (uint32_t)step <= w->nkeys;
        unsigned put_pct = (step / (STEPS / 10)) % 2 ? 30 : 75;
        if (first_pass || (next_random(&rng) >> 16) % 100 < put_pct) {
            uint32_t version = (uint32_t)step;
            size_t n = make_value(w, i, version, val);
            if (wdb_bt_put(d.t, NULL, ref[i].key, ref[i].klen, val, n) != WDB_BT_OK) FAIL_AT("put");
            live += ref[i].version == 0;
            ref[i].version = version;
        } else {
            int want = ref[i].version ? WDB_BT_OK : WDB_BT_NOTFOUND;
            if (wdb_bt_delete(d.t, NULL, ref[i].key, ref[i].klen) != want) FAIL_AT("delete");
            live -= ref[i].version != 0;
            ref[i].version = 0;
        }
        /* After every step: this key and one other. */
        if (!get_matches(w, d.t, ref, i)) FAIL_AT("get of the changed key");
        if (!get_matches(w, d.t, ref, (uint32_t)((next_random(&rng) >> 16) % w->nkeys)))
            FAIL_AT("get of another key");
        /* Every 1,000 steps: everything. */
        if (step % 1000 == 0) {
            if (!healthy(&d, &w->report)) FAIL_AT("tree check");
            if (w->report.keys != live) FAIL_AT("key count");
            if (!scan_matches(w, d.t, ref)) FAIL_AT("full scan");
        }
    }
    if (!db_close(&d)) FAIL_AT("close");
    if (!db_open(&d, w->name, w->frames)) FAIL_AT("reopen");
    if (!healthy(&d, &w->report) || !scan_matches(w, d.t, ref)) FAIL_AT("contents after reopen");
    if (!db_close(&d)) FAIL_AT("second close");
out:
    free(ref);
    return NULL;
}

static void test_against_reference(void) {
    static workload runs[] = {
        { .name = "random", .order = RANDOM, .nkeys = 20000, .frames = 128 },
        { .name = "sequential", .order = SEQUENTIAL, .nkeys = 20000, .frames = 128 },
        { .name = "reverse", .order = REVERSE, .nkeys = 20000, .frames = 128 },
        { .name = "mixed", .order = RANDOM, .mixed = 1, .nkeys = 12000, .frames = 512 },
    };
    enum { N = sizeof(runs) / sizeof(runs[0]) };
    pthread_t th[N];
    for (int i = 0; i < N; i++) CHECK(pthread_create(&th[i], NULL, run_workload, &runs[i]) == 0);
    for (int i = 0; i < N; i++) {
        pthread_join(th[i], NULL);
        if (runs[i].error[0]) fprintf(stderr, "  %s\n", runs[i].error);
        CHECK(runs[i].error[0] == '\0');
        wdb_bt_report *r = &runs[i].report;
        printf("  %-10s %d steps: %llu keys, height %u, %llu leaves, %llu internal\n", runs[i].name,
               STEPS, (unsigned long long)r->keys, r->height, (unsigned long long)r->leaves,
               (unsigned long long)r->internals);
    }
}

/* ---------- shape ---------- */

/* Load n keys in order (or shuffled) and return the average leaf fill in %. */
static int load_and_measure(const char *name, uint32_t n, int shuffled, uint32_t *height) {
    db d;
    CHECK(db_open(&d, name, 256));
    char k[20], val[100];
    memset(val, 'v', sizeof(val));
    int ok = 1;
    for (uint32_t i = 0; i < n; i++) {
        /* 1000003 is prime, so this visits every number below n once */
        uint32_t id = shuffled ? (uint32_t)((uint64_t)i * 1000003 % n) : i;
        snprintf(k, sizeof(k), "user%012u", id);
        ok &= wdb_bt_put(d.t, NULL, k, 16, val, sizeof(val)) == WDB_BT_OK;
    }
    wdb_bt_report r;
    CHECK(ok && healthy(&d, &r) && r.keys == n);
    *height = r.height;
    CHECK(db_close(&d));
    return (int)(100 * r.leaf_bytes_used / (r.leaves * (WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE)));
}

static void test_sorted_load_fills_pages(void) {
    uint32_t h1, h2;
    int sorted = load_and_measure("sorted.db", 100000, 0, &h1);
    int shuffled = load_and_measure("shuffled.db", 100000, 1, &h2);
    printf("  leaf fill: sorted %d%%, shuffled %d%%\n", sorted, shuffled);
    CHECK(sorted >= 95);
    CHECK(shuffled >= 60);
    CHECK(h1 == 3 && h2 == 3);
}

/* The largest keys and values give the fewest entries per page, so this gets
 * tall enough to split internal pages at more than one level. */
static void test_tall_tree(void) {
    enum { N = 15000 };
    db d;
    CHECK(db_open(&d, "tall.db", 256));
    char k[WDB_MAX_KEY + 1], val[WDB_MAX_VAL];
    memset(val, 'v', sizeof(val));
    int ok = 1;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < N; i++) {
            snprintf(k, sizeof(k), "%064u", (uint32_t)((uint64_t)i * 1000003 % N));
            if (pass == 0) ok &= wdb_bt_put(d.t, NULL, k, WDB_MAX_KEY, val, sizeof(val)) == WDB_BT_OK;
            else ok &= wdb_bt_get(d.t, NULL, k, WDB_MAX_KEY, NULL, 0, NULL) == WDB_BT_OK;
        }
    }
    wdb_bt_report r;
    CHECK(ok && healthy(&d, &r) && r.keys == N);
    printf("  height %u, %llu leaves, %llu internal\n", r.height, (unsigned long long)r.leaves,
           (unsigned long long)r.internals);
    CHECK(r.height >= 4);
    CHECK(count_scan(d.t, NULL, NULL, NULL, NULL) == N);
    CHECK(db_close(&d));
}

/* ---------- failures ---------- */

/* With too few frames for a split, a put fails and changes nothing. */
static void test_failed_put_changes_nothing(void) {
    db d;
    CHECK(db_open(&d, "tiny.db", 3));
    char k[20], val[1000];
    memset(val, 'v', sizeof(val));
    unsigned char *present = calloc(2000, 1);
    int ok = 1, failures = 0, live = 0;
    uint64_t rng = 99;
    wdb_bt_report r;
    for (int i = 0; i < 2000; i++) {
        int id = (int)(next_random(&rng) % 2000);
        snprintf(k, sizeof(k), "%016d", id);
        int rc = wdb_bt_put(d.t, NULL, k, 16, val, sizeof(val));
        if (rc == WDB_BT_OK) {
            live += !present[id];
            present[id] = 1;
        } else {
            ok &= rc == WDB_BP_FULL && healthy(&d, &r) && r.keys == (uint64_t)live;
            failures++;
        }
        ok &= (wdb_bt_get(d.t, NULL, k, 16, NULL, 0, NULL) == WDB_BT_OK) == present[id];
    }
    CHECK(ok && failures > 0 && live > 3);
    CHECK(db_close(&d)); /* no page left pinned */

    /* The same file with enough frames takes everything. */
    CHECK(db_open(&d, "tiny.db", 16));
    for (int id = 0; id < 2000; id++) {
        snprintf(k, sizeof(k), "%016d", id);
        ok &= (wdb_bt_get(d.t, NULL, k, 16, NULL, 0, NULL) == WDB_BT_OK) == present[id];
        ok &= wdb_bt_put(d.t, NULL, k, 16, val, sizeof(val)) == WDB_BT_OK;
    }
    CHECK(ok && healthy(&d, &r) && r.keys == 2000);
    CHECK(db_close(&d));
    free(present);
}

/* Damage one page through the pool, expect the check to object, repair it. */
static void expect_caught(db *d, wdb_pgno pgno, void (*damage)(unsigned char *page)) {
    unsigned char saved[WDB_PAGE_SIZE];
    wdb_page *pg;
    CHECK(wdb_bp_fetch(d->bp, pgno, &pg) == WDB_BP_OK);
    unsigned char *page = wdb_page_data(pg);
    memcpy(saved, page, WDB_PAGE_SIZE);
    damage(page);
    wdb_bt_report r;
    CHECK(wdb_bt_check(d->t, &r) == WDB_DISK_CORRUPT && r.problem != NULL);
    memcpy(page, saved, WDB_PAGE_SIZE);
    CHECK(wdb_bp_unpin(d->bp, pg, 0) == WDB_BP_OK);
    CHECK(wdb_bt_check(d->t, &r) == WDB_BT_OK);
}

static void swap_slots(unsigned char *p) {
    uint32_t a = wdb_get32(p, WDB_PG_HEADER_SIZE);
    wdb_put32(p, WDB_PG_HEADER_SIZE, wdb_get32(p, WDB_PG_HEADER_SIZE + 4));
    wdb_put32(p, WDB_PG_HEADER_SIZE + 4, a);
}
static void break_link(unsigned char *p) { wdb_put32(p, WDB_PG_LINK, 0); }
static void change_type(unsigned char *p) { p[WDB_PG_TYPE] ^= 3; }
static void bad_offset(unsigned char *p) { wdb_put16(p, WDB_PG_HEADER_SIZE, WDB_PAGE_SIZE - 2); }
static void bad_free_start(unsigned char *p) { wdb_put16(p, WDB_PG_FREE_START, 33); }
static unsigned char *first_key(unsigned char *p, unsigned hdr) {
    return p + wdb_get16(p, WDB_PG_HEADER_SIZE) + hdr;
}
static void leaf_key_too_low(unsigned char *p) { first_key(p, WDB_LEAF_CELL_HDR)[0] = 0; }
static void separator_too_low(unsigned char *p) { first_key(p, WDB_INTERNAL_CELL_HDR)[0] = 0; }
static void swap_children(unsigned char *p) {
    unsigned char *c = p + wdb_get16(p, WDB_PG_HEADER_SIZE);
    uint32_t a = wdb_get32(p, WDB_PG_LINK);
    wdb_put32(p, WDB_PG_LINK, wdb_get32(c, 1));
    wdb_put32(c, 1, a);
}

static void test_check_catches_damage(void) {
    db d;
    CHECK(db_open(&d, "damage.db", 64));
    char k[20], val[100];
    memset(val, 'v', sizeof(val));
    int ok = 1;
    for (int i = 0; i < 1000; i++) {
        snprintf(k, sizeof(k), "%016d", i);
        ok &= wdb_bt_put(d.t, NULL, k, 16, val, sizeof(val)) == WDB_BT_OK;
    }
    wdb_pgno root = wdb_bp_root(d.bp);
    wdb_page *pg;
    CHECK(ok);
    CHECK(wdb_bp_fetch(d.bp, root, &pg) == WDB_BP_OK);
    wdb_pgno leaf = wdb_node_child(wdb_page_data(pg), 2);
    CHECK(wdb_bp_unpin(d.bp, pg, 0) == WDB_BP_OK);

    expect_caught(&d, leaf, swap_slots);
    expect_caught(&d, leaf, break_link);
    expect_caught(&d, leaf, change_type);
    expect_caught(&d, leaf, bad_offset);
    expect_caught(&d, leaf, bad_free_start);
    expect_caught(&d, leaf, leaf_key_too_low);
    expect_caught(&d, root, separator_too_low);
    expect_caught(&d, root, swap_children);
    expect_caught(&d, root, change_type);
    CHECK(db_close(&d));
}

/* ---------- threads ---------- */

#define WRITERS 4
#define READERS 4
#define PER_WRITER 3000

struct task { db *d; int id; int errors; };
static atomic_int writers_left;
static atomic_uint progress[WRITERS]; /* keys below this are in the tree */

static void thread_key(char k[17], int writer, uint32_t n) {
    /* scatter each writer's keys among the others' */
    char buf[40];
    snprintf(buf, sizeof(buf), "%08x%02d%06u", n * 2654435761u, writer, n);
    memcpy(k, buf, 16);
    k[16] = '\0';
}

static void *writer_main(void *arg) {
    struct task *w = arg;
    char k[17], val[120];
    for (uint32_t n = 0; n < PER_WRITER; n++) {
        thread_key(k, w->id, n);
        memset(val, (int)('a' + n % 26), sizeof(val));
        if (wdb_bt_put(w->d->t, NULL, k, 16, val, 20 + n % 100) != WDB_BT_OK) w->errors++;
        /* also add and remove a key nobody else looks at */
        k[15] = '!';
        if (wdb_bt_put(w->d->t, NULL, k, 16, "x", 1) != WDB_BT_OK) w->errors++;
        if (wdb_bt_delete(w->d->t, NULL, k, 16) != WDB_BT_OK) w->errors++;
        atomic_store(&progress[w->id], n + 1);
    }
    atomic_fetch_sub(&writers_left, 1);
    return NULL;
}

/* Whatever a writer has finished putting must be there, whole. */
static void *reader_main(void *arg) {
    struct task *r = arg;
    uint64_t rng = 0x9e3779b97f4a7c15ull * (uint64_t)(r->id + 1);
    char k[17], val[120];
    for (int i = 0; i < 8000; i++) {
        int writer = (int)((next_random(&rng) >> 16) % WRITERS);
        uint32_t done = atomic_load(&progress[writer]);
        if (done == 0) continue;
        uint32_t n = (uint32_t)((next_random(&rng) >> 16) % done);
        size_t len = 0;
        thread_key(k, writer, n);
        if (wdb_bt_get(r->d->t, NULL, k, 16, val, sizeof(val), &len) != WDB_BT_OK || len != 20 + n % 100 ||
            val[0] != (char)('a' + n % 26) || val[len - 1] != val[0])
            r->errors++;
        if (i % 400 == 0) {
            uint32_t want = 0;
            for (int j = 0; j < WRITERS; j++) want += atomic_load(&progress[j]);
            int got = count_scan(r->d->t, NULL, NULL, NULL, NULL);
            if (got < (int)want) r->errors++;
        }
    }
    return NULL;
}

static void *flusher_main(void *arg) {
    struct task *f = arg;
    while (atomic_load(&writers_left) > 0)
        if (wdb_bp_flush_all(f->d->bp) != WDB_BP_OK) f->errors++;
    return NULL;
}

static void test_concurrent_readers_and_writers(void) {
    db d;
    CHECK(db_open(&d, "threads.db", 64));
    pthread_t th[WRITERS + READERS + 1];
    struct task task[WRITERS + READERS + 1];
    atomic_store(&writers_left, WRITERS);
    for (int i = 0; i < WRITERS + READERS + 1; i++) {
        task[i] = (struct task){ .d = &d, .id = i };
        void *(*fn)(void *) = i < WRITERS ? writer_main
                            : i < WRITERS + READERS ? reader_main : flusher_main;
        CHECK(pthread_create(&th[i], NULL, fn, &task[i]) == 0);
    }
    for (int i = 0; i < WRITERS + READERS + 1; i++) {
        pthread_join(th[i], NULL);
        CHECK(task[i].errors == 0);
    }
    wdb_bt_report r;
    CHECK(healthy(&d, &r) && r.keys == WRITERS * PER_WRITER);
    CHECK(count_scan(d.t, NULL, NULL, NULL, NULL) == WRITERS * PER_WRITER);
    CHECK(db_close(&d));
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_put_get_delete);
    RUN(test_scan_ranges);
    RUN(test_changes_during_scan);
    RUN(test_against_reference);
    RUN(test_sorted_load_fills_pages);
    RUN(test_tall_tree);
    RUN(test_failed_put_changes_nothing);
    RUN(test_check_catches_damage);
    RUN(test_concurrent_readers_and_writers);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_btree");
}
