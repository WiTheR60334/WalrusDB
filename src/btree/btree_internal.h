/* Shared by btree.c and btree_check.c. */
#ifndef WALRUS_BTREE_INTERNAL_H
#define WALRUS_BTREE_INTERNAL_H

#include <pthread.h>

#include "btree.h"

/* An internal page has at least two children, so 2^32 pages can never make a
 * taller tree than this. */
#define WDB_MAX_HEIGHT 32

struct wdb_btree {
    wdb_bufpool *bp;
    pthread_rwlock_t lock; /* the tree-wide lock */
    wdb_pgno root;         /* same as in the file header */
    uint32_t height;       /* 1 = the root is a leaf */
    unsigned char *scratch; /* room for a few page images; only the writer uses it */
};

#endif
