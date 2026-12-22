/* Application-side key locks, for engines whose multi-key writes are not
 * isolated from each other. Two keys are always locked in the same order, so
 * transfers cannot deadlock. */
#ifndef WALRUS_BENCH_KEYLOCKS_H
#define WALRUS_BENCH_KEYLOCKS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define LOCK_STRIPES 1024

typedef struct {
    pthread_mutex_t stripes[LOCK_STRIPES];
} keylocks;

static inline void keylocks_init(keylocks *l) {
    for (int i = 0; i < LOCK_STRIPES; i++) pthread_mutex_init(&l->stripes[i], NULL);
}

static inline void keylocks_destroy(keylocks *l) {
    for (int i = 0; i < LOCK_STRIPES; i++) pthread_mutex_destroy(&l->stripes[i]);
}

static inline unsigned keylocks_stripe(const void *key, size_t klen) {
    uint32_t h = 2166136261u; /* FNV-1a */
    const unsigned char *p = key;
    for (size_t i = 0; i < klen; i++) h = (h ^ p[i]) * 16777619u;
    return h % LOCK_STRIPES;
}

static inline void keylocks_lock2(keylocks *l, const void *a, const void *b, size_t klen) {
    unsigned x = keylocks_stripe(a, klen), y = keylocks_stripe(b, klen);
    pthread_mutex_lock(&l->stripes[x < y ? x : y]);
    if (x != y) pthread_mutex_lock(&l->stripes[x < y ? y : x]);
}

static inline void keylocks_unlock2(keylocks *l, const void *a, const void *b, size_t klen) {
    unsigned x = keylocks_stripe(a, klen), y = keylocks_stripe(b, klen);
    if (x != y) pthread_mutex_unlock(&l->stripes[x < y ? y : x]);
    pthread_mutex_unlock(&l->stripes[x < y ? x : y]);
}

#endif
