# Benchmark results

Each `bench/run_bench.sh` run writes two files here:

- `<label>-<date>.csv`: one row per timed run plus a `median` row per
  engine, workload and thread count.
- `<label>-<date>.machine.txt`: CPU, kernel, filesystem, library versions
  and the settings used.

## CSV columns

| Column | Meaning |
|---|---|
| `engine` | `sqlite`, `leveldb` or `walrusdb`; `walrusdb-nogroup` is walrusdb without group commit, `walrusdb-lru` with LRU instead of CLOCK |
| `workload` | `readheavy` (95% get), `balanced` (50/50), `scan` (95% scans of 10 to 100 keys), `transfer` (two-key read-modify-write), `bulkload-sorted`, `bulkload-random` |
| `run` | `1`..`N`, or `median` (the run with the median ops/s) |
| `ops_per_sec`, `p50_us`, `p99_us` | throughput and latency; `latency_unit` says whether latency is per operation or per 10,000-row batch |
| `check` | `total-conserved` when the sum of all transfer balances was unchanged after the run |
| `durable` | `no` if the engine does not yet put every write on disk before returning; do not compare those write numbers with the others. That was walrusdb in stage 4. Not in older files, where every engine was durable |
| `commits`, `syncs` | transactions committed and log syncs during the run; empty for SQLite, LevelDB and bulk loads, which do not count them. Not in files from before stage 7 |

## What is here now

`baseline-cloud-vm-2026-12-21.*` is the Stage 0 gate run: it proves the
harness works end to end on both engines. It was taken on a 4-core cloud VM
whose virtual disk acknowledges fsync very quickly, so the durable-write
numbers are far better than a real laptop SSD will give. Re-run on your own
machine before quoting any number.

`stage4-cloud-vm-2026-12-22.*` is the first run with all three engines, on the
same kind of machine. walrusdb was not durable yet, so its write results only show
that the harness drives it.

`stage5-cloud-vm-2026-12-23.*` is the first run in which walrusdb keeps the same
promise as the others: every write is on disk when it returns.

`stage7-cloud-vm-2026-12-23.*` shows what group commit does: compare `walrusdb` with
`walrusdb-nogroup` at 4 and 16 threads, and `syncs` with `commits`. It has 20,000
operations per run and 1, 4 and 16 threads. The VM's disk syncs in about 50 µs, which
makes sharing a sync worth less than on a laptop.

To run it yourself:

```
LABEL=laptop bench/run_bench.sh
```
