/* walrus-shell: an interactive prompt for a walrusdb database.
 *
 *   walrus-shell <database directory>
 *
 * Reads commands from standard input, so it can also run a script:
 *   echo 'scan' | walrus-shell ./demo.db
 * The prompt is shown only on a terminal, as walrus*> while a transaction is
 * open. In a script, the exit status is 1 if any command failed.
 */
#define _POSIX_C_SOURCE 200809L
#include <walrus.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fmt.h"

static volatile sig_atomic_t interrupted, terminated;
static void on_interrupt(int sig) { (void)sig; interrupted = 1; }
static void on_terminate(int sig) { (void)sig; interrupted = terminated = 1; }

typedef struct {
    wdb *db;
    wdb_txn *txn;     /* NULL outside begin ... commit */
    uint64_t changes; /* made in txn */
} session;

static const char help[] =
    "  put <key> <value>   store a value (the rest of the line)\n"
    "  get <key>           show a value\n"
    "  del <key>           remove a key\n"
    "  scan [from [to]]    list keys in order, up to but not including 'to'\n"
    "  begin               start a transaction\n"
    "  commit              keep its changes\n"
    "  abort               undo its changes\n"
    "  .tree               shape of the B+tree\n"
    "  .stats              cache, file and log statistics\n"
    "  .page <number>      what is on one page\n"
    "  .check              verify the whole tree\n"
    "  .sync               make a checkpoint now\n"
    "  .help               this list\n"
    "  .exit               leave (also Ctrl-D); an open transaction is undone\n"
    "Outside a transaction, every put and del is on disk when it says OK.\n";

/* Show any bytes safely on a terminal. */
static void print_bytes(const void *data, size_t n) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) {
        if (p[i] < 0x20 || p[i] == 0x7f) printf("\\x%02x", p[i]);
        else putchar(p[i]);
    }
}

static int fail(int rc) {
    printf("error: %s\n", wdb_strerror(rc));
    return -1;
}

static int usage(const char *text) {
    printf("usage: %s\n", text);
    return -1;
}

/* Cut the next word off *rest; returns "" if there is none. */
static char *next_word(char **rest) {
    char *word = *rest + strspn(*rest, " \t");
    char *end = word + strcspn(word, " \t");
    *rest = end;
    if (*end) *(*rest)++ = '\0';
    return word;
}

/* ---------- commands ---------- */

static const char *plural(uint64_t n) { return n == 1 ? "" : "s"; }

static int cmd_begin(session *s) {
    if (s->txn) {
        puts("a transaction is already open; commit or abort it first");
        return -1;
    }
    int rc = wdb_begin(s->db, &s->txn);
    if (rc != WDB_OK) return fail(rc);
    s->changes = 0;
    puts("OK");
    return 0;
}

/* End the open transaction, keeping its changes or not. */
static int cmd_end(session *s, int keep) {
    if (!s->txn) {
        puts("no transaction is open; start one with begin");
        return -1;
    }
    int rc = WDB_OK;
    if (keep) rc = wdb_commit(s->txn);
    else wdb_abort(s->txn);
    s->txn = NULL;
    if (rc != WDB_OK) return fail(rc);
    printf("%s %s change%s\n", keep ? "committed" : "rolled back", COMMAS(s->changes),
           plural(s->changes));
    return 0;
}

static int cmd_get(session *s, const char *key) {
    char val[WDB_VALUE_MAX];
    size_t n;
    int rc = wdb_get(s->db, s->txn, key, strlen(key), val, sizeof(val), &n);
    if (rc == WDB_NOTFOUND) {
        puts("(not found)");
        return 0;
    }
    if (rc != WDB_OK) return fail(rc);
    print_bytes(val, n);
    putchar('\n');
    return 0;
}

static int cmd_scan(session *s, const char *lo, const char *hi) {
    wdb_iter *it;
    int rc = wdb_scan(s->db, s->txn, *lo ? lo : NULL, strlen(lo), *hi ? hi : NULL, strlen(hi), &it);
    if (rc != WDB_OK) return fail(rc);
    const void *key, *val;
    size_t klen, vlen;
    while (!interrupted && (rc = wdb_iter_next(it, &key, &klen, &val, &vlen)) == WDB_OK) {
        print_bytes(key, klen);
        putchar(' ');
        print_bytes(val, vlen);
        putchar('\n');
    }
    wdb_iter_close(it);
    if (interrupted) puts("(stopped)");
    return interrupted || rc == WDB_NOTFOUND ? 0 : fail(rc);
}

static int cmd_tree(wdb *db, int verify) {
    wdb_tree_info t;
    int rc = wdb_check(db, &t);
    if (rc == WDB_CORRUPT) {
        printf("DAMAGED: page %u: %s\n", t.bad_page, t.problem ? t.problem : "unreadable");
        return -1;
    }
    if (rc != WDB_OK) return fail(rc);
    if (verify) {
        printf("ok: %s keys on %s pages\n", COMMAS(t.keys),
               COMMAS(t.internal_pages + t.leaf_pages));
        return 0;
    }
    printf("height %u | root page %u | %s internal pages | %s leaves | avg leaf fill %.0f%% | "
           "%s keys\n",
           t.height, t.root_page, COMMAS(t.internal_pages), COMMAS(t.leaf_pages),
           100 * t.leaf_fill, COMMAS(t.keys));
    return 0;
}

static int cmd_stats(wdb *db) {
    wdb_stats s;
    int rc = wdb_get_stats(db, &s);
    if (rc != WDB_OK) return fail(rc);
    uint64_t lookups = s.cache_hits + s.cache_misses;
    printf("cache %s frames | hit rate %.1f%% | evictions %s | dirty %s\n", COMMAS(s.cache_pages),
           lookups ? 100.0 * (double)s.cache_hits / (double)lookups : 0.0,
           COMMAS(s.cache_evictions), COMMAS(s.cache_dirty));
    printf("file %.1f MB | %s pages | %s free\n", (double)s.file_pages * 4096 / (1024 * 1024),
           COMMAS(s.file_pages), COMMAS(s.free_pages));
    printf("log %.1f MB | commits %s | fsyncs %s | checkpoints %s\n",
           (double)s.log_bytes / (1024 * 1024), COMMAS(s.commits), COMMAS(s.log_syncs),
           COMMAS(s.checkpoints));
    return 0;
}

static int cmd_page(wdb *db, const char *arg) {
    char *end;
    errno = 0;
    unsigned long n = strtoul(arg, &end, 10);
    if (*arg < '0' || *arg > '9' || *end || errno || n > UINT32_MAX) return usage(".page <number>");
    if (n == 0) {
        puts("page 0 is the file header; see .tree and .stats");
        return 0;
    }
    int rc = wdb_dump_page(db, (uint32_t)n, stdout);
    if (rc == WDB_INVALID) {
        puts("no such page");
        return -1;
    }
    return rc == WDB_OK ? 0 : fail(rc);
}

/* Run one line. Returns 0 if it worked, -1 if not, 1 to leave. */
static int run(session *s, char *line) {
    wdb *db = s->db;
    char *rest = line;
    char *cmd = next_word(&rest);
    if (!*cmd) return 0;

    if (!strcmp(cmd, "put")) {
        char *key = next_word(&rest);
        if (!*key || !*rest) return usage("put <key> <value>");
        int rc = wdb_put(db, s->txn, key, strlen(key), rest, strlen(rest));
        if (rc != WDB_OK) return fail(rc);
        s->changes++;
        puts("OK");
        return 0;
    }

    char *a = next_word(&rest), *b = next_word(&rest);
    int args = (*a != 0) + (*b != 0) + (*next_word(&rest) != 0);
    if (!strcmp(cmd, "get")) return args == 1 ? cmd_get(s, a) : usage("get <key>");
    if (!strcmp(cmd, "scan")) return args <= 2 ? cmd_scan(s, a, b) : usage("scan [from [to]]");
    if (!strcmp(cmd, "del")) {
        if (args != 1) return usage("del <key>");
        int rc = wdb_delete(db, s->txn, a, strlen(a));
        if (rc != WDB_OK && rc != WDB_NOTFOUND) return fail(rc);
        if (rc == WDB_OK) s->changes++;
        puts(rc == WDB_OK ? "OK" : "(not found)");
        return 0;
    }
    if (!strcmp(cmd, "begin")) return cmd_begin(s);
    if (!strcmp(cmd, "commit")) return cmd_end(s, 1);
    if (!strcmp(cmd, "abort")) return cmd_end(s, 0);
    if (!strcmp(cmd, ".tree")) return cmd_tree(db, 0);
    if (!strcmp(cmd, ".check")) return cmd_tree(db, 1);
    if (!strcmp(cmd, ".stats")) return cmd_stats(db);
    if (!strcmp(cmd, ".page")) return cmd_page(db, a);
    if (!strcmp(cmd, ".sync")) {
        int rc = wdb_sync(db);
        if (rc != WDB_OK) return fail(rc);
        puts("OK");
        return 0;
    }
    if (!strcmp(cmd, ".help") || !strcmp(cmd, "help")) {
        fputs(help, stdout);
        return 0;
    }
    if (!strcmp(cmd, ".exit") || !strcmp(cmd, ".quit") || !strcmp(cmd, "exit") ||
        !strcmp(cmd, "quit"))
        return 1;
    printf("unknown command '%s'; try .help\n", cmd);
    return -1;
}

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: %s <database directory>\n", argv[0]);
        return 2;
    }
    wdb *db;
    int rc = wdb_open(argv[1], NULL, &db);
    if (rc != WDB_OK) {
        fprintf(stderr, "%s: %s%s%s\n", argv[1], wdb_strerror(rc), rc == WDB_IO ? ": " : "",
                rc == WDB_IO ? strerror(errno) : "");
        return 1;
    }

    /* Ctrl-C stops a scan or clears the line. Closing the terminal or a plain
     * kill ends the shell, but closes the database first, which makes the next
     * start quicker. */
    struct sigaction sa = { .sa_handler = on_interrupt };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_terminate;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    int interactive = isatty(STDIN_FILENO), failed = 0;
    if (interactive)
        puts("walrusdb shell. Type .help for commands.");
    wdb_stats opened;
    if (wdb_get_stats(db, &opened) == WDB_OK && opened.recovered_bytes)
        print_recovery(stdout, &opened);
    session s = { .db = db };
    char *line = NULL;
    size_t cap = 0;
    while (!terminated) {
        if (interactive) {
            fputs(s.txn ? "walrus*> " : "walrus> ", stdout);
            fflush(stdout);
        }
        interrupted = 0;
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            if (interrupted && !terminated && interactive) {
                clearerr(stdin);
                putchar('\n');
                continue;
            }
            if (interactive) putchar('\n');
            break;
        }
        if (n > 0 && line[n - 1] == '\n') line[--n] = '\0';
        int r = run(&s, line);
        if (r > 0) break;
        failed |= r < 0;
    }
    free(line);
    if (s.txn) {
        printf("transaction not committed: ");
        failed |= cmd_end(&s, 0) < 0;
    }

    rc = wdb_close(db);
    if (rc != WDB_OK) {
        fprintf(stderr, "could not close the database properly: %s\n", wdb_strerror(rc));
        return 1;
    }
    return failed && !interactive ? 1 : 0;
}
