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
disk when the call returns. The data is 1 million keys with 100-byte values (1,000
accounts for transfers), and the cache is 16 MB. The main results are from a laptop. A
cloud machine with a much faster disk comes second, because the ranking is different there.

One command measures all of it again: `bench/run_bench.sh`. The tables and charts below
come straight from its output.

<!-- results: written by bench/plot.py --readme, do not edit by hand -->

Measured on: 13th Gen Intel(R) Core(TM) i7-13700HX, 24 CPU threads, 15.3 GiB of memory, btrfs. [All results](bench/results/laptop-2026-12-24-2/results.md) also cover 1 to 32 threads, cache sizes, and 100 thousand to 10 million keys.

### Throughput by workload

![Throughput by workload](bench/results/laptop-2026-12-24-2/throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | 5.2K, 4.1 ms | 11.5K, 8.2 ms | **19K**, 4.5 ms |
| Balanced | 506, 5.6 ms | 1.2K, 10.6 ms | **1.9K**, 6.6 ms |
| Scans | 4.7K, 4.2 ms | 11K, 8.5 ms | **19.2K**, 4.3 ms |
| Transfers | 258, 6.5 ms | 633, 11.2 ms | **1K**, 7.6 ms |
| Bulk load, sorted | 663K, 22.8 ms | **1.1M**, 16.4 ms | 243K, 74.5 ms |
| Bulk load, random | 44.6K, 341 ms | **666K**, 147 ms | 53.5K, 380 ms |

### Group commit

![Group commit](bench/results/laptop-2026-12-24-2/group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 544, 5.0 ms | 540, 5.0 ms | 384, 6.6 ms | 430, 6.4 ms | 1.0 |
| 2 | 526, 54.4 ms | 1K, 6.1 ms | 402, 27.7 ms | 770, 7.0 ms | 2.0 |
| 4 | 555, 127 ms | 2K, 5.4 ms | 438, 195 ms | 1.6K, 6.5 ms | 4.0 |
| 8 | 538, 382 ms | 3.6K, 8.6 ms | 450, 356 ms | 2.9K, 7.0 ms | 7.9 |
| 16 | 705, 347 ms | 6.6K, 9.6 ms | 436, 722 ms | 5.5K, 10.9 ms | 15.1 |
| 32 | 982, 278 ms | 12.9K, 9.2 ms | 465, 1262 ms | 10.1K, 11.9 ms | 28.6 |

### Recovery

![Recovery](bench/results/laptop-2026-12-24-2/recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 202 ms (14 MB) | 194 ms (14 MB) | 1.0 ms | 17 ms |
| 250K | 197 ms (12 MB) | 403 ms (60 MB) | 1.1 ms | 25 ms |
| 1M | 81 ms (1 MB) | 1.1 s (241 MB) | 1.2 ms | 20 ms |

<!-- end of results -->

### On a cloud machine with a fast disk

A sync takes 0.1 to 0.2 ms here, against about 4 ms on the laptop.

<!-- second machine: written by bench/plot.py --second, do not edit by hand -->

Measured on: Intel(R) Xeon(R) Processor @ 2.60GHz, 4 CPU threads, 15.7 GiB of memory, ext4. [All results](bench/results/cloud-vm-2026-12-24/results.md) also cover 1 to 32 threads, cache sizes, and 100 thousand to 10 million keys.

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

| Workload | Threads | SQLite | LevelDB | walrusdb |
|---|---|---|---|---|
| Read-heavy | 4 | 65.8K, 210 µs | **158K**, 431 µs | 139K, 455 µs |
| Balanced | 4 | 15.4K, 257 µs | 20.6K, 838 µs | **22.7K**, 657 µs |
| Scans | 4 | 49.8K, 1.3 ms | **115K**, 338 µs | 84.3K, 492 µs |
| Transfers | 4 | 10.3K, 249 µs | 11.5K, 833 µs | **12.6K**, 744 µs |
| Bulk load, sorted | 1 | 508K, 33.6 ms | **1.2M**, 9.9 ms | 256K, 54.7 ms |
| Bulk load, random | 1 | 50.5K, 304 ms | **590K**, 26.2 ms | 67.5K, 293 ms |
| Read-heavy | 32 | 92.9K, 3.4 ms | **437K**, 1.5 ms | 257K, 2.9 ms |
| Balanced | 32 | 16.7K, 330 µs | **66K**, 2.6 ms | 59.4K, 2.7 ms |
| Transfers | 32 | 10.3K, 255 µs | **35.5K**, 2.3 ms | 9.5K, 16.2 ms |

<!-- end of second machine -->

### What the numbers say

A sync takes about 4 ms on the laptop, so what counts is how many commits an engine gets
into each one.

**Where walrusdb does well.** On the laptop, with 2 to 32 threads, it is the fastest at
the read-heavy, balanced and transfer workloads. That is group commit: threads that commit
at the same time share one sync. With up to 16 threads, a sync covers almost as many
commits as there are threads. With one thread there is nothing to share, and all three
engines are about level. On the cloud machine it is the fastest at transfers with up to 8 threads.

**Where it loses, and why.**

- **Bulk loads.** LevelDB is 4 times faster with sorted keys and 12 times with random
  ones. It appends new data to files and sorts them later, while a B+tree changes pages in
  place, and walrusdb also logs the old bytes of each change so that it can undo it.
  SQLite beats it on sorted keys too.
- **Very fast disks.** On the cloud machine, LevelDB is ahead with scans and with many
  threads. There, sharing syncs gains less. What shows instead is that writers share one
  lock on the tree, and that a transaction keeps its pages locked until it commits.
- **Opening after a crash.** SQLite and LevelDB are ready sooner. Checkpoints keep
  walrusdb at about 0.2 seconds, however long it ran before. How much log is left to read
  depends on how soon after a checkpoint the crash comes.

**How far to trust them.** The disk is not equally fast all the time. On the laptop a sync
sometimes takes under 1 ms instead of 4 for a few seconds, whichever engine is running. So
the engines take turns, the median of three runs counts, and a result measured while the
disk was unusual is marked. Small gaps still mean little, above all on the cloud machine:
there the same read-heavy test with 4 threads gave walrusdb between 139K and 210K in four
parts of the suite, and either LevelDB or walrusdb came out ahead. All data fits in the memory of the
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

The full suite takes about 70 minutes and writes a new folder to `bench/results/`. Every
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
