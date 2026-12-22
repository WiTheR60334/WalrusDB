#include <string.h>

#include "btree.h"
#include "btree_internal.h"

static void print_bytes(FILE *out, const unsigned char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] >= 0x20 && p[i] < 0x7f && p[i] != '\\') fputc(p[i], out);
        else fprintf(out, "\\x%02x", p[i]);
    }
}

int wdb_bt_dump_page(wdb_btree *t, wdb_pgno pgno, FILE *out) {
    unsigned char page[WDB_PAGE_SIZE];
    wdb_page *pg;
    pthread_rwlock_rdlock(&t->lock);
    int rc = wdb_bp_fetch(t->bp, pgno, &pg);
    if (rc == WDB_BP_OK) {
        memcpy(page, wdb_page_data(pg), WDB_PAGE_SIZE);
        wdb_bp_unpin(t->bp, pg, 0);
    }
    pthread_rwlock_unlock(&t->lock);
    if (rc != WDB_BP_OK) return rc;

    uint8_t type = wdb_page_type(page);
    wdb_pgno link = wdb_get32(page, WDB_PG_LINK);
    if (type == WDB_PAGE_FREE || type == WDB_PAGE_NEW) {
        fprintf(out, "page %u | %s", pgno, type == WDB_PAGE_FREE ? "free" : "new, unused");
        if (type == WDB_PAGE_FREE && link) fprintf(out, " | next free page %u", link);
        fputc('\n', out);
        return WDB_BT_OK;
    }
    if (wdb_node_problem(page)) return WDB_DISK_CORRUPT;

    int is_leaf = type == WDB_PAGE_LEAF;
    unsigned n = wdb_node_count(page), room = WDB_PAGE_SIZE - WDB_PG_HEADER_SIZE;
    fprintf(out, "page %u | %s | %u keys | %u of %u bytes used", pgno,
            is_leaf ? "leaf" : "internal", n, wdb_node_used(page), room);
    if (is_leaf && link) fprintf(out, " | next leaf %u", link);
    fputc('\n', out);
    if (!is_leaf) fprintf(out, "  child page %u: keys before the first one below\n", link);
    for (unsigned i = 0; i < n; i++) {
        size_t klen, vlen;
        const unsigned char *key = wdb_node_key(page, i, &klen);
        fprintf(out, "  slot %-3u at %-4u  ", i,
                wdb_get16(page, WDB_PG_HEADER_SIZE + i * WDB_SLOT_SIZE));
        print_bytes(out, key, klen);
        if (is_leaf) {
            (void)wdb_leaf_val(page, i, &vlen);
            fprintf(out, "  (%zu-byte value)\n", vlen);
        } else {
            fprintf(out, "  -> child page %u\n", wdb_node_child(page, i + 1));
        }
    }
    return WDB_BT_OK;
}
