/* On-disk page format. See docs/DESIGN.md, "On-disk formats".
 *
 * All integers are little-endian and fixed width. Use the wdb_get / wdb_put
 * helpers below rather than casting, so the format does not depend on the
 * host's byte order or alignment rules. */
#ifndef WALRUS_PAGE_H
#define WALRUS_PAGE_H

#include <stdint.h>
#include <string.h>

#define WDB_PAGE_SIZE 4096u
#define WDB_FORMAT_VERSION 1u
#define WDB_MAGIC "WALRUSDB" /* 8 bytes, no terminator on disk */

typedef uint32_t wdb_pgno;   /* page number; page 0 is the file header */
#define WDB_PGNO_NONE 0u     /* "no page": page 0 is never a tree or free page */

/* ---- Page 0: the data file header ---- */
#define WDB_HDR_MAGIC          0   /* 8 */
#define WDB_HDR_VERSION        8   /* 4 */
#define WDB_HDR_PAGE_SIZE     12   /* 4 */
#define WDB_HDR_PAGE_COUNT    16   /* 4  pages in the file, header included */
#define WDB_HDR_FREELIST_HEAD 20   /* 4  first free page, 0 if none */
#define WDB_HDR_ROOT_PAGE     24   /* 4  B+tree root, 0 if no tree yet */
#define WDB_HDR_TREE_HEIGHT   28   /* 4 */
#define WDB_HDR_CHECKPOINT_LSN 32  /* 8 */
#define WDB_HDR_CHECKSUM      40   /* 4  CRC32 of the page with this field zeroed */
#define WDB_HDR_FREE_PAGES    44   /* 4  length of the free list */
#define WDB_HDR_LSN           48   /* 8  LSN of the last logged change to this page */

/* ---- Every other page: 32-byte page header ---- */
#define WDB_PG_ID          0   /* 4  must equal the page's own number */
#define WDB_PG_TYPE        4   /* 1 */
#define WDB_PG_FLAGS       5   /* 1 */
#define WDB_PG_NUM_CELLS   6   /* 2 */
#define WDB_PG_LSN         8   /* 8 */
#define WDB_PG_CHECKSUM   16   /* 4  CRC32 of the page with this field zeroed */
#define WDB_PG_LINK       20   /* 4  leaf: right sibling; internal: leftmost child;
                                      free: next free page */
#define WDB_PG_FREE_START 24   /* 2 */
#define WDB_PG_FREE_END   26   /* 2 */
#define WDB_PG_RESERVED   28   /* 4 */
#define WDB_PG_HEADER_SIZE 32

enum {
    WDB_PAGE_NEW = 0,      /* allocated, not yet formatted by the layer above */
    WDB_PAGE_LEAF = 1,
    WDB_PAGE_INTERNAL = 2,
    WDB_PAGE_FREE = 3,
};

static inline uint16_t wdb_get16(const void *page, unsigned off) {
    const unsigned char *p = (const unsigned char *)page + off;
    return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t wdb_get32(const void *page, unsigned off) {
    const unsigned char *p = (const unsigned char *)page + off;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t wdb_get64(const void *page, unsigned off) {
    return (uint64_t)wdb_get32(page, off) | (uint64_t)wdb_get32(page, off + 4) << 32;
}

static inline void wdb_put16(void *page, unsigned off, uint16_t v) {
    unsigned char *p = (unsigned char *)page + off;
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static inline void wdb_put32(void *page, unsigned off, uint32_t v) {
    unsigned char *p = (unsigned char *)page + off;
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static inline void wdb_put64(void *page, unsigned off, uint64_t v) {
    wdb_put32(page, off, (uint32_t)v);
    wdb_put32(page, off + 4, (uint32_t)(v >> 32));
}

static inline uint8_t wdb_page_type(const void *page) {
    return ((const unsigned char *)page)[WDB_PG_TYPE];
}

#endif
