# walrusdb

A crash-safe, transactional key-value storage engine written from scratch in C:
a B+tree on 4 KB slotted pages, a buffer pool, key-level locking, and a
write-ahead log with group commit and ARIES-style recovery. The name is a pun on
WAL, the write-ahead log at its heart.

The low-level I/O, sync-failure and failpoint code grew out of my
[online banking management system](https://github.com/WiTheR60334/online-banking-management-system).

![Recording: a transaction is cut off by kill -9 and rolled back, then 50 random kills under load](docs/demo/crash-demo.gif)

**Crash-safe.** A committed change is in the write-ahead log on disk before the
call returns. If the process dies at any moment, the next open repeats what the
data file lacks and undoes what was not committed. `walrus-crash` has killed it
1,000 times in a row under load without losing a commit.

What that does not prove is a power failure, where the disk can lose more than the
process had in memory. The engine syncs everything a commit depends on, but a
4 KB page torn in half by the power going out is detected, not repaired.

## Results

Against SQLite and LevelDB, with every engine making the same promise: a write is on
disk when the call returns. The data is 1 million keys with 100-byte values, and the
cache is 16 MB.

One command measures all of it again: `bench/run_bench.sh`. The tables and charts below
come straight from its output.

<!-- results: written by bench/plot.py --readme, do not edit by hand -->

Measured on: 13th Gen Intel(R) Core(TM) i7-13700HX, 24 cores, 15.3 GiB of memory, btrfs. [All results](bench/results/laptop-2026-12-24/results.md) also cover 1 to 32 threads, cache sizes, and 100 thousand to 10 million keys.

### Throughput by workload

![Throughput by workload](bench/results/laptop-2026-12-24/throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | **26.7K**, 635 µs | 11.4K, 8.4 ms | 19.3K, 4.5 ms |
| Balanced | 494, 5.7 ms | 1.2K, 10.4 ms | **1.9K**, 6.3 ms |
| Scans | 4.5K, 4.4 ms | 10.2K, 9.1 ms | **17.6K**, 4.5 ms |
| Transfers | 237, 7.0 ms | 788, 14.1 ms | **922**, 9.3 ms |
| Bulk load, sorted | 646K, 25.1 ms | **1M**, 17.0 ms | 231K, 76.6 ms |
| Bulk load, random | 49.6K, 317 ms | **564K**, 203 ms | 58.4K, 342 ms |

### Group commit

![Group commit](bench/results/laptop-2026-12-24/group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 539, 5.3 ms | 530, 5.3 ms | 399, 6.6 ms | 395, 6.8 ms | 1.0 |
| 2 | 568, 44.2 ms | 1.1K, 5.3 ms | 409, 67.3 ms | 788, 6.3 ms | 2.0 |
| 4 | 671, 93.5 ms | 2K, 5.7 ms | 423, 125 ms | 1.5K, 6.9 ms | 3.8 |
| 8 | 640, 289 ms | 3.8K, 6.0 ms | 448, 378 ms | 2.7K, 11.0 ms | 7.4 |
| 16 | 646, 428 ms | 6.8K, 8.9 ms | 440, 736 ms | 6.7K, 7.9 ms | 14.1 |
| 32 | 672, 669 ms | 12.3K, 9.2 ms | 465, 1156 ms | 8.4K, 12.7 ms | 25.1 |

### Recovery

![Recovery](bench/results/laptop-2026-12-24/recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 202 ms (14 MB) | 216 ms (14 MB) | 1.4 ms | 12 ms |
| 250K | 222 ms (12 MB) | 373 ms (60 MB) | 1.3 ms | 30 ms |
| 1M | 85 ms (1 MB) | 1.1 s (241 MB) | 1.3 ms | 21 ms |

<!-- end of results -->

### What the numbers say

A sync takes about 4 ms on this laptop, so what counts is how many commits an engine gets
into each one.

**Where walrusdb does well.** From 2 to 16 threads it is the fastest at the read-heavy,
balanced and transfer workloads. That is group commit: threads that commit at the same
time share one sync, and a sync covers almost as many commits as there are threads. With
one thread there is nothing to share, and all three engines are level.

**Where it loses, and why.**

- **Bulk loads.** LevelDB is many times faster. It appends new data to files and sorts
  them later, while a B+tree changes pages in place, and walrusdb also logs the old
  bytes of each change so that it can undo it. SQLite beats it on sorted keys too.
- **Very fast disks.** On a cloud VM whose disk syncs in about 50 µs, LevelDB is ahead in
  the read-heavy and scan workloads, and with many threads
  ([results](bench/results/cloud-vm-2026-12-23/results.md)). There, sharing syncs gains
  less. What shows instead is that writers share one lock on the tree, and that a
  transaction keeps its pages locked until it commits.
- **Opening after a crash.** SQLite and LevelDB are ready sooner. Checkpoints keep
  walrusdb at about 0.2 seconds, however long it ran before. How much log is left to read
  depends on how soon after a checkpoint the crash comes.

**How far to trust them.** The disk is not equally fast all the time. On this laptop a sync
sometimes takes under 1 ms instead of 4 for a few seconds, whichever engine is running. So
the engines take turns, the median of three runs counts, and a result measured while the
disk was unusual is marked. Small gaps still mean little. All data fits in the memory of the
machine, so none of this shows reads from a slow disk. SQLite gets a cache per connection,
so it has more in total.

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
| walrusdb-nogroup, walrusdb-lru, walrusdb-nockpt | the same without group commit, with LRU instead of CLOCK, or without checkpoints; only run by name |

| Workload | Mix |
|---|---|
| `readheavy` | 95% get, 5% put on random keys (YCSB B style) |
| `balanced` | 50% get, 50% put (YCSB A style) |
| `scan` | 95% range scans of 10 to 100 keys, 5% put (YCSB E style) |
| `transfer` | two-key read-modify-write; checks the total balance never changes |
| `bulkload` | N sorted keys, then N random keys, in batches of 10,000 |
| `recovery` | updates in batches of 100, then `kill -9`; measures the time to open the database and read a key |

```sh
build/walrus-bench --help
LABEL=laptop bench/run_bench.sh           # everything: numbers, tables and charts
QUICK=1 LABEL=laptop bench/run_bench.sh   # the same with little data, in about 2 minutes
```

The full suite takes 75 to 90 minutes and writes a new folder to `bench/results/`. Every
result is the median of three runs of 5 seconds, and the engines take turns. Set
`DIR` to a folder on the disk you want to measure, because the time a sync takes decides
how fast durable writes are.
`--sync-delay-us 1000` makes every sync of every engine take 1 ms longer, to see how
they would do on a slower disk.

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
bench/          walrus-bench and its adapters, run_bench.sh, plot.py, results/
tests/          unit/, tools/ and crash/ (walrus-crash)
docs/           DESIGN.md (the design and why), demo/ (the recording and its script)
```
