# walrusdb

A crash-safe, transactional key-value storage engine written from scratch in C:
a B+tree on 4 KB slotted pages, a buffer pool, key-level locking, and a
write-ahead log with group commit and ARIES-style recovery. The name is a pun on
WAL, the write-ahead log at its heart.

The low-level I/O, sync-failure and failpoint code grew out of my
[online banking management system](https://github.com/WiTheR60334/online-banking-management-system).

## Status

| Stage | What | State |
|---|---|---|
| 0 | Groundwork: build, CI, sanitizers, I/O helpers, failpoints, benchmark harness | done |
| 1 | Disk manager: pages, file header, free list, CRC32 | done |
| 2 | Buffer pool: pins, LRU eviction, page latches | done |
| 3 | B+tree: slotted pages, splits, ordered scans, invariant checker | done |
| 4 | Public API, `walrus-shell`, `walrus-import` (first demo) | done |
| 5 | Write-ahead log, transactions, key locks | done |
| 6 | ARIES recovery, checkpoints, `kill -9` test | done |
| 7 | Group commit, CLOCK eviction, tuning | done |
| 8 | Benchmarks and write-up | next |

The full plan, with formats and gates for every stage, is in
[docs/DESIGN.md](docs/DESIGN.md).

**Crash-safe.** A committed change is in the write-ahead log on disk before the
call returns. If the process dies at any moment, the next open repeats what the
data file lacks and undoes what was not committed. `walrus-crash` has killed it
1,000 times in a row under load without losing a commit.

What that does not prove is a power failure, where the disk can lose more than the
process had in memory. The engine syncs everything a commit depends on, but a
4 KB page torn in half by the power going out is detected, not repaired.

## Build

Needs a C11 compiler, make, and the SQLite and LevelDB development packages
(only the benchmark links them).

```sh
# Arch / CachyOS
sudo pacman -S --needed base-devel sqlite leveldb
# Debian / Ubuntu
sudo apt-get install build-essential libsqlite3-dev libleveldb-dev

make            # library, tools, tests, walrus-bench
make test       # unit tests and tool tests
make test-crash # kill -9 it 100 times under load and check (CRASH_RUNS=1000 for all)
make asan       # the same tests under AddressSanitizer + UBSan
make tsan       # the same tests under ThreadSanitizer
make bench      # quick benchmark smoke run
```

## Try it

```
$ build/walrus-shell ./demo.db
walrus> put user:42 {"name":"Asha"}
OK
walrus> get user:42
{"name":"Asha"}
walrus> scan user: user;
user:42 {"name":"Asha"}
walrus> .tree
height 1 | root page 1 | 0 internal pages | 1 leaves | avg leaf fill 1% | 1 keys
```

A transaction is all or nothing, and the prompt shows that one is open:

```
walrus> begin
OK
walrus*> put user:42 {"name":"Ravi"}
OK
walrus*> abort
rolled back 1 change
walrus> get user:42
{"name":"Asha"}
```

To see recovery, change `user:42` in a transaction, type `.sync` so that the
uncommitted value even reaches the data file, and run `kill -9` on the shell from
another terminal. The next start puts it right:

```
$ build/walrus-shell ./demo.db
walrusdb shell. Type .help for commands.
recovered after a crash: 0.2 KB of log | 0 changes repeated | 1 unfinished transaction rolled back | 1.8 ms
walrus> get user:42
{"name":"Asha"}
```

`.help` lists the rest, including `.stats`, `.page <number>` and `.check`.
`walrus-check ./demo.db` verifies a database from the command line.

`walrus-import` loads a two-column CSV file, `key,value`, committing every
10,000 rows as one transaction:

```
build/walrus-import ./demo.db users.csv
build/walrus-import --resume-from 250001 ./demo.db users.csv   # carry on after line 250001
```

In C, include `walrus.h` and link `build/libwalrus.a` with `-pthread`:

```c
wdb *db;
if (wdb_open("./demo.db", NULL, &db) != WDB_OK) return 1;
wdb_put(db, NULL, "user:42", 7, "Asha", 4); /* on disk when it returns */

wdb_txn *t;
wdb_begin(db, &t);
int rc = wdb_put(db, t, "a", 1, "1", 1);
if (rc == WDB_OK) rc = wdb_put(db, t, "b", 1, "2", 1);
if (rc == WDB_OK) rc = wdb_commit(t); /* both or neither */
else wdb_abort(t);                    /* WDB_LOCK_TIMEOUT: abort and try again */
wdb_close(db);
```

## Group commit

A commit waits for the disk. Threads that commit at the same time share that wait:
one of them syncs the log for all. In the balanced workload (half reads, half
writes, each write on disk when it returns), on a 4-core cloud VM with a fast disk:

| Threads | Group commit off | On | Commits per sync |
|---|---|---|---|
| 1 | 33,914 ops/s, p99 0.2 ms | 30,061 ops/s, p99 0.2 ms | 1.0 |
| 4 | 32,041 ops/s, p99 1.4 ms | 41,923 ops/s, p99 0.4 ms | 3.8 |
| 16 | 32,114 ops/s, p99 5.9 ms | 64,168 ops/s, p99 1.0 ms | 10.1 |

With one thread both do the same; the difference there is noise. The slower the
disk, the more it helps. It is on by default. To see it on your own disk:

```sh
build/walrus-bench --engine walrusdb-nogroup --workload balanced --threads 16 --dir .
build/walrus-bench --engine walrusdb --workload balanced --threads 16 --dir .
```

## Crash test

`build/walrus-crash --runs 1000` repeats this on one database:

1. Start a process with four threads. Two transfer money between 1,000 accounts;
   two run transactions of 1 to 150 puts and deletes, some of which they abort.
   Every commit is reported over a pipe once it has returned.
2. After 50 to 500 ms, `kill -9`. In every third run, kill the recovery as well.
3. Open the database and check: the accounts still add up, every reported
   transaction is there, the one each thread was working on is there in full or
   not at all, nothing else is there, and every page of the tree is sound.

## Benchmark harness

`walrus-bench` runs identical workloads against each engine, with every engine
set to the same promise: a write is on disk when the call returns.

| Engine | Setup |
|---|---|
| SQLite | WAL journal, `synchronous=FULL`, one `WITHOUT ROWID` table `(key BLOB PRIMARY KEY, value BLOB)`, one connection per thread |
| LevelDB | `WriteOptions.sync = true`, multi-key writes as a `WriteBatch`; transfers take striped application locks because LevelDB batches are atomic but not isolated |
| walrusdb | `fdatasync` of the write-ahead log on every commit; transfers are transactions with key locks |
| walrusdb-nogroup, walrusdb-lru | the same without group commit, or with LRU instead of CLOCK; only run by name |

| Workload | Mix |
|---|---|
| `readheavy` | 95% get, 5% put on random keys (YCSB B style) |
| `balanced` | 50% get, 50% put (YCSB A style) |
| `scan` | 95% range scans of 10 to 100 keys, 5% put (YCSB E style) |
| `transfer` | two-key read-modify-write; checks the total balance never changes |
| `bulkload` | N sorted keys, then N random keys, in batches of 10,000 |

```sh
build/walrus-bench --help
LABEL=laptop bench/run_bench.sh                # full suite → bench/results/
KEYS=1000000 OPS=50000 THREADS="1 8 32" bench/run_bench.sh
```

Each workload reports ops/s, p50 and p99 latency, as the median of three runs.
Run it with `DIR` on the disk you want to measure; fsync cost dominates durable
writes.

## Layout

```
include/        walrus.h, the public API
src/walrus.c    puts the layers together behind walrus.h
src/common/     io.c (pread/pwrite/fsync helpers, stop on failed sync), failpoint.c
src/storage/    disk.c (4 KB pages, header, free list), crc32.c, page.h (on-disk format)
src/buffer/     bufpool.c (page cache), replacer_clock.c and replacer_lru.c (what to evict)
src/btree/      node.c (one slotted page), btree.c (the tree), btree_check.c (invariants)
src/wal/        logrec.h (log record format), log.c (the write-ahead log), recovery.c
src/txn/        txn.c (begin, commit, abort, checkpoints), lockmgr.c (key and page locks)
tools/          walrus-shell, walrus-import, walrus-check
bench/          walrus-bench and its adapters, run_bench.sh, results/
tests/          unit/, tools/ and crash/ (walrus-crash)
docs/DESIGN.md  the plan, kept current
```
