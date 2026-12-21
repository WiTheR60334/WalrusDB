#include "failpoint.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FP_NAME_MAX 64

static pthread_mutex_t fp_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_int fp_state;          /* 0 = not parsed, 1 = none set, 2 = armed */
static char fp_name[FP_NAME_MAX];
static unsigned long fp_target = 1;  /* crash on this hit number */
static unsigned long fp_hits;

static void parse_env_locked(void) {
    const char *env = getenv("WALRUS_FAILPOINT");
    if (!env || !*env) {
        atomic_store(&fp_state, 1);
        return;
    }
    const char *colon = strchr(env, ':');
    size_t len = colon ? (size_t)(colon - env) : strlen(env);
    if (len == 0 || len >= sizeof(fp_name)) {
        dprintf(STDERR_FILENO, "walrusdb: ignoring malformed WALRUS_FAILPOINT=%s\n", env);
        atomic_store(&fp_state, 1);
        return;
    }
    memcpy(fp_name, env, len);
    fp_name[len] = '\0';
    fp_target = 1;
    if (colon) {
        char *end = NULL;
        unsigned long n = strtoul(colon + 1, &end, 10);
        if (!end || *end != '\0' || n == 0) {
            dprintf(STDERR_FILENO, "walrusdb: ignoring malformed WALRUS_FAILPOINT=%s\n", env);
            atomic_store(&fp_state, 1);
            return;
        }
        fp_target = n;
    }
    fp_hits = 0;
    atomic_store(&fp_state, 2);
}

void wdb_failpoint_hit(const char *name) {
    int state = atomic_load(&fp_state);
    if (state == 1 || !name) return;

    pthread_mutex_lock(&fp_mutex);
    if (atomic_load(&fp_state) == 0) parse_env_locked();
    if (atomic_load(&fp_state) == 2 && strcmp(fp_name, name) == 0 && ++fp_hits >= fp_target) {
        dprintf(STDERR_FILENO, "walrusdb TEST FAILPOINT: crashing at %s (hit %lu)\n",
                name, fp_hits);
        _exit(WDB_EXIT_FAILPOINT);
    }
    pthread_mutex_unlock(&fp_mutex);
}

void wdb_failpoint_reset(void) {
    pthread_mutex_lock(&fp_mutex);
    atomic_store(&fp_state, 0);
    fp_name[0] = '\0';
    fp_target = 1;
    fp_hits = 0;
    pthread_mutex_unlock(&fp_mutex);
}
