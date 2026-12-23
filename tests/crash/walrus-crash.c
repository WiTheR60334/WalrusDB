/* walrus-crash: kill the database at random moments and check what is left.
 *
 *   walrus-crash [--runs N] [--seed N] [--dir path]
 *
 * Each run starts a process that works on the database with four threads, kills
 * it with SIGKILL after 50 to 500 ms, opens the database again and checks:
 *
 *   - the total of all accounts, between which two threads transfer money, is
 *     what it was at the start;
 *   - every transaction whose commit was reported back over a pipe is there, and
 *     each thread's one unreported transaction is there in full or not at all;
 *   - there is nothing else, and the tree and all its pages are sound.
 *
 * In every third run, opening the database is killed as well, now and then more
 * than once. The database is carried from run to run.
 *
 * This proves what happens when the process dies. The operating system lives on
 * and keeps what was written but not synced, so it is no test of a power failure.
 */
#define _POSIX_C_SOURCE 200809L
#include <walrus.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../tools/fmt.h"

#define ACCOUNTS 1000
#define START_BALANCE 1000
#define TELLERS 2 /* threads that transfer */
#define WRITERS 2 /* threads that put and delete */
#define THREADS (TELLERS + WRITERS)
#define KEYS 3000 /* per writer */
#define MAX_CHANGES 150

static uint64_t seed;

/* A different, repeatable stream of numbers for each purpose. */
static uint64_t mix(uint64_t x) {
    x += 0x9E3779B97F4A7C15u;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9u;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBu;
    return x ^ (x >> 31);
}
static uint32_t rnd(uint64_t *state, uint32_t n) {
    *state = mix(*state);
    return (uint32_t)(*state >> 32) % n;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

/* ---------- the work ---------- */

/* Transaction number seq of a writer. It follows from the seed alone, so the
 * checker knows what a transaction was doing that never reported back. */
typedef struct {
    int n, abort;
    struct { int key, del; } change[MAX_CHANGES];
} job;

static void make_job(job *j, int writer, uint64_t seq) {
    uint64_t r = mix(seed ^ mix((uint64_t)writer << 56 ^ seq));
    j->abort = rnd(&r, 8) == 0;
    j->n = rnd(&r, 100) == 0 ? MAX_CHANGES : 1 + (int)rnd(&r, 5);
    for (int i = 0; i < j->n; i++) {
        j->change[i].key = (int)rnd(&r, KEYS);
        j->change[i].del = rnd(&r, 4) == 0;
    }
}

static size_t writer_key(char *k, int writer, int key) {
    return (size_t)snprintf(k, 32, "put:%04d:%d", key, writer);
}

/* What transaction seq stores under a key: 20 to 700 bytes that all depend on
 * writer, key and seq. */
static size_t make_value(char *v, int writer, int key, uint64_t seq) {
    uint64_t r = mix(seq ^ mix((uint64_t)key << 8 ^ (uint64_t)writer));
    size_t n = 20 + rnd(&r, 681);
    size_t at = (size_t)snprintf(v, 24, "%llu ", (unsigned long long)seq);
    while (at < n) v[at++] = (char)('a' + rnd(&r, 26));
    return n;
}

typedef struct { int thread; uint64_t seq; } report;

typedef struct {
    wdb *db;
    int thread, fd;
    uint64_t seq; /* last transaction done */
} worker;

static _Noreturn void die(const char *what, int rc) {
    fprintf(stderr, "worker: %s: %s\n", what, wdb_strerror(rc));
    _exit(1);
}

static int get_number(wdb *db, wdb_txn *t, const char *k, size_t klen, long long *out) {
    char v[32];
    size_t n = 0;
    int rc = wdb_get_for_update(db, t, k, klen, v, sizeof(v) - 1, &n);
    v[rc == WDB_OK && n < sizeof(v) ? n : 0] = '\0';
    *out = atoll(v);
    return rc;
}

static int put_number(wdb *db, wdb_txn *t, const char *k, size_t klen, long long x) {
    char v[32];
    return wdb_put(db, t, k, klen, v, (size_t)snprintf(v, sizeof(v), "%lld", x));
}

/* Move money and count the transfer, in one transaction. */
static int transfer(worker *w, wdb_txn *t, uint64_t seq) {
    uint64_t r = mix(seed ^ mix((uint64_t)w->thread << 56 ^ seq) ^ (uint64_t)getpid());
    int a = (int)rnd(&r, ACCOUNTS), b = (int)rnd(&r, ACCOUNTS - 1);
    if (b >= a) b++;
    int lo = a < b ? a : b, hi = a < b ? b : a;
    long long amount = 1 + rnd(&r, 100), x, y;
    if (a > b) amount = -amount;
    char k[2][32], counter[32];
    size_t kn[2], cn = (size_t)snprintf(counter, sizeof(counter), "xfer:%d", w->thread);
    kn[0] = (size_t)snprintf(k[0], 32, "acct:%04d", lo);
    kn[1] = (size_t)snprintf(k[1], 32, "acct:%04d", hi);
    int rc = get_number(w->db, t, k[0], kn[0], &x);
    if (rc == WDB_OK) rc = get_number(w->db, t, k[1], kn[1], &y);
    if (rc == WDB_OK) rc = put_number(w->db, t, k[0], kn[0], x - amount);
    if (rc == WDB_OK) rc = put_number(w->db, t, k[1], kn[1], y + amount);
    if (rc == WDB_OK) rc = put_number(w->db, t, counter, cn, (long long)seq);
    return rc;
}

static int write_job(worker *w, wdb_txn *t, uint64_t seq, const job *j) {
    int writer = w->thread - TELLERS, rc = WDB_OK;
    char k[32], v[WDB_VALUE_MAX];
    for (int i = 0; i < j->n && rc == WDB_OK; i++) {
        size_t kn = writer_key(k, writer, j->change[i].key);
        if (j->change[i].del) {
            rc = wdb_delete(w->db, t, k, kn);
            if (rc == WDB_NOTFOUND) rc = WDB_OK;
        } else {
            size_t vn = make_value(v, writer, j->change[i].key, seq);
            rc = wdb_put(w->db, t, k, kn, v, vn);
        }
    }
    return rc;
}

static void *work(void *arg) {
    worker *w = arg;
    int writes = w->thread >= TELLERS;
    job j = { 0 };
    for (uint64_t seq = w->seq + 1;; seq++) {
        if (writes) make_job(&j, w->thread - TELLERS, seq);
        for (;;) {
            wdb_txn *t;
            int rc = wdb_begin(w->db, &t);
            if (rc != WDB_OK) die("begin", rc);
            rc = writes ? write_job(w, t, seq, &j) : transfer(w, t, seq);
            if (rc == WDB_OK && !j.abort) {
                rc = wdb_commit(t);
                if (rc != WDB_OK) die("commit", rc);
                break;
            }
            wdb_abort(t);
            if (rc == WDB_OK) break;
            if (rc != WDB_LOCK_TIMEOUT) die("change", rc);
        }
        report done = { w->thread, seq };
        if (write(w->fd, &done, sizeof(done)) != sizeof(done)) _exit(1);
    }
}

/* ---------- the checker ---------- */

typedef struct {
    char dir[4000];
    uint64_t done[THREADS];          /* last transaction reported */
    uint64_t holds[WRITERS][KEYS];   /* which transaction's value; 0 = no such key */
    uint64_t commits, rolled_back, runs_with_rollback, checkpoints_seen, second_kills;
    double longest_recovery_ms;
} state;

static void apply_job(uint64_t holds[KEYS], int writer, uint64_t seq) {
    job j;
    make_job(&j, writer, seq);
    if (j.abort) return;
    for (int i = 0; i < j.n; i++) holds[j.change[i].key] = j.change[i].del ? 0 : seq;
}

static int complain(const char *what) {
    printf("\nFAILED: %s\n", what);
    return -1;
}

static wdb_options random_options(uint64_t *r) {
    return (wdb_options){ .cache_pages = 64u << rnd(r, 5), .lock_timeout_ms = 50,
                          .checkpoint_mb = 1, .group_commit = rnd(r, 4) ? 1 : -1,
                          .cache_policy = rnd(r, 4) ? WDB_CACHE_CLOCK : WDB_CACHE_LRU };
}

/* Compare the database with what was reported. */
static int check(state *s, uint64_t *r) {
    static uint64_t found[WRITERS][KEYS];
    static char want[WDB_VALUE_MAX];
    char problem[200];
    memset(found, 0, sizeof(found));
    wdb *db;
    wdb_options opt = random_options(r);
    int rc = wdb_open(s->dir, &opt, &db);
    if (rc != WDB_OK) return complain(wdb_strerror(rc));

    wdb_stats st;
    wdb_tree_info info;
    (void)wdb_get_stats(db, &st);
    s->rolled_back += st.rolled_back;
    s->runs_with_rollback += st.rolled_back > 0;
    if (st.recovery_ms > s->longest_recovery_ms) s->longest_recovery_ms = st.recovery_ms;
    if (wdb_check(db, &info) != WDB_OK)
        return complain(info.problem ? info.problem : "a page cannot be read");
    if (st.file_pages != 1 + info.leaf_pages + info.internal_pages)
        return complain("the file has pages that belong to nothing");

    long long total = 0;
    int accounts = 0;
    uint64_t transfers[TELLERS] = { 0 };
    wdb_iter *it;
    const void *k, *v;
    size_t kn, vn;
    if ((rc = wdb_scan(db, NULL, NULL, 0, NULL, 0, &it)) != WDB_OK) return complain(wdb_strerror(rc));
    while ((rc = wdb_iter_next(it, &k, &kn, &v, &vn)) == WDB_OK) {
        char key[WDB_KEY_MAX + 1], val[WDB_VALUE_MAX + 1];
        int n, w;
        memcpy(key, k, kn);
        memcpy(val, v, vn);
        key[kn] = val[vn] = '\0';
        if (sscanf(key, "acct:%d", &n) == 1) {
            accounts++;
            total += atoll(val);
        } else if (sscanf(key, "xfer:%d", &w) == 1 && w >= 0 && w < TELLERS) {
            transfers[w] = strtoull(val, NULL, 10);
        } else if (sscanf(key, "put:%d:%d", &n, &w) == 2 && n >= 0 && n < KEYS && w >= 0 &&
                   w < WRITERS) {
            uint64_t seq = found[w][n] = strtoull(val, NULL, 10);
            if (vn != make_value(want, w, n, seq) || memcmp(want, v, vn) != 0) {
                snprintf(problem, sizeof(problem), "%s holds a value nobody stored", key);
                return complain(problem);
            }
        } else {
            return complain("a key nobody stored");
        }
    }
    wdb_iter_close(it);
    if (rc != WDB_NOTFOUND) return complain(wdb_strerror(rc));
    if (accounts != ACCOUNTS || total != (long long)ACCOUNTS * START_BALANCE) {
        snprintf(problem, sizeof(problem), "%d accounts hold %lld instead of %lld", accounts, total,
                 (long long)ACCOUNTS * START_BALANCE);
        return complain(problem);
    }
    for (int t = 0; t < TELLERS; t++) {
        if (transfers[t] != s->done[t] && transfers[t] != s->done[t] + 1) {
            snprintf(problem, sizeof(problem), "teller %d: transfer %llu was reported, %llu is there",
                     t, (unsigned long long)s->done[t], (unsigned long long)transfers[t]);
            return complain(problem);
        }
        s->done[t] = transfers[t];
    }
    for (int w = 0; w < WRITERS; w++) {
        if (memcmp(found[w], s->holds[w], sizeof(found[w])) == 0) continue;
        /* Then the transaction after the last one reported must be there. */
        apply_job(s->holds[w], w, ++s->done[TELLERS + w]);
        for (int i = 0; i < KEYS; i++) {
            if (found[w][i] == s->holds[w][i]) continue;
            snprintf(problem, sizeof(problem),
                     "key %d of writer %d is from transaction %llu, expected %llu (last: %llu)", i, w,
                     (unsigned long long)found[w][i], (unsigned long long)s->holds[w][i],
                     (unsigned long long)s->done[TELLERS + w]);
            return complain(problem);
        }
    }
    rc = wdb_close(db);
    return rc == WDB_OK ? 0 : complain(wdb_strerror(rc));
}

/* ---------- one run ---------- */

static void wait_ms(double ms) {
    struct timespec t = { (time_t)(ms / 1000), (long)((ms - 1000 * (int)(ms / 1000)) * 1e6) };
    nanosleep(&t, NULL);
}

/* Take note of reports until the process is killed after ms, then of the rest.
 * Returns -1 if it ended by itself. */
static int watch(state *s, pid_t pid, int fd, double ms) {
    double end = now_ms() + ms;
    int killed = 0;
    for (;;) {
        double left = end - now_ms();
        if (!killed && left <= 0) {
            kill(pid, SIGKILL);
            killed = 1;
        }
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (!killed && poll(&p, 1, (int)left + 1) <= 0) continue;
        report done;
        ssize_t n = read(fd, &done, sizeof(done)); /* reports are never split */
        if (n != sizeof(done)) break;
        s->done[done.thread] = done.seq;
        s->commits++;
        if (done.thread >= TELLERS)
            apply_job(s->holds[done.thread - TELLERS], done.thread - TELLERS, done.seq);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return killed && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL ? 0 : -1;
}

/* Keep the files as the kill left them, to look into if the check fails. */
static int save_copy(const state *s) {
    char cmd[12200];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s.crashed' && cp -r '%s' '%s.crashed'", s->dir, s->dir,
             s->dir);
    return system(cmd);
}

static int run(state *s, uint64_t *r, int number) {
    int p[2];
    if (pipe(p) != 0) return complain(strerror(errno));
    wdb_options opt = random_options(r);
    double ms = 50 + rnd(r, 451);
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) return complain(strerror(errno));
    if (pid == 0) {
        close(p[0]);
        wdb *db;
        int rc = wdb_open(s->dir, &opt, &db);
        if (rc != WDB_OK) die("open", rc);
        pthread_t th;
        worker w[THREADS];
        for (int i = 0; i < THREADS; i++) {
            w[i] = (worker){ db, i, p[1], s->done[i] };
            if (pthread_create(&th, NULL, work, &w[i]) != 0) _exit(1);
        }
        for (;;) pause();
    }
    close(p[1]);
    int rc = watch(s, pid, p[0], ms);
    close(p[0]);
    if (rc != 0) return complain("the worker process ended by itself");
    if (save_copy(s) != 0) return complain("cannot copy the database");

    for (int again = number % 3 == 0; again; again = rnd(r, 2) == 0) {
        fflush(NULL);
        pid = fork();
        if (pid < 0) return complain(strerror(errno));
        if (pid == 0) {
            wdb *db;
            rc = wdb_open(s->dir, &opt, &db);
            if (rc != WDB_OK) die("open", rc);
            for (;;) pause(); /* recovered before the kill came */
        }
        wait_ms(rnd(r, 300) / 10.0);
        kill(pid, SIGKILL);
        int status;
        waitpid(pid, &status, 0);
        if (!WIFSIGNALED(status)) return complain("recovery failed");
        s->second_kills++;
    }
    return check(s, r);
}

static int set_up(const state *s) {
    wdb *db;
    wdb_txn *t;
    int rc = wdb_open(s->dir, NULL, &db);
    if (rc == WDB_OK) rc = wdb_begin(db, &t);
    for (int i = 0; i < ACCOUNTS && rc == WDB_OK; i++) {
        char k[32];
        rc = put_number(db, t, k, (size_t)snprintf(k, sizeof(k), "acct:%04d", i), START_BALANCE);
    }
    for (int i = 0; i < TELLERS && rc == WDB_OK; i++) {
        char k[32];
        rc = put_number(db, t, k, (size_t)snprintf(k, sizeof(k), "xfer:%d", i), 0);
    }
    if (rc == WDB_OK) rc = wdb_commit(t);
    if (rc == WDB_OK) rc = wdb_close(db);
    return rc == WDB_OK ? 0 : complain(wdb_strerror(rc));
}

int main(int argc, char **argv) {
    int runs = 1000;
    static state s;
    seed = (uint64_t)time(NULL);
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 < argc && !strcmp(argv[i], "--runs")) runs = atoi(argv[i + 1]);
        else if (i + 1 < argc && !strcmp(argv[i], "--seed")) seed = strtoull(argv[i + 1], NULL, 10);
        else if (i + 1 < argc && !strcmp(argv[i], "--dir") && strlen(argv[i + 1]) < sizeof(s.dir))
            strcpy(s.dir, argv[i + 1]);
        else runs = 0;
    }
    if (runs < 1) {
        fprintf(stderr, "usage: %s [--runs N] [--seed N] [--dir new-directory]\n", argv[0]);
        return 2;
    }
    char tmp[] = "/tmp/walrus-crash-XXXXXX";
    int own_dir = s.dir[0] != 0;
    if (!own_dir) {
        if (!mkdtemp(tmp)) {
            perror("mkdtemp");
            return 1;
        }
        snprintf(s.dir, sizeof(s.dir), "%s/db", tmp);
    } else if (access(s.dir, F_OK) == 0) {
        fprintf(stderr, "%s already exists\n", s.dir);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    printf("walrus-crash: %d runs, seed %llu, database %s\n", runs, (unsigned long long)seed, s.dir);
    int tty = isatty(STDOUT_FILENO), failed = set_up(&s) != 0;
    double start = now_ms();
    uint64_t r = mix(seed);
    for (int i = 1; i <= runs && !failed; i++) {
        failed = run(&s, &r, i) != 0;
        if (failed || tty || i % 25 == 0 || i == runs) {
            printf("%srun %d/%d | %s transactions reported | %s rolled back | %d failures%s",
                   tty ? "\r" : "", i, runs, COMMAS(s.commits), COMMAS(s.rolled_back), failed,
                   tty && i < runs && !failed ? "" : "\n");
            fflush(stdout);
        }
    }
    if (failed) {
        printf("the database is in %s, and as the kill left it in %s.crashed\n", s.dir, s.dir);
        return 1;
    }
    printf("ok: %d kills, and %s more during recovery, in %.0f s. Nothing lost, nothing half done.\n"
           "%s runs had transactions to roll back. The longest recovery took %.0f ms.\n",
           runs, COMMAS(s.second_kills), (now_ms() - start) / 1000, COMMAS(s.runs_with_rollback),
           s.longest_recovery_ms);
    char cmd[8100];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s.crashed'", s.dir, s.dir);
    int rc = system(cmd);
    if (!own_dir) rmdir(tmp);
    return rc == 0 ? 0 : 1;
}
