# Benchmark results: laptop-2026-12-24-2

Written by `bench/plot.py` from `results.csv`. Every value is the median of three runs unless `machine.txt` says otherwise.

```
date:        2026-12-24T14:27:18+05:30
kernel:      Linux 7.3.9-1-cachyos x86_64
cpu:         13th Gen Intel(R) Core(TM) i7-13700HX
cores:       24
memory:      15.3 GiB
filesystem:  btrfs on /dev/nvme0n1p7
engines:     sqlite 3.55.0, leveldb 1.23, walrusdb 0b9c89c
compiler:    cc (GCC) 16.2.1 20261122
settings:    keys=1000000 seconds=5 runs=3 threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise
```

## Throughput by workload

![Throughput by workload](throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | 5.2K, 4.1 ms | 11.5K, 8.2 ms | **19K**, 4.5 ms |
| Balanced | 506, 5.6 ms | 1.2K, 10.6 ms | **1.9K**, 6.6 ms |
| Scans | 4.7K, 4.2 ms | 11K, 8.5 ms | **19.2K**, 4.3 ms |
| Transfers | 258, 6.5 ms | 633, 11.2 ms | **1K**, 7.6 ms |
| Bulk load, sorted | 663K, 22.8 ms | **1.1M**, 16.4 ms | 243K, 74.5 ms |
| Bulk load, random | 44.6K, 341 ms | **666K**, 147 ms | 53.5K, 380 ms |

## Threads

![Threads](threads.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

**Read-heavy**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **5.2K**, 4.0 ms | **5.3K**, 4.0 ms | **5.2K**, 4.0 ms | 5.4K, 4.0 ms | 1.0 |
| 2 | 5.3K, 3.9 ms | 6.2K, 7.9 ms | **10.4K**, 3.9 ms | 5.6K, 7.4 ms | 2.0 |
| 4 | 5.1K, 4.0 ms | 12.3K, 7.4 ms | **20.2K**, 4.1 ms | 6.3K, 13.6 ms | 4.0 |
| 8 | 5K, 3.9 ms | 21.2K, 9.2 ms | **38.5K**, 4.3 ms | 6.5K, 28.3 ms | 7.9 |
| 16 | 5.1K, 3.7 ms | 43.8K, 8.8 ms | **72K**, 4.4 ms | 7.6K, 58.0 ms | 15.5 |
| 32 | 4.7K, 4.3 ms | 81.5K, 8.7 ms | **133K**, 4.6 ms | 7.6K, 152 ms | 30.5 |

**Balanced**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **545**, 4.9 ms | **568**, 5.3 ms | **540**, 5.0 ms | 544, 5.0 ms | 1.0 |
| 2 | 518, 5.2 ms | 703, 10.0 ms | **1K**, 6.1 ms | 526, 54.4 ms | 2.0 |
| 4 | 494, 5.4 ms | 1.3K, 10.6 ms | **2K**, 5.4 ms | 555, 127 ms | 4.0 |
| 8 | 473, 6.4 ms | 2.5K, 9.8 ms | **3.6K**, 8.6 ms | 538, 382 ms | 7.7 |
| 16 | 447, 6.4 ms | 5.5K, 8.9 ms | **6.6K**, 9.6 ms | 705, 347 ms | 14.3 |
| 32 | 392, 3574 ms | 8.8K, 12.7 ms | **12.9K**, 9.2 ms | 982, 278 ms | 28.7 |

**Transfers**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 251, 5.7 ms | 252, 5.6 ms | **275**, 5.6 ms | 268, 5.5 ms | 1.0 |
| 2 | 265, 5.5 ms | 336, 10.7 ms | **538**, 5.8 ms | 274, 89.5 ms | 2.0 |
| 4 | 245, 6.5 ms | 585, 12.2 ms | **965**, 8.0 ms | 274, 281 ms | 3.9 |
| 8 | 231, 7.9 ms | 1.1K, 16.0 ms | **1.8K**, 10.4 ms | 297, 352 ms | 7.6 |
| 16 | 205, 3338 ms | 2.1K, 17.7 ms | **2.9K**, 14.4 ms | 347, 385 ms | 12.9 |
| 32 | 163, 6376 ms | 3.6K, 24.0 ms | **3.9K**, 27.2 ms | 420, 430 ms | 17.3 |

**Balanced, with 1 ms added to every sync**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 388, 6.7 ms | 375, 6.8 ms | **430**, 6.4 ms | 384, 6.6 ms | 1.0 |
| 2 | 387, 6.7 ms | 521, 12.4 ms | **770**, 7.0 ms | 402, 27.7 ms | 2.0 |
| 4 | 404, 6.5 ms | 997, 12.2 ms | **1.6K**, 6.5 ms | 438, 195 ms | 4.0 |
| 8 | 376, 6.4 ms | 1.9K, 11.3 ms | **2.9K**, 7.0 ms | 450, 356 ms | 7.9 |
| 16 | 471, 4.9 ms | 3.7K, 13.1 ms | **5.5K**, 10.9 ms | 436, 722 ms | 15.1 |
| 32 | 293, 5239 ms | 6.9K, 11.2 ms | **10.1K**, 11.9 ms | 465, 1262 ms | 28.6 |

## Group commit

![Group commit](group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 544, 5.0 ms | 540, 5.0 ms | 384, 6.6 ms | 430, 6.4 ms | 1.0 |
| 2 | 526, 54.4 ms | 1K, 6.1 ms | 402, 27.7 ms | 770, 7.0 ms | 2.0 |
| 4 | 555, 127 ms | 2K, 5.4 ms | 438, 195 ms | 1.6K, 6.5 ms | 4.0 |
| 8 | 538, 382 ms | 3.6K, 8.6 ms | 450, 356 ms | 2.9K, 7.0 ms | 7.9 |
| 16 | 705, 347 ms | 6.6K, 9.6 ms | 436, 722 ms | 5.5K, 10.9 ms | 15.1 |
| 32 | 982, 278 ms | 12.9K, 9.2 ms | 465, 1262 ms | 10.1K, 11.9 ms | 28.6 |

## Cache size and data size

![Cache size and data size](size.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

| MB of cache | SQLite | LevelDB | walrusdb | walrusdb with LRU |
|---|---|---|---|---|
| 1 | 5.3K, 3.8 ms | 12.1K, 7.5 ms | **20.9K**, 3.9 ms | **20.7K**, 3.9 ms |
| 16 | 5.4K, 3.9 ms | 12K, 7.6 ms | **20.4K**, 4.1 ms | **20.2K**, 4.0 ms |
| 160 | 5.2K, 4.0 ms | 11.8K, 7.8 ms | **20.3K**, 4.1 ms | **20K**, 4.1 ms |

| Keys | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| 100K | 5.3K, 4.0 ms | 12.2K, 7.7 ms | **20.4K**, 4.1 ms |
| 1M | 5.1K, 4.3 ms | 11.1K, 9.0 ms | **18.8K**, 4.5 ms |
| 10M | 4.8K, 4.5 ms | 10.9K, 8.9 ms | **18.8K**, 4.5 ms |

## Recovery

![Recovery](recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 202 ms (14 MB) | 194 ms (14 MB) | 1.0 ms | 17 ms |
| 250K | 197 ms (12 MB) | 403 ms (60 MB) | 1.1 ms | 25 ms |
| 1M | 81 ms (1 MB) | 1.1 s (241 MB) | 1.2 ms | 20 ms |
