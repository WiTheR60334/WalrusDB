# Benchmark results: laptop-2026-12-24

Written by `bench/plot.py` from `results.csv`. Every value is the median of three runs unless `machine.txt` says otherwise.

```
date:        2026-12-24T10:35:19+05:30
kernel:      Linux 7.3.9-1-cachyos x86_64
cpu:         13th Gen Intel(R) Core(TM) i7-13700HX
cores:       24
memory:      15.3 GiB
filesystem:  btrfs on /dev/nvme0n1p7
engines:     sqlite 3.55.0, leveldb 1.23, walrusdb e0595ed
compiler:    cc (GCC) 16.2.1 20261122
settings:    keys=1000000 ops=50000 runs=3 threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise; a run stops after 5 s
```

## Throughput by workload

![Throughput by workload](throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | **26.7K**, 635 µs | 11.4K, 8.4 ms | 19.3K, 4.5 ms |
| Balanced | 494, 5.7 ms | 1.2K, 10.4 ms | **1.9K**, 6.3 ms |
| Scans | 4.5K, 4.4 ms | 10.2K, 9.1 ms | **17.6K**, 4.5 ms |
| Transfers | 237, 7.0 ms | 788, 14.1 ms | **922**, 9.3 ms |
| Bulk load, sorted | 646K, 25.1 ms | **1M**, 17.0 ms | 231K, 76.6 ms |
| Bulk load, random | 49.6K, 317 ms | **564K**, 203 ms | 58.4K, 342 ms |

## Threads

![Threads](threads.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

**Read-heavy**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **5.3K**, 3.9 ms | **5.3K**, 4.0 ms | **5.5K**, 3.7 ms | 5.4K, 3.8 ms | 1.0 |
| 2 | 6.2K, 3.7 ms | 6.2K, 8.3 ms | **9.6K**, 4.6 ms | 5.6K, 7.6 ms | 2.0 |
| 4 | 5.3K, 3.7 ms | 12.3K, 7.7 ms | **20.4K**, 3.9 ms | 6.8K, 14.8 ms | 3.9 |
| 8 | 5.5K, 4.2 ms | 22.4K, 7.9 ms | **38K**, 4.1 ms | 7K, 27.0 ms | 7.3 |
| 16 | 5.3K, 3.7 ms | 42.5K, 7.8 ms | **66.1K**, 4.6 ms | 7.2K, 57.2 ms | 14.1 |
| 32 | 5K, 3.9 ms | **394K**, 1.3 ms | 353K, 1.6 ms | 7.4K, 116 ms | 19.8 |

**Balanced**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 507, 5.7 ms | **547**, 5.1 ms | **530**, 5.3 ms | 539, 5.3 ms | 1.0 |
| 2 | 482, 5.7 ms | 685, 9.9 ms | **1.1K**, 5.3 ms | 568, 44.2 ms | 2.0 |
| 4 | 521, 5.7 ms | 1.3K, 10.4 ms | **2K**, 5.7 ms | 671, 93.5 ms | 4.0 |
| 8 | 500, 6.2 ms | 2.4K, 12.5 ms | **3.8K**, 6.0 ms | 640, 289 ms | 7.9 |
| 16 | 494, 7.4 ms | 4.8K, 10.1 ms | **6.8K**, 8.9 ms | 646, 428 ms | 15.1 |
| 32 | 403, 3135 ms | **11.8K**, 8.9 ms | **12.3K**, 9.2 ms | 672, 669 ms | 28.0 |

**Transfers**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **250**, 7.1 ms | **256**, 6.3 ms | **255**, 6.6 ms | 268, 5.9 ms | 1.0 |
| 2 | 262, 6.8 ms | 323, 10.8 ms | **513**, 6.5 ms | 279, 72.0 ms | 2.0 |
| 4 | 256, 6.5 ms | 609, 11.4 ms | **1K**, 8.0 ms | 306, 191 ms | 3.9 |
| 8 | 242, 6.5 ms | 1.2K, 14.2 ms | **1.9K**, 10.7 ms | 330, 250 ms | 7.5 |
| 16 | 216, 5037 ms | 2.2K, 17.3 ms | **3K**, 13.9 ms | 361, 363 ms | 13.3 |
| 32 | 212, 5857 ms | **4K**, 20.9 ms | **3.9K**, 29.3 ms | 466, 333 ms | 16.9 |

**Balanced, with 1 ms added to every sync**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **398**, 6.6 ms | **407**, 6.5 ms | **395**, 6.8 ms | 399, 6.6 ms | 1.0 |
| 2 | 297, 26.8 ms | 513, 12.2 ms | **788**, 6.3 ms | 409, 67.3 ms | 2.0 |
| 4 | 400, 6.9 ms | 1.3K, 10.4 ms | **1.5K**, 6.9 ms | 423, 125 ms | 3.8 |
| 8 | 366, 7.8 ms | 1.8K, 12.0 ms | **2.7K**, 11.0 ms | 448, 378 ms | 7.4 |
| 16 | 339, 8.8 ms | 3.3K, 11.9 ms | **6.7K**, 7.9 ms | 440, 736 ms | 14.1 |
| 32 | 382, 1835 ms | **14.7K**, 4.4 ms | 8.4K, 12.7 ms | 465, 1156 ms | 25.1 |

## Group commit

![Group commit](group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 539, 5.3 ms | 530, 5.3 ms | 399, 6.6 ms | 395, 6.8 ms | 1.0 |
| 2 | 568, 44.2 ms | 1.1K, 5.3 ms | 409, 67.3 ms | 788, 6.3 ms | 2.0 |
| 4 | 671, 93.5 ms | 2K, 5.7 ms | 423, 125 ms | 1.5K, 6.9 ms | 3.8 |
| 8 | 640, 289 ms | 3.8K, 6.0 ms | 448, 378 ms | 2.7K, 11.0 ms | 7.4 |
| 16 | 646, 428 ms | 6.8K, 8.9 ms | 440, 736 ms | 6.7K, 7.9 ms | 14.1 |
| 32 | 672, 669 ms | 12.3K, 9.2 ms | 465, 1156 ms | 8.4K, 12.7 ms | 25.1 |

## Cache size and data size

![Cache size and data size](size.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

| MB of cache | SQLite | LevelDB | walrusdb | walrusdb with LRU |
|---|---|---|---|---|
| 1 | 5.2K, 4.0 ms | 11.6K, 7.8 ms | **19.7K**, 4.4 ms | **19.5K**, 4.1 ms |
| 16 | 7.4K, 3.4 ms | 11.7K, 7.5 ms | **19.2K**, 4.2 ms | **19.7K**, 4.1 ms |
| 160 | 5K, 4.0 ms | 15.5K, 7.0 ms | **20K**, 4.1 ms | **20.4K**, 4.0 ms |

| Keys | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| 100K | 5.8K, 3.8 ms | 16.4K, 6.7 ms | **20.2K**, 4.1 ms |
| 1M | 5.1K, 4.0 ms | 11.4K, 7.9 ms | **19.9K**, 4.1 ms |
| 10M | 5K, 4.2 ms | 11.8K, 7.8 ms | **19.8K**, 4.0 ms |

## Recovery

![Recovery](recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 202 ms (14 MB) | 216 ms (14 MB) | 1.4 ms | 12 ms |
| 250K | 222 ms (12 MB) | 373 ms (60 MB) | 1.3 ms | 30 ms |
| 1M | 85 ms (1 MB) | 1.1 s (241 MB) | 1.3 ms | 21 ms |
