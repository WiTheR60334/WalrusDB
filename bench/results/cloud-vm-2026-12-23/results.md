# Benchmark results: cloud-vm-2026-12-23

Written by `bench/plot.py` from `results.csv`. Every value is the median of three runs unless `machine.txt` says otherwise.

```
date:        2026-12-23T08:54:33+00:00
kernel:      Linux 6.18.44-fc-v5705 x86_64
cpu:         Intel(R) Xeon(R) Processor @ 2.10GHz
cores:       4
memory:      15.7 GiB
filesystem:  ext4 on /dev/vda
engines:     sqlite 3.45.1, leveldb 1.23, walrusdb 447855b
compiler:    cc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
settings:    keys=1000000 ops=50000 runs=3 threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise
```

## Throughput by workload

![Throughput by workload](throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | 80.9K, 198 µs | **193K**, 381 µs | 162K, 418 µs |
| Balanced | 20.6K, 220 µs | **29.2K**, 834 µs | **29.7K**, 566 µs |
| Scans | 49.6K, 313 µs | **147K**, 345 µs | 104K, 445 µs |
| Transfers | 13.2K, 221 µs | 14.2K, 817 µs | **15.9K**, 687 µs |
| Bulk load, sorted | 822K, 16.8 ms | **1.7M**, 6.8 ms | 384K, 40.9 ms |
| Bulk load, random | 62.2K, 243 ms | **816K**, 59.8 ms | 90K, 199 ms |

## Threads

![Threads](threads.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

**Read-heavy**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 70.3K, 202 µs | 82.7K, 224 µs | **148K**, 102 µs | 125K, 143 µs | 1.0 |
| 2 | 94.3K, 148 µs | **162K**, 225 µs | 141K, 237 µs | 175K, 180 µs | 1.7 |
| 4 | 86.6K, 178 µs | **239K**, 262 µs | 180K, 362 µs | 176K, 379 µs | 2.2 |
| 8 | 77.3K, 212 µs | **323K**, 421 µs | 205K, 743 µs | 201K, 788 µs | 2.6 |
| 16 | 83.7K, 659 µs | **384K**, 740 µs | 222K, 1.5 ms | 221K, 1.6 ms | 3.4 |
| 32 | 73.3K, 1.3 ms | **435K**, 1.4 ms | 213K, 3.4 ms | 208K, 3.6 ms | 4.3 |

**Balanced**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 20.5K, 206 µs | 14.9K, 348 µs | **27.4K**, 167 µs | 27.3K, 175 µs | 1.0 |
| 2 | 20.4K, 186 µs | 19.5K, 537 µs | **27.5K**, 308 µs | 28.5K, 311 µs | 2.0 |
| 4 | 21.2K, 198 µs | 26.7K, 898 µs | **32.2K**, 441 µs | 29.5K, 1.0 ms | 3.8 |
| 8 | 19.3K, 250 µs | **40.1K**, 1.2 ms | **41.2K**, 820 µs | 26.7K, 3.1 ms | 5.5 |
| 16 | 19.9K, 248 µs | **52.7K**, 2.0 ms | **53.8K**, 1.5 ms | 29.1K, 4.9 ms | 8.3 |
| 32 | 18.4K, 268 µs | **64.1K**, 2.9 ms | 58.1K, 3.1 ms | 24.8K, 15.8 ms | 10.8 |

**Transfers**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 13.9K, 232 µs | 9.8K, 290 µs | **16.3K**, 183 µs | 16.2K, 182 µs | 1.0 |
| 2 | 12.7K, 215 µs | 9.5K, 599 µs | **16.5K**, 322 µs | 14.4K, 874 µs | 2.0 |
| 4 | 14.2K, 195 µs | 14.2K, 773 µs | **17.5K**, 583 µs | 15.4K, 2.0 ms | 3.9 |
| 8 | 12.8K, 239 µs | **21.7K**, 945 µs | **20.9K**, 923 µs | 15.2K, 3.8 ms | 5.7 |
| 16 | 12.5K, 229 µs | **32.1K**, 1.2 ms | 22.8K, 2.2 ms | 15.3K, 5.2 ms | 6.6 |
| 32 | 9.9K, 313 µs | **36K**, 2.7 ms | 11.9K, 12.3 ms | 11.6K, 12.9 ms | 3.4 |

**Balanced, with 1 ms added to every sync**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 1.3K, 2.0 ms | **1.3K**, 2.0 ms | **1.4K**, 1.8 ms | 1.4K, 1.9 ms | 1.0 |
| 2 | 1.3K, 2.0 ms | 1.8K, 3.4 ms | **2.6K**, 1.9 ms | 1.4K, 18.7 ms | 2.0 |
| 4 | 1.2K, 8.4 ms | 3.1K, 3.6 ms | **4.8K**, 2.1 ms | 1.4K, 25.8 ms | 3.8 |
| 8 | 1.2K, 1.9 ms | 5.8K, 4.2 ms | **8.5K**, 2.3 ms | 1.4K, 113 ms | 7.4 |
| 16 | 1.1K, 4.4 ms | 10.3K, 3.7 ms | **12.6K**, 4.4 ms | 1.4K, 247 ms | 13.1 |
| 32 | 914, 3.0 ms | 17.5K, 4.1 ms | **19.2K**, 6.1 ms | 1.4K, 598 ms | 21.9 |

## Group commit

![Group commit](group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 27.3K, 175 µs | 27.4K, 167 µs | 1.4K, 1.9 ms | 1.4K, 1.8 ms | 1.0 |
| 2 | 28.5K, 311 µs | 27.5K, 308 µs | 1.4K, 18.7 ms | 2.6K, 1.9 ms | 2.0 |
| 4 | 29.5K, 1.0 ms | 32.2K, 441 µs | 1.4K, 25.8 ms | 4.8K, 2.1 ms | 3.8 |
| 8 | 26.7K, 3.1 ms | 41.2K, 820 µs | 1.4K, 113 ms | 8.5K, 2.3 ms | 7.4 |
| 16 | 29.1K, 4.9 ms | 53.8K, 1.5 ms | 1.4K, 247 ms | 12.6K, 4.4 ms | 13.1 |
| 32 | 24.8K, 15.8 ms | 58.1K, 3.1 ms | 1.4K, 598 ms | 19.2K, 6.1 ms | 21.9 |

## Cache size and data size

![Cache size and data size](size.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

| MB of cache | SQLite | LevelDB | walrusdb | walrusdb with LRU |
|---|---|---|---|---|
| 1 | 78.6K, 211 µs | **155K**, 510 µs | 114K, 622 µs | 93K, 700 µs |
| 16 | 67.6K, 245 µs | **185K**, 407 µs | 154K, 448 µs | 120K, 494 µs |
| 160 | 77.4K, 189 µs | **224K**, 290 µs | **232K**, 328 µs | 184K, 367 µs |

| Keys | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| 100K | 103K, 142 µs | 228K, 304 µs | **273K**, 293 µs |
| 1M | 80.1K, 183 µs | **215K**, 328 µs | 143K, 490 µs |
| 10M | 41.7K, 1.3 ms | **164K**, 418 µs | 143K, 418 µs |

## Recovery

![Recovery](recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 192 ms (14 MB) | 184 ms (14 MB) | 1.7 ms | 36 ms |
| 250K | 182 ms (12 MB) | 507 ms (60 MB) | 1.8 ms | 33 ms |
| 1M | 62 ms (1 MB) | 1.7 s (241 MB) | 1.8 ms | 16 ms |
