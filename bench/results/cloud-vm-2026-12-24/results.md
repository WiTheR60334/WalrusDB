# Benchmark results: cloud-vm-2026-12-24

Written by `bench/plot.py` from `results.csv`. Every value is the median of three runs unless `machine.txt` says otherwise.

```
date:        2026-12-24T08:58:25+00:00
kernel:      Linux 6.18.44-fc-v5705 x86_64
cpu:         Intel(R) Xeon(R) Processor @ 2.60GHz
cores:       4
memory:      15.7 GiB
filesystem:  ext4 on /dev/vda
engines:     sqlite 3.45.1, leveldb 1.23, walrusdb 0b9c89c
compiler:    cc (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
settings:    keys=1000000 seconds=5 runs=3 threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise
```

## Throughput by workload

![Throughput by workload](throughput.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it. Bulk loads: rows per second, and latency of a batch of 10,000. 4 threads, except for bulk loads, which have one.

| Workload | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| Read-heavy | 65.8K, 210 µs | **158K**, 431 µs | 139K, 455 µs |
| Balanced | 15.4K, 257 µs | 20.6K, 838 µs | **22.7K**, 657 µs |
| Scans | 49.8K, 1.3 ms | **115K**, 338 µs | 84.3K, 492 µs |
| Transfers | 10.3K, 249 µs | 11.5K, 833 µs | **12.6K**, 744 µs |
| Bulk load, sorted | 508K, 33.6 ms | **1.2M**, 9.9 ms | 256K, 54.7 ms |
| Bulk load, random | 50.5K, 304 ms | **590K**, 26.2 ms | 67.5K, 293 ms |

## Threads

![Threads](threads.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

**Read-heavy**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 68.8K, 156 µs | 82.1K, 174 µs | **119K**, 113 µs | 116K, 112 µs | 1.0 |
| 2 | 71.1K, 157 µs | 120K, 273 µs | **136K**, 246 µs | 173K, 136 µs | 1.7 |
| 4 | 94.7K, 131 µs | **221K**, 298 µs | **210K**, 305 µs | 228K, 255 µs | 2.3 |
| 8 | 82.3K, 260 µs | **251K**, 593 µs | 211K, 746 µs | 200K, 832 µs | 2.8 |
| 16 | 58.6K, 2.0 ms | **281K**, 1.2 ms | 188K, 1.8 ms | 175K, 2.3 ms | 3.9 |
| 32 | 92.9K, 3.4 ms | **437K**, 1.5 ms | 257K, 2.9 ms | 240K, 3.3 ms | 3.8 |

**Balanced**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 18.9K, 162 µs | 14.1K, 303 µs | **22.8K**, 160 µs | 24.7K, 147 µs | 1.0 |
| 2 | 18.9K, 170 µs | 19.1K, 436 µs | **26.6K**, 242 µs | 27.9K, 228 µs | 2.0 |
| 4 | 21.4K, 159 µs | 29.1K, 519 µs | **33K**, 399 µs | 28.4K, 820 µs | 3.9 |
| 8 | 17K, 259 µs | **32.6K**, 1.5 ms | **33.1K**, 941 µs | 23K, 3.3 ms | 5.4 |
| 16 | 14.6K, 413 µs | **46.8K**, 2.0 ms | 44.4K, 1.4 ms | 19.1K, 10.5 ms | 8.4 |
| 32 | 16.7K, 330 µs | **66K**, 2.6 ms | 59.4K, 2.7 ms | 22.5K, 16.0 ms | 10.6 |

**Transfers**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | 10.1K, 258 µs | 7.9K, 366 µs | **14.4K**, 164 µs | 14.2K, 160 µs | 1.0 |
| 2 | 12.9K, 178 µs | 8.3K, 491 µs | **17.6K**, 266 µs | 13.6K, 393 µs | 2.0 |
| 4 | 13.5K, 210 µs | 14.4K, 574 µs | **16.5K**, 501 µs | 14.8K, 1.4 ms | 3.8 |
| 8 | 9.6K, 310 µs | 17.3K, 1.0 ms | **18.5K**, 1.0 ms | 11.4K, 6.3 ms | 5.6 |
| 16 | 10.1K, 224 µs | **26.7K**, 1.4 ms | 19.4K, 2.7 ms | 13.9K, 5.5 ms | 6.3 |
| 32 | 10.3K, 255 µs | **35.5K**, 2.3 ms | 9.5K, 16.2 ms | 10.6K, 14.4 ms | 3.3 |

**Balanced, with 1 ms added to every sync**

| Threads | SQLite | LevelDB | walrusdb | without group commit | commits per sync |
|---|---|---|---|---|---|
| 1 | **1.4K**, 1.7 ms | 1.4K, 2.0 ms | **1.4K**, 1.8 ms | 1.4K, 1.7 ms | 1.0 |
| 2 | 1.4K, 1.7 ms | 2K, 3.2 ms | **2.9K**, 1.8 ms | 1.5K, 16.8 ms | 2.0 |
| 4 | 1.4K, 1.6 ms | 3.4K, 3.5 ms | **5K**, 2.1 ms | 1.6K, 56.1 ms | 4.0 |
| 8 | 1.2K, 7.6 ms | 6.2K, 3.4 ms | **8.9K**, 2.2 ms | 1.5K, 127 ms | 7.9 |
| 16 | 1.2K, 1.7 ms | 11.1K, 4.0 ms | **15.4K**, 2.7 ms | 1.5K, 219 ms | 15.8 |
| 32 | 1K, 7.4 ms | 18.9K, 4.7 ms | **20.7K**, 5.4 ms | 1.5K, 785 ms | 24.8 |

## Group commit

![Group commit](group-commit.svg)

Operations per second, then 99th percentile latency. On the slower disk every sync takes 1 ms longer.

| Threads | This disk, off | on | Slower disk, off | on | Commits per sync |
|---|---|---|---|---|---|
| 1 | 24.7K, 147 µs | 22.8K, 160 µs | 1.4K, 1.7 ms | 1.4K, 1.8 ms | 1.0 |
| 2 | 27.9K, 228 µs | 26.6K, 242 µs | 1.5K, 16.8 ms | 2.9K, 1.8 ms | 2.0 |
| 4 | 28.4K, 820 µs | 33K, 399 µs | 1.6K, 56.1 ms | 5K, 2.1 ms | 4.0 |
| 8 | 23K, 3.3 ms | 33.1K, 941 µs | 1.5K, 127 ms | 8.9K, 2.2 ms | 7.9 |
| 16 | 19.1K, 10.5 ms | 44.4K, 1.4 ms | 1.5K, 219 ms | 15.4K, 2.7 ms | 15.8 |
| 32 | 22.5K, 16.0 ms | 59.4K, 2.7 ms | 1.5K, 785 ms | 20.7K, 5.4 ms | 24.8 |

## Cache size and data size

![Cache size and data size](size.svg)

Operations per second, then 99th percentile latency. The fastest is in bold, with any within 5% of it.

| MB of cache | SQLite | LevelDB | walrusdb | walrusdb with LRU |
|---|---|---|---|---|
| 1 | 87.8K, 149 µs | **192K**, 378 µs | 175K, 373 µs | 149K, 395 µs |
| 16 | 81.8K, 162 µs | **188K**, 397 µs | **185K**, 374 µs | 161K, 384 µs |
| 160 | 79.6K, 179 µs | 177K, 418 µs | **237K**, 321 µs | 201K, 356 µs |

| Keys | SQLite | LevelDB | walrusdb |
|---|---|---|---|
| 100K | 98K, 146 µs | 192K, 413 µs | **244K**, 322 µs |
| 1M | 80.3K, 178 µs | **182K**, 412 µs | **190K**, 364 µs |
| 10M | 67K, 202 µs | 137K, 448 µs | **165K**, 400 µs |

## Recovery

![Recovery](recovery.svg)

| Updates before the crash | walrusdb (log to read) | without checkpoints | SQLite | LevelDB |
|---|---|---|---|---|
| 60K | 191 ms (14 MB) | 189 ms (14 MB) | 1.5 ms | 37 ms |
| 250K | 184 ms (12 MB) | 507 ms (60 MB) | 1.6 ms | 29 ms |
| 1M | 65 ms (1 MB) | 2.0 s (241 MB) | 1.7 ms | 18 ms |
