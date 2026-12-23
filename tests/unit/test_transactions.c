/* Transactions as an application sees them: only walrus.h. The transfer tests
 * come from the banking project (tests/test_transactions.c), moved from account
 * files to keys. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 /* SIGXFSZ */
#include <walrus.h>

#include "check.h"

#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char tmpdir[] = "/tmp/walrus-test-transactions-XXXXXX";

static const char *db_dir(const char *name) {
    static char dir[256];
    snprintf(dir, sizeof(dir), "%s/%s", tmpdir, name);
    return dir;
}

static int put(wdb *db, wdb_txn *t, const char *k, const char *v) {
    return wdb_put(db, t, k, strlen(k), v, strlen(v));
}

/* Does k have value want? NULL = it must not exist. */
static int is(wdb *db, wdb_txn *t, const char *k, const char *want) {
    char buf[WDB_VALUE_MAX];
    size_t n = 0;
    int rc = wdb_get(db, t, k, strlen(k), buf, sizeof(buf), &n);
    if (!want) return rc == WDB_NOTFOUND;
    return rc == WDB_OK && n == strlen(want) && memcmp(buf, want, n) == 0;
}

/* Keys in a scan, or its error code. */
static int count(wdb *db, wdb_txn *t, const char *lo, const char *hi) {
    wdb_iter *it;
    const void *k, *v;
    size_t kn, vn;
    int n = 0, rc = wdb_scan(db, t, lo, lo ? strlen(lo) : 0, hi, hi ? strlen(hi) : 0, &it);
    if (rc != WDB_OK) return rc;
    while ((rc = wdb_iter_next(it, &k, &kn, &v, &vn)) == WDB_OK) n++;
    wdb_iter_close(it);
    return rc == WDB_NOTFOUND ? n : rc;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static const wdb_options quick = { .lock_timeout_ms = 40 };

/* ---------- one at a time ---------- */

static void test_commit_and_abort(void) {
    wdb *db;
    wdb_txn *t = NULL;
    CHECK(wdb_open(db_dir("basic"), NULL, &db) == WDB_OK);
    CHECK(put(db, NULL, "a", "1") == WDB_OK && put(db, NULL, "b", "2") == WDB_OK);

    CHECK(wdb_begin(db, &t) == WDB_OK);
    CHECK(put(db, t, "a", "one") == WDB_OK && put(db, t, "c", "3") == WDB_OK);
    CHECK(wdb_delete(db, t, "b", 1) == WDB_OK);
    CHECK(is(db, t, "a", "one") && is(db, t, "b", NULL) && is(db, t, "c", "3")); /* sees its own */
    CHECK(count(db, t, NULL, NULL) == 2);
    wdb_abort(t);
    CHECK(is(db, NULL, "a", "1") && is(db, NULL, "b", "2") && is(db, NULL, "c", NULL));
    CHECK(count(db, NULL, NULL, NULL) == 2);

    CHECK(wdb_begin(db, &t) == WDB_OK);
    CHECK(put(db, t, "a", "one") == WDB_OK && wdb_delete(db, t, "b", 1) == WDB_OK);
    CHECK(wdb_delete(db, t, "nothing", 7) == WDB_NOTFOUND); /* not an error for t */
    CHECK(wdb_commit(t) == WDB_OK);
    CHECK(is(db, NULL, "a", "one") && is(db, NULL, "b", NULL));

    /* ending without changes */
    wdb_stats s, s2;
    CHECK(wdb_get_stats(db, &s) == WDB_OK && s.log_bytes > 0);
    CHECK(wdb_begin(db, &t) == WDB_OK && is(db, t, "a", "one") && wdb_commit(t) == WDB_OK);
    CHECK(wdb_begin(db, &t) == WDB_OK);
    wdb_abort(t);
    CHECK(wdb_get_stats(db, &s2) == WDB_OK);
    CHECK(s2.commits == s.commits && s2.log_syncs == s.log_syncs && s2.log_bytes == s.log_bytes);
    CHECK(s.commits == 3);

    /* wrong handles */
    wdb *other;
    CHECK(wdb_open(db_dir("basic2"), NULL, &other) == WDB_OK);
    CHECK(wdb_begin(db, &t) == WDB_OK);
    wdb_iter *it;
    CHECK(put(other, t, "x", "y") == WDB_INVALID && wdb_delete(other, t, "x", 1) == WDB_INVALID);
    CHECK(wdb_get(other, t, "x", 1, NULL, 0, NULL) == WDB_INVALID);
    CHECK(wdb_get_for_update(other, t, "x", 1, NULL, 0, NULL) == WDB_INVALID);
    CHECK(wdb_scan(other, t, NULL, 0, NULL, 0, &it) == WDB_INVALID && it == NULL);
    CHECK(put(db, t, "", "y") == WDB_INVALID); /* t survives a failed call */
    CHECK(put(db, t, "x", "y") == WDB_OK && wdb_commit(t) == WDB_OK && is(db, NULL, "x", "y"));
    CHECK(wdb_commit(NULL) == WDB_INVALID);
    wdb_abort(NULL);
    CHECK(wdb_close(other) == WDB_OK);

    /* closing rolls back what is open */
    wdb_txn *t2;
    CHECK(wdb_begin(db, &t) == WDB_OK && wdb_begin(db, &t2) == WDB_OK);
    CHECK(put(db, t, "a", "lost") == WDB_OK && put(db, t, "new", "lost") == WDB_OK);
    CHECK(wdb_close(db) == WDB_OK);
    CHECK(wdb_open(db_dir("basic"), NULL, &db) == WDB_OK);
    CHECK(is(db, NULL, "a", "one") && is(db, NULL, "new", NULL) && is(db, NULL, "x", "y"));
    CHECK(wdb_close(db) == WDB_OK);
}

/* wdb_sync with and without an open transaction. */
static void test_sync(void) {
    wdb *db;
    wdb_txn *t = NULL;
    wdb_stats s;
    CHECK(wdb_open(db_dir("sync"), NULL, &db) == WDB_OK);
    CHECK(put(db, NULL, "a", "1") == WDB_OK);
    CHECK(wdb_sync(db) == WDB_OK && wdb_get_stats(db, &s) == WDB_OK);
    CHECK(s.log_bytes == 0 && s.cache_dirty == 0);
    CHECK(wdb_begin(db, &t) == WDB_OK && put(db, t, "a", "2") == WDB_OK);
    CHECK(wdb_sync(db) == WDB_OK && wdb_get_stats(db, &s) == WDB_OK);
    CHECK(s.log_bytes > 0 && s.cache_dirty == 0); /* the log is needed to undo t */
    wdb_abort(t);
    CHECK(is(db, NULL, "a", "1"));
    CHECK(wdb_sync(db) == WDB_OK && wdb_get_stats(db, &s) == WDB_OK && s.log_bytes == 0);
    CHECK(put(db, NULL, "b", "2") == WDB_OK);
    CHECK(wdb_close(db) == WDB_OK);
    CHECK(wdb_open(db_dir("sync"), NULL, &db) == WDB_OK);
    CHECK(is(db, NULL, "a", "1") && is(db, NULL, "b", "2"));
    CHECK(wdb_close(db) == WDB_OK);
}

/* ---------- isolation (one thread can play both sides) ---------- */

/* A key on a page of its own, by filling the page. */
static void spread(wdb *db) {
    char k[16], v[901];
    memset(v, '.', 900);
    v[900] = '\0';
    for (int i = 0; i < 400; i++) {
        snprintf(k, sizeof(k), "pad%05d", i * 10);
        CHECK(put(db, NULL, k, v) == WDB_OK);
    }
}

static void test_isolation(void) {
    wdb *db;
    wdb_txn *a = NULL, *b = NULL;
    CHECK(wdb_open(db_dir("isolation"), &quick, &db) == WDB_OK);
    spread(db);
    const char *near = "pad00100", *far = "pad03000";
    CHECK(put(db, NULL, near, "old") == WDB_OK && put(db, NULL, far, "old") == WDB_OK);

    /* uncommitted changes are invisible, and reading them waits */
    CHECK(wdb_begin(db, &a) == WDB_OK && wdb_begin(db, &b) == WDB_OK);
    CHECK(put(db, a, near, "new") == WDB_OK);
    double start = now_ms();
    CHECK(wdb_get(db, b, near, 8, NULL, 0, NULL) == WDB_LOCK_TIMEOUT);
    CHECK(now_ms() - start >= 39);
    CHECK(wdb_get(db, NULL, near, 8, NULL, 0, NULL) == WDB_LOCK_TIMEOUT);
    CHECK(wdb_put(db, NULL, near, 8, "x", 1) == WDB_LOCK_TIMEOUT);
    CHECK(wdb_delete(db, b, near, 8) == WDB_LOCK_TIMEOUT);
    CHECK(count(db, NULL, "pad00090", "pad00120") == WDB_LOCK_TIMEOUT);
    /* the neighbours can be read, and everything far away used freely */
    CHECK(wdb_get(db, b, "pad00110", 8, NULL, 0, NULL) == WDB_OK);
    CHECK(is(db, NULL, "pad00101", NULL));
    CHECK(put(db, b, far, "b's") == WDB_OK && count(db, NULL, "pad01000", "pad01100") == 10);
    wdb_abort(a);
    CHECK(is(db, b, near, "old")); /* b is still fine */
    CHECK(wdb_commit(b) == WDB_OK && is(db, NULL, far, "b's"));

    /* what a transaction has read stays as it is */
    CHECK(wdb_begin(db, &a) == WDB_OK && wdb_begin(db, &b) == WDB_OK);
    CHECK(is(db, a, near, "old") && is(db, b, near, "old")); /* readers share */
    CHECK(is(db, a, "pad00105", NULL));
    CHECK(put(db, NULL, near, "new") == WDB_LOCK_TIMEOUT);
    CHECK(put(db, b, near, "new") == WDB_LOCK_TIMEOUT);
    CHECK(put(db, NULL, "pad00105", "appears") == WDB_LOCK_TIMEOUT); /* also what is not there */
    wdb_abort(b);
    CHECK(put(db, a, near, "new") == WDB_OK); /* the only reader may go on to write */
    CHECK(wdb_commit(a) == WDB_OK && is(db, NULL, near, "new"));

    /* so does a range it has scanned: no key comes or goes */
    CHECK(wdb_begin(db, &a) == WDB_OK);
    CHECK(count(db, a, "pad02000", "pad02100") == 10);
    CHECK(put(db, NULL, "pad02055", "phantom") == WDB_LOCK_TIMEOUT);
    CHECK(wdb_delete(db, NULL, "pad02050", 8) == WDB_LOCK_TIMEOUT);
    CHECK(count(db, NULL, "pad02000", "pad02100") == 10); /* others may read it */
    CHECK(count(db, a, "pad02000", "pad02100") == 10);
    CHECK(put(db, NULL, far, "elsewhere") == WDB_OK);
    CHECK(wdb_commit(a) == WDB_OK);
    CHECK(put(db, NULL, "pad02055", "now it can") == WDB_OK);

    /* get_for_update keeps other writers away before anything is written */
    CHECK(wdb_begin(db, &a) == WDB_OK && wdb_begin(db, &b) == WDB_OK);
    char v[8];
    size_t n;
    CHECK(wdb_get_for_update(db, a, near, 8, v, sizeof(v), &n) == WDB_OK && n == 3 && !memcmp(v, "new", 3));
    CHECK(wdb_get_for_update(db, a, "pad00102", 8, v, sizeof(v), &n) == WDB_NOTFOUND);
    CHECK(wdb_get_for_update(db, b, near, 8, NULL, 0, NULL) == WDB_LOCK_TIMEOUT);
    CHECK(wdb_get(db, b, near, 8, NULL, 0, NULL) == WDB_LOCK_TIMEOUT);
    CHECK(put(db, b, "pad00102", "x") == WDB_LOCK_TIMEOUT);
    wdb_abort(a);
    CHECK(wdb_get_for_update(db, b, near, 8, NULL, 0, NULL) == WDB_OK);
    CHECK(wdb_get_for_update(db, NULL, far, 8, NULL, 0, NULL) == WDB_OK);
    wdb_abort(b);

    /* an iterator can go on after a timeout */
    CHECK(wdb_begin(db, &a) == WDB_OK && put(db, a, "pad00300", "busy") == WDB_OK);
    wdb_iter *it;
    const void *k, *val;
    size_t kn, vn;
    int seen = 0, rc, waited = 0;
    CHECK(wdb_scan(db, NULL, NULL, 0, "pad00500", 8, &it) == WDB_OK);
    while ((rc = wdb_iter_next(it, &k, &kn, &val, &vn)) != WDB_NOTFOUND) {
        if (rc == WDB_OK) seen++;
        else if (rc == WDB_LOCK_TIMEOUT && !waited++) wdb_abort(a);
        else break;
    }
    wdb_iter_close(it);
    CHECK(rc == WDB_NOTFOUND && waited == 1 && seen == 50);

    wdb_tree_info info;
    CHECK(wdb_check(db, &info) == WDB_OK);
    CHECK(wdb_close(db) == WDB_OK);
}

/* ---------- money transfers ---------- */

#define ACCOUNTS 20
#define START_BALANCE 1000

static void account(char *k, int i) { snprintf(k, 16, "acct:%04d", i); }

static int open_accounts(wdb *db) {
    wdb_txn *t = NULL;
    int rc = wdb_begin(db, &t);
    for (int i = 0; i < ACCOUNTS && rc == WDB_OK; i++) {
        char k[16];
        long balance = START_BALANCE;
        account(k, i);
        rc = wdb_put(db, t, k, 9, &balance, sizeof(balance));
    }
    return rc == WDB_OK ? wdb_commit(t) : rc;
}

/* The sum of all balances, seen at one moment. -1 on any error. */
static long total(wdb *db) {
    for (;;) {
        wdb_txn *t;
        wdb_iter *it;
        const void *k, *v;
        size_t kn, vn;
        long sum = 0;
        int n = 0;
        if (wdb_begin(db, &t) != WDB_OK) return -1;
        int rc = wdb_scan(db, t, "acct:", 5, "acct;", 5, &it);
        if (rc == WDB_OK) {
            while ((rc = wdb_iter_next(it, &k, &kn, &v, &vn)) == WDB_OK) {
                long b;
                memcpy(&b, v, sizeof(b));
                if (b < 0) return -1;
                sum += b;
                n++;
            }
            wdb_iter_close(it);
        }
        wdb_abort(t);
        if (rc == WDB_NOTFOUND) return n == ACCOUNTS ? sum : -1;
        if (rc != WDB_LOCK_TIMEOUT) return -1;
    }
}

/* Move money in one transaction, trying again after a lock timeout. A failure
 * half way is simulated when fail is set. */
static int transfer(wdb *db, int from, int to, long amount, int fail) {
    char k[2][16];
    account(k[0], from < to ? from : to); /* the smaller key first */
    account(k[1], from < to ? to : from);
    int src = from < to ? 0 : 1;
    for (;;) {
        wdb_txn *t;
        long b[2];
        int rc = wdb_begin(db, &t);
        if (rc != WDB_OK) return rc;
        for (int i = 0; i < 2 && rc == WDB_OK; i++)
            rc = wdb_get_for_update(db, t, k[i], 9, &b[i], sizeof(b[i]), NULL);
        if (rc == WDB_OK && b[src] >= amount) {
            b[src] -= amount;
            b[!src] += amount;
            rc = wdb_put(db, t, k[0], 9, &b[0], sizeof(b[0]));
            if (rc == WDB_OK && !fail) rc = wdb_put(db, t, k[1], 9, &b[1], sizeof(b[1]));
        }
        if (rc == WDB_OK && !fail) return wdb_commit(t);
        wdb_abort(t);
        if (rc != WDB_LOCK_TIMEOUT) return rc;
    }
}

struct teller { wdb *db; unsigned seed; int transfers, errors; };

static void *teller_main(void *arg) {
    struct teller *me = arg;
    for (int i = 0; i < me->transfers; i++) {
        me->seed = me->seed * 1103515245 + 12345;
        unsigned r = me->seed >> 8;
        int from = (int)(r % ACCOUNTS), to = (int)((from + 1 + r / ACCOUNTS % (ACCOUNTS - 1)) % ACCOUNTS);
        if (transfer(me->db, from, to, 1 + (long)(r % 97), i % 5 == 4) != WDB_OK) me->errors++;
    }
    return NULL;
}

/* 200 transfers in 4 threads, some of which fail half way, while a reader adds
 * up the balances. */
static void test_threaded_transfers(void) {
    wdb *db;
    CHECK(wdb_open(db_dir("transfers"), NULL, &db) == WDB_OK);
    CHECK(open_accounts(db) == WDB_OK);
    pthread_t th[4];
    struct teller teller[4];
    for (unsigned i = 0; i < 4; i++) {
        teller[i] = (struct teller){ db, i + 1, 50, 0 };
        CHECK(pthread_create(&th[i], NULL, teller_main, &teller[i]) == 0);
    }
    for (int i = 0; i < 20; i++) CHECK(total(db) == ACCOUNTS * START_BALANCE);
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(teller[i].errors == 0);
    }
    CHECK(total(db) == ACCOUNTS * START_BALANCE);
    wdb_stats s;
    CHECK(wdb_get_stats(db, &s) == WDB_OK && s.commits > 100 && s.commits <= 161);
    CHECK(wdb_close(db) == WDB_OK);
    CHECK(wdb_open(db_dir("transfers"), NULL, &db) == WDB_OK);
    CHECK(total(db) == ACCOUNTS * START_BALANCE);
    CHECK(wdb_close(db) == WDB_OK);
}

/* 50 transfers in 2 processes. Only one process can have a database open, so
 * unlike in the banking project they take turns, opening it for each transfer. */
static void test_transfers_from_two_processes(void) {
    wdb *db;
    const char *dir = db_dir("processes");
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(open_accounts(db) == WDB_OK && wdb_close(db) == WDB_OK);
    fflush(NULL);
    pid_t pid[2];
    for (int p = 0; p < 2; p++) {
        pid[p] = fork();
        if (pid[p] != 0) continue;
        for (int i = 0; i < 25; i++) {
            int rc;
            while ((rc = wdb_open(dir, NULL, &db)) == WDB_BUSY)
                nanosleep(&(struct timespec){ 0, 200000 }, NULL);
            if (rc != WDB_OK) _exit(1);
            if (transfer(db, (i + p * 7) % ACCOUNTS, (i * 3 + 11 * p + 1) % ACCOUNTS == (i + p * 7) % ACCOUNTS
                                 ? (i + p * 7 + 1) % ACCOUNTS : (i * 3 + 11 * p + 1) % ACCOUNTS,
                         10 + i, 0) != WDB_OK) _exit(2);
            if (wdb_close(db) != WDB_OK) _exit(3);
        }
        _exit(0);
    }
    for (int p = 0; p < 2; p++) {
        int status = -1;
        waitpid(pid[p], &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(total(db) == ACCOUNTS * START_BALANCE);
    CHECK(wdb_close(db) == WDB_OK);
}

/* ---------- everything at once ---------- */

/* Threads run random transactions over keys that interleave on the same pages,
 * so page splits collide and lock timeouts happen. Each thread owns its keys and
 * remembers what should be in them. */
#define OWN 300
struct mixer { wdb *db; unsigned id, seed; int errors, timeouts; int version[OWN]; };

static unsigned next(struct mixer *m, unsigned n) {
    m->seed = m->seed * 1103515245 + 12345;
    return (m->seed >> 12) % n;
}

static void mixer_key(char *k, const struct mixer *m, int i) {
    snprintf(k, 24, "%05d:%u", i * 7919 % 10007, m->id);
}

/* a value that tells its version, with a length that depends on it */
static size_t mixer_value(char *v, int version) {
    size_t n = (size_t)(version * 131 % 700) + 8;
    memset(v, 'a' + version % 26, n);
    memcpy(v, &version, sizeof(version));
    return n;
}

static int mixer_check(struct mixer *m, wdb_txn *t, int i, int version) {
    char k[24], v[WDB_VALUE_MAX], want[WDB_VALUE_MAX];
    size_t n = 0;
    mixer_key(k, m, i);
    int rc = wdb_get(m->db, t, k, strlen(k), v, sizeof(v), &n);
    if (version == 0) return rc == WDB_NOTFOUND;
    return rc == WDB_OK && n == mixer_value(want, version) && memcmp(v, want, n) == 0;
}

static void *mixer_main(void *arg) {
    struct mixer *m = arg;
    for (int round = 1; round <= 150; round++) {
        int mine[OWN];
        memcpy(mine, m->version, sizeof(mine));
        wdb_txn *t;
        if (wdb_begin(m->db, &t) != WDB_OK) { m->errors++; break; }
        int rc = WDB_OK, ops = 1 + (int)next(m, 12);
        for (int o = 0; o < ops && rc == WDB_OK; o++) {
            char k[24], v[WDB_VALUE_MAX];
            int i = (int)next(m, OWN);
            mixer_key(k, m, i);
            if (next(m, 4) == 0) {
                rc = wdb_delete(m->db, t, k, strlen(k));
                if (rc == (mine[i] ? WDB_OK : WDB_NOTFOUND)) rc = WDB_OK, mine[i] = 0;
            } else {
                int version = round * 100 + o + 1;
                rc = wdb_put(m->db, t, k, strlen(k), v, mixer_value(v, version));
                if (rc == WDB_OK) mine[i] = version;
            }
            if (rc == WDB_OK && !mixer_check(m, t, i, mine[i])) m->errors++;
        }
        if (rc != WDB_OK && rc != WDB_LOCK_TIMEOUT) m->errors++;
        if (rc == WDB_LOCK_TIMEOUT) m->timeouts++;
        if (rc == WDB_OK && next(m, 3)) {
            if (wdb_commit(t) != WDB_OK) m->errors++;
            memcpy(m->version, mine, sizeof(mine));
        } else {
            wdb_abort(t);
        }
        int i = (int)next(m, OWN);
        if (!mixer_check(m, NULL, i, m->version[i])) m->errors++;
        if (round % 25 == 0) {
            int n = count(m->db, NULL, NULL, NULL);
            if (n < 0 && n != WDB_LOCK_TIMEOUT) m->errors++;
            if (wdb_sync(m->db) != WDB_OK) m->errors++;
        }
    }
    return NULL;
}

static void test_mixed_threads(void) {
    wdb *db;
    const char *dir = db_dir("mixed");
    CHECK(wdb_open(dir, &(wdb_options){ .cache_pages = 64, .lock_timeout_ms = 30 }, &db) == WDB_OK);
    pthread_t th[6];
    static struct mixer m[6];
    int keys = 0, bad = 0, timeouts = 0;
    for (unsigned i = 0; i < 6; i++) {
        m[i] = (struct mixer){ .db = db, .id = i, .seed = i * 77 + 1 };
        CHECK(pthread_create(&th[i], NULL, mixer_main, &m[i]) == 0);
    }
    for (int i = 0; i < 6; i++) {
        pthread_join(th[i], NULL);
        CHECK(m[i].errors == 0);
        timeouts += m[i].timeouts;
    }
    CHECK(timeouts > 0); /* or the test is too easy */
    for (int pass = 0; pass < 2; pass++) {
        keys = 0;
        for (int i = 0; i < 6; i++) {
            m[i].db = db;
            for (int k = 0; k < OWN; k++) {
                bad += !mixer_check(&m[i], NULL, k, m[i].version[k]);
                keys += m[i].version[k] != 0;
            }
        }
        wdb_tree_info info;
        wdb_stats s;
        CHECK(bad == 0);
        CHECK(wdb_check(db, &info) == WDB_OK && info.keys == (uint64_t)keys);
        CHECK(wdb_get_stats(db, &s) == WDB_OK);
        CHECK(s.file_pages == 1 + info.leaf_pages + info.internal_pages); /* none leaked */
        CHECK(wdb_close(db) == WDB_OK);
        CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    }
    CHECK(wdb_close(db) == WDB_OK);
}

/* ---------- after a crash ---------- */

/* A process that dies without closing: what it committed is there, what it did
 * not is gone, and the statistics say what opening had to do. */
static void test_reopen_after_a_crash(void) {
    const char *dir = db_dir("crash");
    wdb *db;
    wdb_stats s;
    for (int round = 0; round < 3; round++) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            wdb_txn *t, *t2;
            char v[2] = { (char)('0' + round), 0 };
            if (wdb_open(dir, NULL, &db) != WDB_OK) _exit(1);
            if (round && (put(db, NULL, "k", v) != WDB_OK || wdb_begin(db, &t) != WDB_OK ||
                          put(db, t, "m", v) != WDB_OK || wdb_commit(t) != WDB_OK)) _exit(2);
            if (round == 2) {
                if (wdb_begin(db, &t) != WDB_OK || put(db, t, "k", "x") != WDB_OK) _exit(3);
                if (wdb_delete(db, t, "m", 1) != WDB_OK || wdb_sync(db) != WDB_OK) _exit(4);
                if (wdb_begin(db, &t2) != WDB_OK) _exit(5);
            }
            _exit(0); /* without closing */
        }
        int status = -1;
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(wdb_open(dir, NULL, &db) == WDB_OK && wdb_get_stats(db, &s) == WDB_OK);
        CHECK((s.recovered_bytes > 0) == (round > 0));
        CHECK((s.recovered_changes > 0) == (round == 1)); /* in round 2 wdb_sync saved it all */
        CHECK(s.rolled_back == (round == 2) && s.recovery_ms >= 0 && s.log_bytes == 0);
        char want[2] = { (char)('0' + round), 0 };
        CHECK(is(db, NULL, "k", round ? want : NULL) && is(db, NULL, "m", round ? want : NULL));
        CHECK(wdb_close(db) == WDB_OK);
    }
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK && wdb_get_stats(db, &s) == WDB_OK);
    CHECK(s.recovered_bytes == 0 && s.rolled_back == 0 && is(db, NULL, "k", "2"));
    CHECK(wdb_close(db) == WDB_OK);
}

/* The log stays short by itself, even while a transaction is open. */
static void test_checkpoint_mb(void) {
    wdb *db;
    wdb_txn *t;
    wdb_stats s;
    char k[16], v[WDB_VALUE_MAX] = { 0 };
    CHECK(wdb_open(db_dir("mb"), &(wdb_options){ .checkpoint_mb = 1 }, &db) == WDB_OK);
    CHECK(wdb_begin(db, &t) == WDB_OK);
    int ok = 1;
    for (int i = 0; i < 9000; i++) {
        if (i % 1000 == 999) {
            CHECK(wdb_commit(t) == WDB_OK && wdb_begin(db, &t) == WDB_OK);
            CHECK(wdb_get_stats(db, &s) == WDB_OK && s.log_bytes < (6u << 20));
        }
        snprintf(k, sizeof(k), "%06d", i);
        ok &= wdb_put(db, t, k, 6, v, sizeof(v)) == WDB_OK;
    }
    CHECK(ok && s.checkpoints >= 5);
    wdb_abort(t);
    CHECK(wdb_close(db) == WDB_OK);
}

/* The disk refuses to grow the log: the commit fails, and so does everything
 * after it, because memory and disk no longer agree. */
static void test_failed_log_write_stops_the_engine(void) {
    const char *dir = db_dir("full");
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        wdb *db;
        wdb_txn *t, *open;
        char v[WDB_VALUE_MAX] = { 0 };
        signal(SIGXFSZ, SIG_IGN);
        if (wdb_open(dir, NULL, &db) != WDB_OK || put(db, NULL, "a", "1") != WDB_OK) _exit(1);
        if (wdb_begin(db, &open) != WDB_OK || put(db, open, "b", "2") != WDB_OK) _exit(2);
        wdb_abort(open);
        if (wdb_begin(db, &open) != WDB_OK || wdb_begin(db, &t) != WDB_OK) _exit(2);
        struct rlimit lim = { 16384, RLIM_INFINITY };
        setrlimit(RLIMIT_FSIZE, &lim);
        for (int i = 0; i < 30; i++) { /* about 60 KB of log, still in memory */
            memset(v, i, sizeof(v));
            if (wdb_put(db, t, "big", 3, v, sizeof(v)) != WDB_OK) _exit(3);
        }
        if (wdb_commit(t) != WDB_IO) _exit(4);
        if (wdb_get(db, NULL, "a", 1, NULL, 0, NULL) != WDB_IO) _exit(5);
        if (put(db, NULL, "a", "3") != WDB_IO || put(db, open, "a", "3") != WDB_IO) _exit(6);
        if (wdb_commit(open) != WDB_OK) _exit(7); /* it had no changes to lose */
        if (wdb_begin(db, &t) != WDB_IO || wdb_sync(db) != WDB_IO) _exit(8);
        if (wdb_close(db) != WDB_IO) _exit(9);
        _exit(0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    wdb *db;
    CHECK(wdb_open(dir, NULL, &db) == WDB_OK);
    CHECK(is(db, NULL, "a", "1") && is(db, NULL, "b", NULL) && is(db, NULL, "big", NULL));
    CHECK(wdb_close(db) == WDB_OK);
}

int main(void) {
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return EXIT_FAILURE;
    }
    RUN(test_commit_and_abort);
    RUN(test_sync);
    RUN(test_isolation);
    RUN(test_threaded_transfers);
    RUN(test_transfers_from_two_processes);
    RUN(test_mixed_threads);
    RUN(test_reopen_after_a_crash);
    RUN(test_checkpoint_mb);
    RUN(test_failed_log_write_stops_the_engine);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpdir);
    if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", tmpdir);
    return CHECK_SUMMARY("test_transactions");
}
