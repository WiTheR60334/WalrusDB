#define _POSIX_C_SOURCE 200809L
#include <walrus.h> /* only the public API, as an application would */

#include "check.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-api-XXXXXX";

static const char *db_dir(const char *name) {
    static char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", tmpdir, name);
    return dir;
}

static int put(wdb *db, const char *k, const char *v) {
    return wdb_put(db, NULL, k, strlen(k), v, strlen(v));
}

static int has(wdb *db, const char *k, const char *want) {
    char buf[WDB_VALUE_MAX];
    size_t n = 0;
    return wdb_get(db, NULL, k, strlen(k), buf, sizeof(buf), &n) == WDB_OK && n == strlen(want) &&
           memcmp(buf, want, n) == 0;
}

static int count(wdb *db, const char *lo, const char *hi) {
    wdb_iter *it;
    if (wdb_scan(db, NULL, lo, lo ? strlen(lo) : 0, hi, hi ? strlen(hi) : 0, &it) != WDB_OK) return -1;
    const void *k, *v;
    size_t kn, vn;
    int n = 0, rc;
    while ((rc = wdb_iter_next(it, &k, &kn, &v, &vn)) == WDB_OK) n++;
    wdb_iter_close(it);
    return rc == WDB_NOTFOUND ? n : -1;
}

static void test_open_close_reopen(void) {
    const char *dir = db_dir("reopen");
    wdb *db;
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(put(db, "user:42", "Asha") == WDB_OK);
    CHECK(put(db, "user:43", "Ravi") == WDB_OK);
    CHECK(wdb_delete(db, NULL, "user:43", 7) == WDB_OK);
    CHECK(has(db, "user:42", "Asha"));

    wdb *second;
    CHECK(wdb_open(dir, NULL, &second) == WDB_BUSY && second == NULL);
    CHECK(wdb_close(db) == WDB_OK);

    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(has(db, "user:42", "Asha"));
    CHECK(wdb_get(db, NULL, "user:43", 7, NULL, 0, NULL) == WDB_NOTFOUND);
    CHECK(wdb_close(db) == WDB_OK);
    CHECK(wdb_close(NULL) == WDB_OK);
}

static void test_bad_arguments(void) {
    wdb *db;
    CHECK(wdb_open(NULL, NULL, &db) == WDB_INVALID && wdb_open("", NULL, &db) == WDB_INVALID);
    CHECK(wdb_open("/no/such/parent/db", NULL, &db) == WDB_IO && errno == ENOENT);

    /* a directory whose walrus.db is something else */
    char file[300];
    const char *dir = db_dir("foreign");
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(file, sizeof(file), "%s/walrus.db", dir);
    FILE *f = fopen(file, "w");
    for (int i = 0; i < 1000; i++) fputs("not a database\n", f);
    fclose(f);
    CHECK(wdb_open(dir, NULL, &db) == WDB_CORRUPT && db == NULL);

    CHECK(wdb_open(db_dir("args"), NULL, &db) == WDB_OK);
    char big[WDB_VALUE_MAX + 1] = { 0 }, buf[4];
    CHECK(wdb_put(db, NULL, "", 0, "v", 1) == WDB_INVALID);
    CHECK(wdb_put(db, NULL, NULL, 3, "v", 1) == WDB_INVALID);
    CHECK(wdb_put(db, NULL, "k", 1, NULL, 3) == WDB_INVALID);
    CHECK(wdb_put(db, NULL, big, WDB_KEY_MAX + 1, "v", 1) == WDB_TOO_LARGE);
    CHECK(wdb_put(db, NULL, "k", 1, big, WDB_VALUE_MAX + 1) == WDB_TOO_LARGE);
    CHECK(wdb_put(db, NULL, big, WDB_KEY_MAX, big, WDB_VALUE_MAX) == WDB_OK);
    CHECK(wdb_get(db, NULL, "k", 1, NULL, 4, NULL) == WDB_INVALID);
    size_t n = 0;
    CHECK(put(db, "k", "abcdef") == WDB_OK);
    CHECK(wdb_get(db, NULL, "k", 1, buf, sizeof(buf), &n) == WDB_OK && n == 6);
    CHECK(memcmp(buf, "abcd", 4) == 0);

    CHECK(wdb_close(db) == WDB_OK);

    int distinct = 1;
    for (int a = WDB_LOCK_TIMEOUT; a <= WDB_OK; a++) {
        distinct &= strcmp(wdb_strerror(a), wdb_strerror(12345)) != 0;
        for (int b = WDB_LOCK_TIMEOUT; b < a; b++) distinct &= strcmp(wdb_strerror(a), wdb_strerror(b)) != 0;
    }
    CHECK(distinct);
}

/* Load more than the smallest cache holds, then look at everything. */
static void test_scan_stats_and_check(void) {
    wdb_options opt = { .cache_pages = 1 }; /* raised to the minimum */
    wdb *db;
    CHECK(wdb_open(db_dir("stats"), &opt, &db) == WDB_OK);
    wdb_tree_info t;
    CHECK(wdb_check(db, &t) == WDB_OK && t.keys == 0 && t.height == 1 && t.leaf_fill == 0);

    char k[16], v[101];
    memset(v, 'v', 100);
    v[100] = '\0';
    int ok = 1;
    for (int i = 0; i < 10000; i++) {
        snprintf(k, sizeof(k), "key%06d", i);
        ok &= put(db, k, v) == WDB_OK;
    }
    CHECK(ok);
    CHECK(count(db, NULL, NULL) == 10000);
    CHECK(count(db, "key000100", "key000200") == 100);
    CHECK(count(db, "key009990", NULL) == 10);

    wdb_stats s;
    CHECK(put(db, "key000000", v) == WDB_OK); /* the scans pushed out every changed page */
    CHECK(wdb_get_stats(db, &s) == WDB_OK);
    CHECK(s.cache_pages == 64 && s.cache_evictions > 0 && s.cache_dirty > 0);
    CHECK(s.cache_hits > s.cache_misses && s.cache_misses > 0);
    CHECK(wdb_check(db, &t) == WDB_OK && t.problem == NULL);
    CHECK(t.keys == 10000 && t.height == 3 && t.leaf_fill > 0.9 && t.leaf_fill <= 1);
    CHECK(s.file_pages == 1 + s.free_pages + t.leaf_pages + t.internal_pages);

    CHECK(wdb_sync(db) == WDB_OK);
    CHECK(wdb_get_stats(db, &s) == WDB_OK && s.cache_dirty == 0);

    FILE *f = tmpfile();
    char text[200] = "";
    CHECK(wdb_dump_page(db, t.root_page, f) == WDB_OK);
    rewind(f);
    CHECK(fgets(text, sizeof(text), f) && strstr(text, "internal"));
    fclose(f);
    CHECK(wdb_dump_page(db, 0, stdout) == WDB_INVALID);
    CHECK(wdb_dump_page(db, 4000000000u, stdout) == WDB_INVALID);
    CHECK(wdb_close(db) == WDB_OK);
}

/* Damage on disk is reported, not returned as data. */
static void test_damage_is_reported(void) {
    const char *dir = db_dir("damage");
    char file[300], k[16];
    snprintf(file, sizeof(file), "%s/walrus.db", dir);
    wdb *db;
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    for (int i = 0; i < 500; i++) {
        snprintf(k, sizeof(k), "key%06d", i);
        CHECK(put(db, k, "some value that takes up a bit of room") == WDB_OK);
    }
    CHECK(wdb_close(db) == WDB_OK);
    FILE *f = fopen(file, "r+");
    CHECK(f && fseek(f, 1 * 4096 + 4000, SEEK_SET) == 0); /* page 1, the first leaf */
    fputs("XX", f);
    fclose(f);

    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(wdb_get(db, NULL, "key000000", 9, NULL, 0, NULL) == WDB_CORRUPT);
    CHECK(has(db, "key000499", "some value that takes up a bit of room"));
    CHECK(count(db, NULL, NULL) == -1);
    wdb_tree_info t;
    CHECK(wdb_check(db, &t) == WDB_CORRUPT && t.bad_page == 1 && t.problem != NULL);
    CHECK(wdb_close(db) == WDB_OK);
}

/* One handle, many threads, with syncs alongside. */
struct task { wdb *db; int id, errors; };

static void *thread_main(void *arg) {
    struct task *t = arg;
    char k[32], v[32];
    for (int i = 0; i < 2000; i++) {
        snprintf(k, sizeof(k), "%d:%d", i % 97, t->id * 10000 + i);
        snprintf(v, sizeof(v), "v%d", i);
        if (put(t->db, k, v) != WDB_OK || !has(t->db, k, v)) t->errors++;
        if (i % 2 && wdb_delete(t->db, NULL, k, strlen(k)) != WDB_OK) t->errors++;
        if (i % 500 == 0 && (wdb_sync(t->db) != WDB_OK || count(t->db, NULL, NULL) < 0)) t->errors++;
    }
    return NULL;
}

static void share(const char *dir, const wdb_options *opt) {
    wdb *db;
    CHECK(wdb_open(dir, opt, &db) == WDB_OK);
    pthread_t th[8];
    struct task task[8];
    for (int i = 0; i < 8; i++) {
        task[i] = (struct task){ db, i, 0 };
        CHECK(pthread_create(&th[i], NULL, thread_main, &task[i]) == 0);
    }
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        CHECK(task[i].errors == 0);
    }
    wdb_stats s;
    CHECK(wdb_get_stats(db, &s) == WDB_OK && s.commits >= 8 * 1000);
    if (opt->group_commit >= 0) CHECK(s.log_syncs < s.commits);
    else CHECK(s.log_syncs > s.commits / 2); /* nearly all, but for close calls */
    CHECK(wdb_close(db) == WDB_OK);
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    wdb_tree_info t;
    CHECK(wdb_check(db, &t) == WDB_OK && t.keys == 8 * 1000);
    CHECK(wdb_close(db) == WDB_OK);
}

static void test_shared_handle(void) {
    share(db_dir("threads"), &(wdb_options){ .cache_pages = 64 });
    share(db_dir("threads2"), &(wdb_options){ .cache_pages = 64, .group_commit = -1,
                                              .cache_policy = WDB_CACHE_LRU });
}

/* A thread on its own needs a sync for every commit, with or without group
 * commit. A read needs none. */
static void test_one_sync_per_commit(void) {
    for (int group = -1; group <= 1; group++) {
        wdb *db;
        wdb_stats a, b;
        CHECK(wdb_open(db_dir("syncs"), &(wdb_options){ .group_commit = group }, &db) == WDB_OK);
        CHECK(wdb_get_stats(db, &a) == WDB_OK);
        for (int i = 0; i < 20; i++) {
            const char *v = i % 2 ? "x" : "y";
            CHECK(put(db, "k", v) == WDB_OK && has(db, "k", v));
        }
        CHECK(wdb_get_stats(db, &b) == WDB_OK);
        CHECK(b.commits - a.commits == 20 && b.log_syncs - a.log_syncs == 20);
        CHECK(wdb_close(db) == WDB_OK);
    }
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_open_close_reopen);
    RUN(test_bad_arguments);
    RUN(test_scan_stats_and_check);
    RUN(test_damage_is_reported);
    RUN(test_shared_handle);
    RUN(test_one_sync_per_commit);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_walrus");
}
