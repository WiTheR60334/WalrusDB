# walrusdb

A crash-safe, transactional key-value storage engine written from scratch in C:
a B+tree on 4 KB slotted pages, an LRU buffer pool, key-level locking and a
write-ahead log with ARIES-style recovery. The name is a pun on WAL, the
write-ahead log at its heart.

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
| 6 | ARIES recovery and checkpoints | next |
| 7 | Group commit and tuning | |
| 8 | Benchmarks and write-up | |

The full plan, with formats and gates for every stage, is in
[docs/DESIGN.md](docs/DESIGN.md).

**No crash recovery yet.** A committed change is in the write-ahead log on disk
before the call returns, but the code that replays the log after a crash is
stage 6. Until then, a database whose process died without closing it is refused
with `WDB_NEEDS_RECOVERY`. Its files are left untouched.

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

`.help` lists the rest, including `.stats`, `.page <number>` and `.check`.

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

## Benchmark harness

`walrus-bench` runs identical workloads against each engine, with every engine
set to the same promise: a write is on disk when the call returns.

| Engine | Setup |
|---|---|
| SQLite | WAL journal, `synchronous=FULL`, one `WITHOUT ROWID` table `(key BLOB PRIMARY KEY, value BLOB)`, one connection per thread |
| LevelDB | `WriteOptions.sync = true`, multi-key writes as a `WriteBatch`; transfers take striped application locks because LevelDB batches are atomic but not isolated |
| walrusdb | `fdatasync` of the write-ahead log on every commit; transfers are transactions with key locks |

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
src/buffer/     bufpool.c (page cache), replacer_lru.c (eviction order)
src/btree/      node.c (one slotted page), btree.c (the tree), btree_check.c (invariants)
src/wal/        logrec.h (log record format), log.c (the write-ahead log)
src/txn/        txn.c (begin, commit, abort), lockmgr.c (key and page locks)
tools/          walrus-shell, walrus-import
bench/          walrus-bench and its adapters, run_bench.sh, results/
tests/          unit/ and tools/
docs/DESIGN.md  the plan, kept current
```
