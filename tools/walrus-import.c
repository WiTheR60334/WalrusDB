/* walrus-import: load a two-column CSV file of keys and values.
 *
 *   walrus-import [--resume-from <line>] <database directory> <file.csv>
 *
 * One pair per line: key,value. A field that contains a comma or a quote must
 * be in double quotes, with each quote inside it doubled: a,"say ""hi"", ok".
 * If the first line is exactly key,value it is taken as a header.
 *
 * Rows are loaded in batches, each one transaction. A line that cannot be loaded
 * is reported and skipped, never cut short. After an interrupted run, pass the
 * last committed line to --resume-from to carry on after it.
 *
 * (After a crash or kill -9 the database needs recovery first, which arrives in
 * stage 6.)
 */
#define _POSIX_C_SOURCE 200809L
#include <walrus.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fmt.h"

#define BATCH_ROWS 10000
/* Empty the log when it gets this big. The engine does it itself from stage 6. */
#define MAX_LOG_BYTES (64u << 20)

static volatile sig_atomic_t interrupted;
static void on_interrupt(int sig) { (void)sig; interrupted = 1; }

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Read one CSV field at p, unquoting it in place. Sets *field and *len, and *p
 * to the byte after the field: a comma, or end. Returns what is wrong, or
 * NULL. */
static const char *read_field(char **p, char *end, char **field, size_t *len) {
    char *s = *p;
    if (s == end || *s != '"') {
        char *comma = memchr(s, ',', (size_t)(end - s));
        *field = s;
        *p = comma ? comma : end;
        *len = (size_t)(*p - s);
        return memchr(s, '"', *len) ? "quote inside an unquoted field" : NULL;
    }
    char *out = *field = ++s;
    for (;; s++) {
        if (s == end) return "quoted field is not closed on this line";
        if (*s == '"' && (++s == end || *s != '"')) break;
        *out++ = *s;
    }
    if (s != end && *s != ',') return "text after a closing quote";
    *len = (size_t)(out - *field);
    *p = s;
    return NULL;
}

/* Split a line into its key and value. Returns what is wrong, or NULL. */
static const char *parse_row(char *line, size_t n, char **key, size_t *klen, char **val,
                             size_t *vlen) {
    char *p = line, *end = line + n;
    const char *problem = read_field(&p, end, key, klen);
    if (problem) return problem;
    if (p == end) return "expected two columns, found one";
    p++;
    problem = read_field(&p, end, val, vlen);
    if (problem) return problem;
    if (p != end) return "more than two columns (a value with a comma needs quotes)";
    return *klen == 0 ? "the key is empty" : NULL;
}

static int parse_line_number(const char *s, uint64_t *out) {
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (*s < '0' || *s > '9' || *end || errno) return -1;
    *out = v;
    return 0;
}

/* Commit the batch, if there is one. */
static int commit_batch(wdb *db, wdb_txn **batch) {
    if (!*batch) return WDB_OK;
    int rc = wdb_commit(*batch);
    *batch = NULL;
    wdb_stats s;
    if (rc == WDB_OK) rc = wdb_get_stats(db, &s);
    return rc == WDB_OK && s.log_bytes > MAX_LOG_BYTES ? wdb_sync(db) : rc;
}

int main(int argc, char **argv) {
    uint64_t resume = 0;
    int arg = 1;
    if (argc > 2 && !strcmp(argv[1], "--resume-from")) {
        if (parse_line_number(argv[2], &resume) != 0) {
            fprintf(stderr, "--resume-from needs a line number\n");
            return 2;
        }
        arg = 3;
    }
    if (argc - arg != 2 || argv[arg][0] == '-') {
        fprintf(stderr, "usage: %s [--resume-from <line>] <database directory> <file.csv>\n",
                argv[0]);
        return 2;
    }
    const char *dir = argv[arg], *csv = argv[arg + 1];
    FILE *in = fopen(csv, "r");
    if (!in) {
        fprintf(stderr, "%s: %s\n", csv, strerror(errno));
        return 1;
    }
    wdb *db;
    int rc = wdb_open(dir, NULL, &db);
    if (rc != WDB_OK) {
        fprintf(stderr, "%s: %s\n", dir, wdb_strerror(rc));
        fclose(in);
        return 1;
    }
    wdb_tree_info before;
    rc = wdb_check(db, &before);
    if (rc != WDB_OK) {
        fprintf(stderr, "%s: the database failed its check: %s\n", dir,
                before.problem ? before.problem : wdb_strerror(rc));
        (void)wdb_close(db);
        fclose(in);
        return 1;
    }

    struct sigaction sa = { .sa_handler = on_interrupt, .sa_flags = SA_RESTART };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* "committed" is what the last successful commit covers. */
    wdb_txn *txn = NULL;
    uint64_t line_no = 0, rows = 0, added = 0, skipped = 0;
    uint64_t committed_line = resume, committed_rows = 0, batch = 0;
    int progress = isatty(STDERR_FILENO);
    double start = now();
    char *line = NULL;
    size_t cap = 0;
    ssize_t got;
    rc = WDB_OK;
    while (!interrupted && (got = getline(&line, &cap, in)) >= 0) {
        size_t n = (size_t)got;
        line_no++;
        if (line_no <= resume) continue;
        if (n && line[n - 1] == '\n') n--;
        if (n && line[n - 1] == '\r') n--;
        if (n == 0) continue;
        if (line_no == 1 && n == 9 && !memcmp(line, "key,value", 9)) continue;

        char *key, *val;
        size_t klen, vlen;
        const char *problem = parse_row(line, n, &key, &klen, &val, &vlen);
        if (problem || klen > WDB_KEY_MAX || vlen > WDB_VALUE_MAX) {
            if (problem) fprintf(stderr, "line %llu skipped: %s\n", (unsigned long long)line_no, problem);
            else if (klen > WDB_KEY_MAX)
                fprintf(stderr, "line %llu skipped: key is %zu bytes, the limit is %d\n",
                        (unsigned long long)line_no, klen, WDB_KEY_MAX);
            else
                fprintf(stderr, "line %llu skipped: value is %zu bytes, the limit is %d\n",
                        (unsigned long long)line_no, vlen, WDB_VALUE_MAX);
            skipped++;
            continue;
        }

        /* Know which rows are new, so the final count can be checked. */
        if (!txn) rc = wdb_begin(db, &txn);
        if (rc != WDB_OK) break;
        rc = wdb_get_for_update(db, txn, key, klen, NULL, 0, NULL);
        int is_new = rc == WDB_NOTFOUND;
        if (rc == WDB_OK || is_new) rc = wdb_put(db, txn, key, klen, val, vlen);
        if (rc != WDB_OK) break;
        rows++;
        added += (uint64_t)is_new;
        if (++batch == BATCH_ROWS) {
            rc = commit_batch(db, &txn);
            if (rc != WDB_OK) break;
            batch = 0;
            committed_line = line_no;
            committed_rows = rows;
            fprintf(stderr, "%s%s rows | last committed line %llu%s", progress ? "\r" : "",
                    COMMAS(rows), (unsigned long long)line_no, progress ? "" : "\n");
        }
    }
    int read_failed = ferror(in);
    if (rc == WDB_OK) rc = commit_batch(db, &txn);
    else if (txn) wdb_abort(txn);
    if (rc == WDB_OK) {
        committed_rows = rows;
        if (line_no > committed_line) committed_line = line_no;
    }
    double seconds = now() - start;
    if (progress && rows >= BATCH_ROWS) fputc('\n', stderr);
    free(line);
    fclose(in);

    if (rc != WDB_OK) fprintf(stderr, "import stopped at line %llu: %s\n", (unsigned long long)line_no, wdb_strerror(rc));
    if (read_failed) fprintf(stderr, "%s: read error after line %llu\n", csv, (unsigned long long)line_no);
    if (interrupted) fprintf(stderr, "interrupted; use --resume-from %llu to carry on\n", (unsigned long long)committed_line);

    /* The total must match what was loaded, and the tree must be sound. */
    wdb_tree_info after;
    int verified = 0;
    if (rc == WDB_OK) {
        int check = wdb_check(db, &after);
        if (check != WDB_OK)
            fprintf(stderr, "CHECK FAILED: %s\n", after.problem ? after.problem : wdb_strerror(check));
        else if (after.keys != before.keys + added)
            fprintf(stderr, "CHECK FAILED: the database has %s keys, expected %s\n",
                    COMMAS(after.keys), COMMAS(before.keys + added));
        else
            verified = 1;
    }
    int close_rc = wdb_close(db);
    if (close_rc != WDB_OK) fprintf(stderr, "close failed: %s\n", wdb_strerror(close_rc));

    printf("imported %s rows in %.1f s (%s rows/s) | skipped %s | last committed line %s\n",
           COMMAS(committed_rows), seconds,
           COMMAS(seconds > 0 ? (uint64_t)((double)committed_rows / seconds) : 0), COMMAS(skipped),
           COMMAS(committed_line));
    if (verified)
        printf("checked: %s keys in the database, %s new and %s replaced\n", COMMAS(after.keys),
               COMMAS(added), COMMAS(rows - added));
    if (interrupted) return 130;
    return verified && close_rc == WDB_OK && !read_failed ? 0 : 1;
}
