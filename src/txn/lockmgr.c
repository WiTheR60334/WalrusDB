#include "lockmgr.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define SHARDS 64
#define BUCKETS 256 /* per shard */

enum { TAG_KEY = 'k', TAG_PAGE = 'p' };

/* One transaction's share in one lock. In two lists: the lock's holders and the
 * transaction's locks. */
typedef struct lock_hold {
    struct lock *lock;
    const wdb_locker *who;
    wdb_lock_mode mode;
    struct lock_hold *next_holder;
    struct lock_hold *next_held;
} hold;

typedef struct waiter {
    struct waiter *next;
} waiter;

/* Exists only while someone holds it or waits for it. */
typedef struct lock {
    struct lock *next; /* in its bucket */
    wdb_lock_id id;
    hold *holders;
    waiter *line; /* first in line first */
} lock;

/* Locks are spread over shards so that unrelated requests do not meet. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t changed; /* some lock here with waiters changed */
    lock *buckets[BUCKETS];
} shard;

struct wdb_lockmgr {
    shard shards[SHARDS];
};

/* ---------- names ---------- */

static void set_id(wdb_lock_id *id, unsigned char tag, const void *data, size_t n) {
    id->len = (uint8_t)(n + 1);
    id->name[0] = tag;
    memcpy(id->name + 1, data, n);
    uint32_t h = 2166136261u; /* FNV-1a */
    for (size_t i = 0; i <= n; i++) h = (h ^ id->name[i]) * 16777619u;
    id->hash = h ^ (h >> 15);
}

void wdb_lock_id_key(wdb_lock_id *id, const void *key, size_t klen) {
    set_id(id, TAG_KEY, key, klen);
}

void wdb_lock_id_page(wdb_lock_id *id, wdb_pgno pgno) {
    set_id(id, TAG_PAGE, &pgno, sizeof(pgno));
}

/* ---------- create / destroy ---------- */

wdb_lockmgr *wdb_lockmgr_create(void) {
    wdb_lockmgr *lm = calloc(1, sizeof(*lm));
    if (!lm) return NULL;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    for (int i = 0; i < SHARDS; i++) {
        pthread_mutex_init(&lm->shards[i].mu, NULL);
        pthread_cond_init(&lm->shards[i].changed, &attr);
    }
    pthread_condattr_destroy(&attr);
    return lm;
}

void wdb_lockmgr_destroy(wdb_lockmgr *lm) {
    if (!lm) return;
    for (int i = 0; i < SHARDS; i++) {
        pthread_cond_destroy(&lm->shards[i].changed);
        pthread_mutex_destroy(&lm->shards[i].mu);
    }
    free(lm);
}

/* ---------- inside a shard (call with its mutex held) ---------- */

static shard *shard_of(wdb_lockmgr *lm, const wdb_lock_id *id) {
    return &lm->shards[id->hash % SHARDS];
}

static lock **find(shard *s, const wdb_lock_id *id) {
    lock **at = &s->buckets[id->hash / SHARDS % BUCKETS];
    while (*at && ((*at)->id.hash != id->hash || (*at)->id.len != id->len ||
                   memcmp((*at)->id.name, id->name, id->len) != 0))
        at = &(*at)->next;
    return at;
}

static void drop_if_unused(shard *s, lock *l) {
    if (l->holders || l->line) return;
    *find(s, &l->id) = l->next;
    free(l);
}

static hold *hold_of(const lock *l, const wdb_locker *who) {
    hold *h = l->holders;
    while (h && h->who != who) h = h->next_holder;
    return h;
}

/* Is nobody else holding l in a way that conflicts with mode? */
static int compatible(const lock *l, const wdb_locker *who, wdb_lock_mode mode) {
    for (const hold *h = l->holders; h; h = h->next_holder)
        if (h->who != who && (mode == WDB_LOCK_X || h->mode == WDB_LOCK_X)) return 0;
    return 1;
}

static void leave_line(lock *l, waiter *w) {
    waiter **at = &l->line;
    while (*at != w) at = &(*at)->next;
    *at = w->next;
}

/* ---------- locking ---------- */

static int lock_it(wdb_lockmgr *lm, wdb_locker *who, const wdb_lock_id *id, wdb_lock_mode mode,
                   int may_wait, const struct timespec *deadline) {
    shard *s = shard_of(lm, id);
    int rc = WDB_LOCK_OK;
    pthread_mutex_lock(&s->mu);
    lock **at = find(s, id), *l = *at;
    hold *mine = l ? hold_of(l, who) : NULL;
    if (mine && mine->mode >= mode) goto out;

    /* Get the memory first, so that a granted lock can always be recorded. */
    hold *fresh = NULL;
    if (!mine) {
        fresh = malloc(sizeof(*fresh));
        if (!l && fresh) {
            l = calloc(1, sizeof(*l));
            if (l) {
                l->id = *id;
                *at = l;
            }
        }
        if (!fresh || !l) {
            free(fresh);
            rc = WDB_LOCK_NOMEM;
            goto out;
        }
    }

    if ((l->line && !mine) || !compatible(l, who, mode)) {
        if (!may_wait) {
            rc = WDB_LOCK_HELD;
        } else {
            waiter w = { NULL };
            if (mine) { /* an upgrade: everyone in line has to wait for us anyway */
                w.next = l->line;
                l->line = &w;
            } else {
                waiter **end = &l->line;
                while (*end) end = &(*end)->next;
                *end = &w;
            }
            while (l->line != &w || !compatible(l, who, mode)) {
                if (rc != WDB_LOCK_OK) break;
                if (pthread_cond_timedwait(&s->changed, &s->mu, deadline) == ETIMEDOUT)
                    rc = WDB_LOCK_TIMED_OUT; /* but look once more */
            }
            if (l->line == &w && compatible(l, who, mode)) rc = WDB_LOCK_OK;
            leave_line(l, &w);
            /* The next in line may be able to go too. */
            if (l->line) pthread_cond_broadcast(&s->changed);
        }
    }

    if (rc != WDB_LOCK_OK) {
        free(fresh);
        drop_if_unused(s, l);
    } else if (mine) {
        mine->mode = mode;
    } else {
        *fresh = (hold){ .lock = l, .who = who, .mode = mode, .next_holder = l->holders,
                         .next_held = who->holds };
        l->holders = fresh;
        who->holds = fresh;
    }
out:
    pthread_mutex_unlock(&s->mu);
    return rc;
}

int wdb_lock_try(wdb_lockmgr *lm, wdb_locker *who, const wdb_lock_id *id, wdb_lock_mode mode) {
    return lock_it(lm, who, id, mode, 0, NULL);
}

int wdb_lock_wait(wdb_lockmgr *lm, wdb_locker *who, const wdb_lock_id *id, wdb_lock_mode mode,
                  const struct timespec *deadline) {
    return lock_it(lm, who, id, mode, 1, deadline);
}

int wdb_lock_is_exclusive(wdb_lockmgr *lm, const wdb_locker *who, const wdb_lock_id *id) {
    shard *s = shard_of(lm, id);
    pthread_mutex_lock(&s->mu);
    const lock *l = *find(s, id);
    int blocked = l && !compatible(l, who, WDB_LOCK_S);
    pthread_mutex_unlock(&s->mu);
    return blocked;
}

int wdb_lock_owns(wdb_lockmgr *lm, const wdb_locker *who, const wdb_lock_id *id) {
    shard *s = shard_of(lm, id);
    pthread_mutex_lock(&s->mu);
    const lock *l = *find(s, id);
    const hold *h = l ? hold_of(l, who) : NULL;
    int owns = h && h->mode == WDB_LOCK_X;
    pthread_mutex_unlock(&s->mu);
    return owns;
}

/* ---------- unlocking ---------- */

static void release(wdb_lockmgr *lm, wdb_locker *who, int pages_only) {
    hold **at = &who->holds;
    while (*at) {
        hold *h = *at;
        lock *l = h->lock; /* stays alive while we hold it */
        if (pages_only && l->id.name[0] != TAG_PAGE) {
            at = &h->next_held;
            continue;
        }
        *at = h->next_held;
        shard *s = shard_of(lm, &l->id);
        pthread_mutex_lock(&s->mu);
        hold **in = &l->holders;
        while (*in != h) in = &(*in)->next_holder;
        *in = h->next_holder;
        if (l->line) pthread_cond_broadcast(&s->changed);
        drop_if_unused(s, l);
        pthread_mutex_unlock(&s->mu);
        free(h);
    }
}

void wdb_unlock_pages(wdb_lockmgr *lm, wdb_locker *who) { release(lm, who, 1); }
void wdb_unlock_all(wdb_lockmgr *lm, wdb_locker *who) { release(lm, who, 0); }

size_t wdb_lockmgr_count(wdb_lockmgr *lm) {
    size_t n = 0;
    for (int i = 0; i < SHARDS; i++) {
        pthread_mutex_lock(&lm->shards[i].mu);
        for (int b = 0; b < BUCKETS; b++)
            for (const lock *l = lm->shards[i].buckets[b]; l; l = l->next) n++;
        pthread_mutex_unlock(&lm->shards[i].mu);
    }
    return n;
}
