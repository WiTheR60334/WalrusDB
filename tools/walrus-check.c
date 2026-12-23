/* walrus-check: verify a walrusdb database.
 *
 *   walrus-check <database directory>
 *
 * Opens the database, which recovers it first if it was not closed, reads every
 * page of the tree and checks it: checksums, key order, and that the pages fit
 * together. The exit status is 0 if everything is fine and 1 if not.
 */
#define _POSIX_C_SOURCE 200809L
#include <walrus.h>

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "fmt.h"

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: %s <database directory>\n", argv[0]);
        return 2;
    }
    const char *dir = argv[1];
    char file[4096];
    struct stat st;
    snprintf(file, sizeof(file), "%s/walrus.db", dir);
    if (stat(file, &st) != 0) { /* or opening would make a new one */
        fprintf(stderr, "%s: %s\n", file, strerror(errno));
        return 1;
    }
    wdb *db;
    int rc = wdb_open(dir, NULL, &db);
    if (rc != WDB_OK) {
        fprintf(stderr, "%s: cannot open: %s\n", dir, wdb_strerror(rc));
        return 1;
    }
    wdb_stats s;
    wdb_tree_info t;
    (void)wdb_get_stats(db, &s);
    if (s.recovered_bytes) print_recovery(stdout, &s);
    rc = wdb_check(db, &t);
    if (rc == WDB_CORRUPT)
        printf("DAMAGED: page %u: %s\n", t.bad_page, t.problem ? t.problem : "unreadable");
    else if (rc != WDB_OK)
        printf("could not check: %s\n", wdb_strerror(rc));
    else
        printf("ok: %s keys on %s pages\n", COMMAS(t.keys), COMMAS(t.internal_pages + t.leaf_pages));

    /* Not dangerous, but nothing the engine does should leave any. */
    uint64_t used = 1 + t.internal_pages + t.leaf_pages + s.free_pages;
    if (rc == WDB_OK && s.file_pages > used)
        printf("note: %s pages belong to nothing\n", COMMAS(s.file_pages - used));
    int close_rc = wdb_close(db);
    if (close_rc != WDB_OK) fprintf(stderr, "%s: cannot close: %s\n", dir, wdb_strerror(close_rc));
    return rc == WDB_OK && close_rc == WDB_OK ? 0 : 1;
}
