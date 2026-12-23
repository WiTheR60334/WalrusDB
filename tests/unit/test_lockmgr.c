#define _POSIX_C_SOURCE 200809L
#include "../../src/txn/lockmgr.h"
#include "check.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

static struct timespec in_ms(long ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_nsec += ms * 1000000;
    t.tv_sec += t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    return t;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static wdb_lock_id key(const char *k) {
    wdb_lock_id id;
    wdb_lock_id_key(&id, k, strlen(k));
    return id;
}

static wdb_lock_id page(wdb_pgno p) {
    wdb_lock_id id;
    wdb_lock_id_page(&id, p);
    return id;
}

static void test_modes(void) {
    wdb_lockmgr *lm = wdb_lockmgr_create();
    wdb_locker a = { 0 }, b = { 0 }, c = { 0 };
    wdb_lock_id k = key("k"), other = key("other");
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_S) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &b, &k, WDB_LOCK_S) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &c, &k, WDB_LOCK_X) == WDB_LOCK_HELD);
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_X) == WDB_LOCK_HELD); /* b shares it */
    CHECK(!wdb_lock_is_exclusive(lm, &c, &k) && !wdb_lock_owns(lm, &a, &k));
    CHECK(wdb_lock_try(lm, &c, &other, WDB_LOCK_X) == WDB_LOCK_OK);
    wdb_unlock_all(lm, &b);
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_X) == WDB_LOCK_OK); /* upgrade */
    CHECK(wdb_lock_owns(lm, &a, &k) && !wdb_lock_owns(lm, &b, &k));
    CHECK(wdb_lock_is_exclusive(lm, &b, &k) && wdb_lock_is_exclusive(lm, NULL, &k));
    CHECK(!wdb_lock_is_exclusive(lm, &a, &k)); /* my own does not block me */
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_S) == WDB_LOCK_OK);
    CHECK(wdb_lock_owns(lm, &a, &k)); /* asking for less does not downgrade */
    CHECK(wdb_lock_try(lm, &b, &k, WDB_LOCK_S) == WDB_LOCK_HELD);
    wdb_unlock_all(lm, &a);
    CHECK(wdb_lock_try(lm, &b, &k, WDB_LOCK_X) == WDB_LOCK_OK);
    wdb_unlock_all(lm, &b);
    wdb_unlock_all(lm, &c);
    CHECK(wdb_lockmgr_count(lm) == 0);
    wdb_lockmgr_destroy(lm);
}

static void test_names(void) {
    wdb_lockmgr *lm = wdb_lockmgr_create();
    wdb_locker a = { 0 }, b = { 0 };
    /* a page and the key with the same bytes are different things */
    wdb_lock_id p = page(0x61616161), k = key("aaaa"), longer = key("aaaaa");
    CHECK(wdb_lock_try(lm, &a, &p, WDB_LOCK_X) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &b, &k, WDB_LOCK_X) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &a, &longer, WDB_LOCK_X) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_S) == WDB_LOCK_HELD);

    /* releasing pages leaves keys */
    for (wdb_pgno i = 0; i < 1000; i++) {
        wdb_lock_id id = page(i);
        CHECK(wdb_lock_try(lm, &a, &id, i % 2 ? WDB_LOCK_S : WDB_LOCK_X) == WDB_LOCK_OK);
    }
    CHECK(wdb_lockmgr_count(lm) == 1003);
    wdb_unlock_pages(lm, &a);
    CHECK(wdb_lockmgr_count(lm) == 2);
    CHECK(wdb_lock_try(lm, &b, &p, WDB_LOCK_X) == WDB_LOCK_OK);
    CHECK(wdb_lock_try(lm, &b, &longer, WDB_LOCK_S) == WDB_LOCK_HELD);
    wdb_unlock_all(lm, &a);
    wdb_unlock_all(lm, &b);
    CHECK(wdb_lockmgr_count(lm) == 0);
    wdb_lockmgr_destroy(lm);
}

static void test_timeout(void) {
    wdb_lockmgr *lm = wdb_lockmgr_create();
    wdb_locker a = { 0 }, b = { 0 };
    wdb_lock_id k = key("k");
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_X) == WDB_LOCK_OK);
    struct timespec t = in_ms(100);
    double start = now_ms();
    CHECK(wdb_lock_wait(lm, &b, &k, WDB_LOCK_S, &t) == WDB_LOCK_TIMED_OUT);
    double took = now_ms() - start;
    CHECK(took >= 99 && took < 5000);
    CHECK(b.holds == NULL);
    /* a request that gave up is out of the line */
    wdb_unlock_all(lm, &a);
    CHECK(wdb_lockmgr_count(lm) == 0);
    CHECK(wdb_lock_wait(lm, &b, &k, WDB_LOCK_X, &t) == WDB_LOCK_OK); /* free: deadline is moot */
    wdb_unlock_all(lm, &b);
    wdb_lockmgr_destroy(lm);
}

/* ---------- waiting threads ---------- */

struct request {
    wdb_lockmgr *lm;
    wdb_locker who;
    wdb_lock_id id;
    wdb_lock_mode mode;
    long ms;
    int rc;
    int order; /* when it was granted */
    atomic_int *clock;
};

static void *ask(void *arg) {
    struct request *r = arg;
    struct timespec t = in_ms(r->ms);
    r->rc = wdb_lock_wait(r->lm, &r->who, &r->id, r->mode, &t);
    r->order = atomic_fetch_add(r->clock, 1);
    return NULL;
}

static void nap(long ms) {
    struct timespec t = { ms / 1000, ms % 1000 * 1000000 };
    nanosleep(&t, NULL);
}

static void test_line(void) {
    wdb_lockmgr *lm = wdb_lockmgr_create();
    atomic_int clock = 0;
    wdb_locker a = { 0 }, late = { 0 };
    wdb_lock_id k = key("k");
    CHECK(wdb_lock_try(lm, &a, &k, WDB_LOCK_S) == WDB_LOCK_OK);
    struct request w = { lm, { 0 }, k, WDB_LOCK_X, 20000, 1, -1, &clock };
    struct request r = { lm, { 0 }, k, WDB_LOCK_S, 20000, 1, -1, &clock };
    struct request quits = { lm, { 0 }, k, WDB_LOCK_X, 150, 1, -1, &clock };
    pthread_t tw, tr, tq;
    CHECK(pthread_create(&tw, NULL, ask, &w) == 0);
    nap(60);
    /* a waiting writer is not overtaken by new readers */
    CHECK(wdb_lock_try(lm, &late, &k, WDB_LOCK_S) == WDB_LOCK_HELD);
    CHECK(pthread_create(&tr, NULL, ask, &r) == 0);
    nap(60);
    wdb_unlock_all(lm, &a);
    pthread_join(tw, NULL);
    CHECK(w.rc == WDB_LOCK_OK && w.order == 0 && wdb_lock_owns(lm, &w.who, &k));
    wdb_unlock_all(lm, &w.who);
    pthread_join(tr, NULL);
    CHECK(r.rc == WDB_LOCK_OK && r.order == 1);

    /* When the writer in front gives up, the reader behind it moves up although
     * nothing was unlocked. */
    struct request r2 = { lm, { 0 }, k, WDB_LOCK_S, 20000, 1, -1, &clock };
    CHECK(pthread_create(&tq, NULL, ask, &quits) == 0);
    nap(60);
    double start = now_ms();
    CHECK(pthread_create(&tr, NULL, ask, &r2) == 0);
    pthread_join(tr, NULL);
    pthread_join(tq, NULL);
    CHECK(quits.rc == WDB_LOCK_TIMED_OUT && r2.rc == WDB_LOCK_OK && now_ms() - start < 5000);

    /* an upgrade goes ahead of the line; r and r2 share the lock now */
    struct request w2 = { lm, { 0 }, k, WDB_LOCK_X, 20000, 1, -1, &clock };
    CHECK(pthread_create(&tw, NULL, ask, &w2) == 0);
    nap(60);
    struct timespec t = in_ms(50);
    CHECK(wdb_lock_wait(lm, &r.who, &k, WDB_LOCK_X, &t) == WDB_LOCK_TIMED_OUT); /* r2 is there */
    wdb_unlock_all(lm, &r2.who);
    t = in_ms(20000);
    CHECK(wdb_lock_wait(lm, &r.who, &k, WDB_LOCK_X, &t) == WDB_LOCK_OK);
    wdb_unlock_all(lm, &r.who);
    pthread_join(tw, NULL);
    CHECK(w2.rc == WDB_LOCK_OK);
    wdb_unlock_all(lm, &w2.who);
    CHECK(wdb_lockmgr_count(lm) == 0);
    wdb_lockmgr_destroy(lm);
}

/* Many threads, few keys: an exclusive holder is alone, a shared one is not with
 * a writer. The counters are plain ints, so TSan would also see a hole. */
#define KEYS 5
struct shared { wdb_lockmgr *lm; int value[KEYS]; atomic_int readers[KEYS], writers[KEYS]; };
struct worker { struct shared *s; unsigned seed; int errors, added[KEYS]; };

static void *hammer(void *arg) {
    struct worker *w = arg;
    struct shared *s = w->s;
    for (int i = 0; i < 4000; i++) {
        w->seed = w->seed * 1103515245 + 12345;
        unsigned r = w->seed >> 16;
        wdb_locker me = { 0 };
        int first = (int)(r % KEYS), write = r / KEYS % 3 == 0;
        for (int k = first; k < KEYS; k += 2) { /* ascending: no deadlock */
            char name[12];
            snprintf(name, sizeof(name), "%d", k);
            wdb_lock_id id = key(name);
            struct timespec t = in_ms(60000);
            if (wdb_lock_wait(s->lm, &me, &id, write ? WDB_LOCK_X : WDB_LOCK_S, &t) != WDB_LOCK_OK) {
                w->errors++;
                continue;
            }
            if (write) {
                if (atomic_fetch_add(&s->writers[k], 1) != 0 || atomic_load(&s->readers[k]) != 0)
                    w->errors++;
                s->value[k]++;
                w->added[k]++;
            } else {
                atomic_fetch_add(&s->readers[k], 1);
                if (atomic_load(&s->writers[k]) != 0 || s->value[k] < 0) w->errors++;
            }
        }
        for (int k = first; k < KEYS; k += 2) atomic_fetch_sub(write ? &s->writers[k] : &s->readers[k], 1);
        wdb_unlock_all(s->lm, &me);
    }
    return NULL;
}

static void test_many_threads(void) {
    static struct shared s;
    s.lm = wdb_lockmgr_create();
    pthread_t th[8];
    struct worker w[8];
    memset(w, 0, sizeof(w));
    for (unsigned i = 0; i < 8; i++) {
        w[i].s = &s;
        w[i].seed = i + 1;
        CHECK(pthread_create(&th[i], NULL, hammer, &w[i]) == 0);
    }
    int total[KEYS] = { 0 };
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        CHECK(w[i].errors == 0);
        for (int k = 0; k < KEYS; k++) total[k] += w[i].added[k];
    }
    CHECK(memcmp(total, s.value, sizeof(total)) == 0);
    CHECK(wdb_lockmgr_count(s.lm) == 0);
    wdb_lockmgr_destroy(s.lm);
}

int main(void) {
    RUN(test_modes);
    RUN(test_names);
    RUN(test_timeout);
    RUN(test_line);
    RUN(test_many_threads);
    return CHECK_SUMMARY("test_lockmgr");
}
