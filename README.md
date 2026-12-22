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
| 4 | Public API, `walrus-shell`, `walrus-import` (first demo) | next |
| 5 | WAL, transactions, key locks | |
| 6 | ARIES recovery and checkpoints | |
| 7 | Group commit and tuning | |
| 8 | Benchmarks and write-up | |

The full plan, with formats and gates for every stage, is in
[docs/DESIGN.md](docs/DESIGN.md).

## Build

Needs a C11 compiler, make, and the SQLite and LevelDB development packages
(only the benchmark links them).

```sh
# Arch / CachyOS
sudo pacman -S --needed base-devel sqlite leveldb
# Debian / Ubuntu
sudo apt-get install build-essential libsqlite3-dev libleveldb-dev

make            # library, unit tests, walrus-bench
make test       # unit tests
make asan       # unit tests under AddressSanitizer + UBSan
make tsan       # unit tests under ThreadSanitizer
make bench      # quick benchmark smoke run
```

## Benchmark harness

`walrus-bench` runs identical workloads against each engine, with every engine
set to the same promise: a write is on disk when the call returns.

| Engine | Setup |
|---|---|
| SQLite | WAL journal, `synchronous=FULL`, one `WITHOUT ROWID` table `(key BLOB PRIMARY KEY, value BLOB)`, one connection per thread |
| LevelDB | `WriteOptions.sync = true`, multi-key writes as a `WriteBatch`; transfers take striped application locks because LevelDB batches are atomic but not isolated |
| walrusdb | joins at stage 4 |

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
include/        public API (walrus.h, from stage 4)
src/common/     io.c (pread/pwrite/fsync helpers, stop on failed sync), failpoint.c
src/storage/    disk.c (4 KB pages, header, free list), crc32.c, page.h (on-disk format)
src/buffer/     bufpool.c (page cache), replacer_lru.c (eviction order)
src/btree/      node.c (one slotted page), btree.c (the tree), btree_check.c (invariants)
bench/          walrus-bench and its SQLite / LevelDB adapters, run_bench.sh, results/
tests/unit/     unit tests
docs/DESIGN.md  the plan, kept current
```
