# Benchmark results

Each `bench/run_bench.sh` run writes a folder `<label>-<date>/`:

- `results.csv`: one row per timed run. `plot.py` takes the median. Older files also have
  a `median` row for each combination.
- `machine.txt`: CPU, kernel, filesystem, library versions and the settings used.
- `results.md` and the charts, which `bench/plot.py` makes from the other two.

Runs from before stage 8 are two files each, `<label>-<date>.csv` and `.machine.txt`.

## CSV columns

| Column | Meaning |
|---|---|
| `engine` | `sqlite`, `leveldb` or `walrusdb`; `walrusdb-nogroup` is walrusdb without group commit, `walrusdb-lru` with LRU instead of CLOCK, `walrusdb-nockpt` without checkpoints |
| `workload` | `readheavy` (95% get), `balanced` (50/50), `scan` (95% scans of 10 to 100 keys), `transfer` (two-key read-modify-write), `bulkload-sorted`, `bulkload-random`, `recovery` (open again after `kill -9`; the time is in `seconds`, `p50_us` and `p99_us`, and `ops` is the number of updates before the crash) |
| `run` | `1`..`N`, or `median` (the run with the median ops/s) |
| `ops_per_sec`, `p50_us`, `p99_us` | throughput and latency; `latency_unit` says whether latency is per operation or per 10,000-row batch |
| `check` | `total-conserved` when the sum of all transfer balances was unchanged after the run, `last-commit-there` when the last update before the crash was found after it |
| `durable` | `no` if the engine does not yet put every write on disk before returning; do not compare those write numbers with the others. That was walrusdb in stage 4. Not in older files, where every engine was durable |
| `commits`, `syncs` | transactions committed, and calls of `fsync` and `fdatasync`, during the run. In the stage 7 file, `syncs` counts only syncs of walrusdb's log, and both are empty for the other engines. Not in older files |
| `sync_delay_us` | how much longer every sync was made to take |
| `log_mb` | for `recovery`, how much log walrusdb read when it opened |
| `experiment` | the part of `run_bench.sh` that the row belongs to |
| `sync_us` | how long one of the `syncs` took on average, with the delay. Not in files from before 24 December 2026 |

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

`cloud-vm-2026-12-23/` is the full suite of stage 8, and where the numbers in the main
README first came from. Its recovery part ran a few minutes after the rest, because the first
attempt hung on a bug in walrus-bench: it forked a process that already had LevelDB's
background thread. `run_bench.sh` now does everything in one go.

`laptop-2026-12-23/` stopped at its second test, because of a bug in walrus-bench.
`laptop-2026-12-24/` is the first full run on a laptop. A few of its results are unfair,
because the disk was faster for a moment: read-heavy with 32 threads, SQLite in the
read-heavy row of the first table, and LevelDB with 32 threads on the slower disk. Later
runs alternate the engines to avoid that.

`laptop-2026-12-24-2/` and `cloud-vm-2026-12-24/` are the two to compare. Both were
measured with the engines taking turns. The numbers in the main README are the laptop's.

To run it yourself:

```
LABEL=laptop bench/run_bench.sh
```
