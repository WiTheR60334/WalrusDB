#define _POSIX_C_SOURCE 200809L
#include "../../src/btree/node.h"
#include "check.h"

#include <string.h>

static uint64_t rng = 88172645463325252ull;
static uint64_t next_random(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static void put_leaf(unsigned char *page, const char *key, const void *val, size_t vlen) {
    unsigned char cell[WDB_MAX_CELL];
    unsigned len = wdb_leaf_cell(cell, key, strlen(key), val, vlen);
    int found;
    unsigned i = wdb_node_search(page, key, strlen(key), &found);
    wdb_node_edit e = { i, found, cell, len };
    CHECK(wdb_node_fits(page, &e));
    wdb_node_apply(page, &e);
    CHECK(wdb_node_problem(page) == NULL);
}

static int key_is(const unsigned char *page, unsigned i, const char *want) {
    size_t n;
    const unsigned char *k = wdb_node_key(page, i, &n);
    return n == strlen(want) && memcmp(k, want, n) == 0;
}

static void test_key_order(void) {
    CHECK(wdb_key_cmp("a", 1, "b", 1) < 0);
    CHECK(wdb_key_cmp("ab", 2, "a", 1) > 0);
    CHECK(wdb_key_cmp("a", 1, "ab", 2) < 0);
    CHECK(wdb_key_cmp("a\0", 2, "a", 1) > 0);
    CHECK(wdb_key_cmp("\xff", 1, "a", 1) > 0); /* bytes compare as unsigned */
    CHECK(wdb_key_cmp("abc", 3, "abc", 3) == 0);
}

static void test_leaf_insert_replace_remove(void) {
    unsigned char page[WDB_PAGE_SIZE] = { 0 };
    wdb_put32(page, WDB_PG_ID, 77);
    wdb_put64(page, WDB_PG_LSN, 99);
    wdb_node_init(page, WDB_PAGE_LEAF, 5);
    put_leaf(page, "mm", "1", 1);
    put_leaf(page, "zz", "22", 2);
    put_leaf(page, "aa", "", 0);
    CHECK(wdb_node_count(page) == 3);
    CHECK(key_is(page, 0, "aa") && key_is(page, 1, "mm") && key_is(page, 2, "zz"));

    put_leaf(page, "mm", "9", 1);          /* same size, in place */
    put_leaf(page, "zz", "a longer one", 12); /* new size */
    CHECK(wdb_node_count(page) == 3);
    size_t n;
    CHECK(wdb_leaf_val(page, 1, &n)[0] == '9' && n == 1);
    CHECK(memcmp(wdb_leaf_val(page, 2, &n), "a longer one", 12) == 0 && n == 12);
    (void)wdb_leaf_val(page, 0, &n);
    CHECK(n == 0);

    int found;
    CHECK(wdb_node_search(page, "b", 1, &found) == 1 && !found);
    CHECK(wdb_node_search(page, "zzz", 3, &found) == 3 && !found);
    wdb_node_remove(page, 1);
    CHECK(wdb_node_count(page) == 2 && key_is(page, 0, "aa") && key_is(page, 1, "zz"));
    wdb_node_remove(page, 1);
    wdb_node_remove(page, 0);
    CHECK(wdb_node_count(page) == 0 && wdb_node_problem(page) == NULL);
    CHECK(wdb_get32(page, WDB_PG_ID) == 77 && wdb_get64(page, WDB_PG_LSN) == 99);
    CHECK(wdb_get32(page, WDB_PG_LINK) == 5);
}

/* The space of removed cells comes back when an insert needs it. */
static void test_compaction(void) {
    unsigned char page[WDB_PAGE_SIZE] = { 0 }, val[1000];
    wdb_node_init(page, WDB_PAGE_LEAF, 5);
    memset(val, 'v', sizeof(val));
    put_leaf(page, "a", val, 1000);
    put_leaf(page, "b", val, 1000);
    put_leaf(page, "c", val, 1000);
    put_leaf(page, "d", val, 1000);
    unsigned char cell[WDB_MAX_CELL];
    wdb_node_edit e = { 4, 0, cell, wdb_leaf_cell(cell, "e", 1, val, 1000) };
    CHECK(!wdb_node_fits(page, &e));
    wdb_node_remove(page, 1);
    put_leaf(page, "e", val, 1000);
    CHECK(wdb_node_count(page) == 4 && key_is(page, 1, "c") && key_is(page, 3, "e"));
    CHECK(wdb_get32(page, WDB_PG_LINK) == 5);
}

static void test_internal_children(void) {
    unsigned char page[WDB_PAGE_SIZE] = { 0 }, cell[WDB_MAX_CELL];
    wdb_node_init(page, WDB_PAGE_INTERNAL, 10);
    wdb_node_edit e = { 0, 0, cell, wdb_internal_cell(cell, "g", 1, 11) };
    wdb_node_apply(page, &e);
    e = (wdb_node_edit){ 1, 0, cell, wdb_internal_cell(cell, "p", 1, 12) };
    wdb_node_apply(page, &e);
    CHECK(wdb_node_problem(page) == NULL);
    CHECK(wdb_node_child(page, 0) == 10 && wdb_node_child(page, 1) == 11 &&
          wdb_node_child(page, 2) == 12);
    CHECK(wdb_node_child_for(page, "a", 1) == 0);
    CHECK(wdb_node_child_for(page, "g", 1) == 1); /* equal goes right */
    CHECK(wdb_node_child_for(page, "h", 1) == 1);
    CHECK(wdb_node_child_for(page, "z", 1) == 2);
}

/* Fill pages with random-size entries until one does not fit, split, and check
 * that nothing was lost and both halves are valid. */
static void split_round(uint8_t type, int max_val, int append, int *errors) {
    unsigned char left[WDB_PAGE_SIZE] = { 0 }, right[WDB_PAGE_SIZE] = { 0 }, before[WDB_PAGE_SIZE];
    unsigned char cell[WDB_MAX_CELL], val[WDB_MAX_VAL], key[WDB_MAX_KEY];
    memset(val, 'v', sizeof(val));
    wdb_node_init(left, type, 1234);
    for (uint32_t serial = 0;; serial++) {
        size_t klen = 8 + next_random() % (WDB_MAX_KEY - 7);
        uint64_t r = append ? serial : next_random();
        for (size_t i = 0; i < klen; i++) key[i] = i < 8 ? (unsigned char)(r >> (56 - 8 * i)) : 'k';
        size_t vlen = max_val ? next_random() % (uint64_t)(max_val + 1) : 0;
        unsigned len = type == WDB_PAGE_LEAF ? wdb_leaf_cell(cell, key, klen, val, vlen)
                                             : wdb_internal_cell(cell, key, klen, 5000 + serial);
        int found;
        unsigned at = wdb_node_search(left, key, klen, &found);
        wdb_node_edit e = { at, found, cell, len };
        if (wdb_node_fits(left, &e)) {
            wdb_node_apply(left, &e);
            continue;
        }
        unsigned n = wdb_node_count(left);
        memcpy(before, left, WDB_PAGE_SIZE);
        wdb_node_cut cut;
        wdb_node_plan_split(left, &e, append, &cut);
        *errors += memcmp(before, left, WDB_PAGE_SIZE) != 0; /* planning changes nothing */
        wdb_node_split(left, right, 4321, &e, &cut);
        unsigned nl = wdb_node_count(left), nr = wdb_node_count(right);
        unsigned up = type == WDB_PAGE_INTERNAL;
        *errors += wdb_node_problem(left) != NULL || wdb_node_problem(right) != NULL;
        *errors += nl == 0 || nr == 0 || nl + nr + up != n + 1;
        size_t kl, kr;
        const unsigned char *last = wdb_node_key(left, nl - 1, &kl);
        *errors += wdb_key_cmp(last, kl, cut.key, cut.klen) >= 0;
        const unsigned char *first = wdb_node_key(right, 0, &kr);
        int c = wdb_key_cmp(first, kr, cut.key, cut.klen);
        *errors += up ? c <= 0 : c != 0;
        if (up) *errors += wdb_get32(left, WDB_PG_LINK) != 1234;
        else *errors += wdb_get32(left, WDB_PG_LINK) != 4321 || wdb_get32(right, WDB_PG_LINK) != 1234;
        /* the new entry is in exactly the place it should be */
        int fl, fr;
        (void)wdb_node_search(left, key, klen, &fl);
        (void)wdb_node_search(right, key, klen, &fr);
        int is_sep = up && wdb_key_cmp(key, klen, cut.key, cut.klen) == 0;
        *errors += fl + fr + is_sep != 1;
        if (append) *errors += nr != 1;
        return;
    }
}

static void test_split_random_pages(void) {
    int errors = 0;
    for (int i = 0; i < 2000; i++) {
        split_round(WDB_PAGE_LEAF, i % 2 ? WDB_MAX_VAL : 40, i % 4 == 0, &errors);
        split_round(WDB_PAGE_INTERNAL, 0, i % 4 == 0, &errors);
    }
    CHECK(errors == 0);
}

int main(void) {
    RUN(test_key_order);
    RUN(test_leaf_insert_replace_remove);
    RUN(test_compaction);
    RUN(test_internal_children);
    RUN(test_split_random_pages);
    return CHECK_SUMMARY("test_node");
}
