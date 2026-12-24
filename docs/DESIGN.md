# walrusdb design

walrusdb is a general-purpose, crash-safe, transactional key-value storage
engine in C. It stores byte-string keys and values in a B+tree on disk, caches
hot pages in memory, and uses a write-ahead log so a crash at any moment never
loses a committed write or keeps half of an uncommitted one. It knows nothing
about any application.

Three demos sit on top and use only `walrus.h`:

- **walrus-bench**: throughput and p99 latency against SQLite and LevelDB.
- **walrus-crash**: kills the engine at random moments under load, then checks
  nothing was lost (including a money-transfer total that must never change).
- **walrus-shell**: an interactive prompt with `put`, `get`, `scan`, `begin`,
  `commit`, plus commands that show the tree shape and buffer-pool stats.

Every number in this document is a goal to measure, not a promise.

## Carried over from the banking project

| From online-banking-management-system | In walrusdb | Status |
|---|---|---|
| `pread_full`, `pwrite_full` (retry on short I/O and EINTR) | `src/common/io.c`, the base of `storage/disk.c` | done (stage 0) |
| `fdatasync` checks, `storage_fatal_after_prepare` | `wdb_sync_or_die` / `wdb_fatal_io`: a failed sync stops the engine (exit 87) | done (stage 0) |
| `BANK_FAILPOINT`, `maybe_failpoint` | `WDB_FAILPOINT(name)`, `WALRUS_FAILPOINT=name[:N]` (exit 86) | done (stage 0) |
| Makefile flags `-std=c11 -Wall -Wextra -Wpedantic` | kept, plus `asan` and `tsan` targets | done (stage 0) |
| PREPARED then COMMITTED journal with idempotent redo | the WAL: UPDATE, COMMIT, ABORT, CLR records, with undo; checkpoint records and redo | done (stages 5 and 6) |
| `repair_partial_tail` | log tail check with a CRC32 on every record | done (stage 5) |
| Locking two records in ascending order | the lock manager's rule for multi-key transactions | done (stage 5) |
| `tests/test_transactions.c` (forked children crash at a failpoint) | failpoint and `kill -9` runs in `test_txn`, and `tests/crash/walrus-crash.c` | done (stages 5 and 6) |
| 200 threaded and 50 cross-process transfers | the transfer workload in walrus-bench and walrus-crash | done |

Left behind: the server, client, roles, password hashing, the text record
format, per-file mutexes, fcntl locks and the global financial mutex.

## Architecture

Every call moves straight down the stack:

```
walrus.h API  →  txn (transactions, key locks)  →  btree  →  buffer pool  →  disk
                        ↓
                       wal (log manager, recovery, checkpoints)
```

The transaction layer appends a log record for every page change, and the
buffer pool may only write a page to `walrus.db` after the log covering that
page is on disk (the WAL rule).

## Public API

[`include/walrus.h`](../include/walrus.h) is the reference: open, close, sync,
begin, commit, abort, get, get for update, put, delete, scan, statistics and the
tree check.

Keys up to 64 bytes, values up to 1 KB in version 1, kept in byte order. A NULL
transaction runs one operation in its own transaction. `WDB_LOCK_TIMEOUT` means
abort and retry. `wdb_get_for_update` takes the exclusive lock immediately so
read-then-write transactions do not deadlock on lock upgrades. `wdb_sync` makes a
checkpoint; no commit depends on it, and one is made after every `checkpoint_mb`
of log anyway. `wdb_open` recovers by itself, and `wdb_get_stats` says what it did.

Three things differ from the first outline:

- Every call takes the database as well as the transaction. With only a
  transaction argument, a NULL one would not say which database to use.
- The statistics call is `wdb_get_stats`, because C does not allow a function
  and a type to both be called `wdb_stats`.
- `wdb_close` returns an error code, because a failed save must not go unseen.

The tools and the benchmark adapter include only `walrus.h`; the build does not
give them a path to the engine's own headers.

`walrus-import` bulk-loads a two-column `key,value` CSV in batches of 10,000,
with `--resume-from <line>`, reporting and skipping rows it cannot load. At the
end it checks the tree and that the number of keys grew by the number of new
rows.

## Layout

```
include/walrus.h
src/
  common/   io.c, failpoint.c                      (stage 0)
  storage/  disk.c, page.h, crc32.c                (stage 1, done)
  buffer/   bufpool.c, replacer_lru.c              (stage 2, done)
            replacer_clock.c                       (stage 7, done)
  btree/    btree.c, node.c, btree_check.c         (stage 3, done)
  txn/      txn.c, lockmgr.c                       (stage 5, done)
  wal/      log.c, logrec.c                        (stage 5, done)
            recovery.c                             (stage 6, done)
  walrus.c  glues the layers behind walrus.h
tools/      walrus-shell, walrus-import, walrus-check
bench/      walrus-bench, adapters, syncs.c, run_bench.sh, plot.py, results/
tests/      unit/, tools/, crash/
```

A layer only calls the layer directly below it; the transaction layer has two
below it, the tree and the log. The tree and the buffer pool know nothing about
transactions or the log: they call functions they were given (`wdb_bt_hooks`,
`wdb_bp_set_wal_hook`). SQLite and LevelDB are only
linked into walrus-bench, never into the engine.

## On-disk formats

A database is a folder with `walrus.db` (4 KB pages) and the log in one or more
`walrus-<base LSN>.wal` files. Integers are little-endian, fixed width.

### Data file header (page 0)

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 8 | magic | `WALRUSDB` |
| 8 | 4 | format_version | bump on layout change |
| 12 | 4 | page_size | 4096 |
| 16 | 4 | page_count | pages in the file |
| 20 | 4 | freelist_head | first free page, 0 if none |
| 24 | 4 | root_page | B+tree root |
| 28 | 4 | tree_height | stats and sanity checks |
| 32 | 8 | checkpoint_lsn | where recovery starts |
| 40 | 4 | checksum | CRC32 of this page |
| 44 | 4 | free_pages | length of the free list |
| 48 | 8 | header_lsn | LSN of the last logged change to this page |

### Page header (first 32 bytes of every tree page)

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 4 | page_id | sanity check |
| 4 | 1 | page_type | 0 new (allocated, not yet formatted), 1 leaf, 2 internal, 3 free |
| 5 | 1 | flags | reserved |
| 6 | 2 | num_cells | entries on the page |
| 8 | 8 | page_lsn | LSN of the last change; redo applies a record only if its LSN > page_lsn |
| 16 | 4 | checksum | CRC32 with this field zeroed |
| 20 | 4 | link | right sibling (leaf) or leftmost child (internal) |
| 24 | 2 | free_start | end of the slot array |
| 26 | 2 | free_end | start of the cell area |
| 28 | 4 | reserved | |

### Disk manager (stage 1)

`src/storage/disk.c` treats `walrus.db` as an array of pages and owns page 0.

- **Checksums.** Every write stamps the page's own number into `page_id` and a
  CRC32 of the page, with the checksum field zeroed, into `checksum`. The CRC
  uses the carry-less multiplication of x86-64 CPUs that have it (0.2 µs per
  page), and slicing-by-8 tables elsewhere (1.9 µs). Every read checks both, so a
  flipped bit, a torn write or a page written to the wrong offset comes back as
  `WDB_DISK_CORRUPT`.
- **Free list.** A freed page is rewritten as type 3 with `link` pointing at
  the previous head, and becomes the new head. Allocation pops the head (most
  recently freed first) and rewrites it as type 0; with an empty list it grows
  the file by one page. Freeing page 0, a page past the end or a page that is
  already free is refused.
- **Header writes.** Header and free-list changes are kept in memory and
  written by `wdb_disk_sync` / `wdb_disk_close`: data pages are synced first,
  then the header is written and synced, so the header never refers to bytes
  that could still be lost.
- **Damaged free list.** If the list is malformed at open (wrong type, bad
  checksum, out of range or a cycle), it is dropped and its pages are leaked,
  rather than ever handing out a page in use.
- **Logging.** From stage 5 the tree logs its header changes (root, height, page
  count) like changes to any page. It only takes new pages from the end of the
  file (`wdb_disk_extend`), so undoing an allocation is putting the old header
  back. The free list is not logged. Nothing in version 1 frees a page; page
  merges would have to log it first.
- **One opener.** `wdb_disk_open` takes an exclusive `flock`, so a second open
  of the same file, from this process or another, gets `WDB_DISK_BUSY`.
- **Concurrency.** Reads and writes of different pages run in parallel
  (`pread`/`pwrite`); allocation, freeing and header updates take one mutex.

### Buffer pool (stage 2)

`src/buffer/bufpool.c` keeps a fixed number of 4 KB frames in memory. Callers
fetch (pin) a page, latch it, use its bytes, release the latch and unpin it,
saying whether they changed it.

- **Pins.** A page with a pin count above 0 is never evicted. If every frame is
  pinned, a fetch returns `WDB_BP_FULL` instead of waiting.
- **Replacement.** `replacer.h` is a small interface with two policies behind it.
  CLOCK is the default since stage 7: one bit per frame, set when a cached page is
  used again, and a hand that clears set bits and evicts the first page without
  one. LRU evicts the page fetched longest ago. See stage 7 below for how they
  compare.
- **Latches.** Each frame has a read-write latch for the page's bytes.
- **Locks.** Finding a cached page takes one of 64 mutexes, by page number, and a
  clean unpin takes none. Misses, evictions, dirty flags and flushes go through one
  pool mutex. A frame can only be evicted while both are held and its pin count is
  0. (Until stage 7 the pool mutex guarded everything.)
- **Misses do not block hits.** Disk reads and eviction writes run outside the
  pool mutex. Meanwhile both the outgoing and the incoming page number map to
  the frame, which is marked busy, so a thread wanting either page waits rather
  than reading a stale copy from disk.
- **Dirty pages.** A dirty page is written before its frame is reused. If that
  write fails, the page stays in memory, still dirty, and the fetch that needed
  the frame gets the error.
- **WAL rule.** `wdb_bp_set_wal_hook` installs a function called with a page's
  `page_lsn` before every data-page write; if it fails, the write does not
  happen. It is also called with the header's LSN before a sync writes the
  header. It is connected to `wdb_log_flush`.
- **Flush.** `wdb_bp_flush_all` writes each dirty page from a copy taken under
  its shared latch, then syncs the file. Other threads can keep working.

Slotted pages: a 4-byte slot array (offset, length) grows forward in key order;
cells grow backward. Leaf cell: `key_len(1) | val_len(2) | key | value`.
Internal cell: `key_len(1) | child(4) | key`. A full page splits by moving the
upper half to a new page and pushing its first key into the parent. Version 1
does not merge half-empty pages.

### B+tree (stage 3)

`node.c` works on one 4 KB page with no I/O or locking; `btree.c` builds the
tree from pages in the buffer pool; `btree_check.c` verifies it.

- **Search.** Binary search over the slots, in byte order. A separator equals
  the first key of the page to its right, so an equal key goes right.
- **Splits.** A leaf split copies the right half's first key up to the parent;
  an internal split moves its middle key up. The cut balances bytes, not entry
  counts, because entries vary from 4 bytes to about 1 KB.
- **Sorted loads.** When the new key is the largest in the tree, the left page
  stays full and only the new entry moves right, so sorted input fills pages
  instead of leaving them half empty.
- **All or nothing.** A put first walks down, plans every split up to the root
  and allocates the new pages; only then does it log and change anything. If a
  page cannot be read, locked or allocated, the tree is exactly as before. This needs up to
  `2 * height + 1` free frames.
- **Deletes** remove the slot; the bytes come back when an insert compacts the
  page. Leaves are never merged, so one can be empty. Scans pass over it.
- **Scans** copy one leaf at a time and hold no lock or pin between calls. They
  follow sibling links, which stays correct while the tree changes because
  leaves are never removed and a split only moves keys right. A scan is not a
  snapshot.
- **Locking.** One tree-wide read-write lock: reads in parallel, writes alone.
  A writer also latches each page while changing it, one at a time, because a
  flush may be copying it.
- **`wdb_bt_check`** checks that every page is well formed, keys ascend and stay
  in the range their parent gives, all leaves have equal depth, and sibling
  links visit the leaves in order.

### Write-ahead log (stage 5)

The log is a row of segment files, so that its old end can be deleted. Each starts
with a 32-byte header (magic `WALRUSLG`, version, base LSN, CRC32), and records
follow. An LSN counts bytes from the start of the database's life and never goes
down; a record's place in its file is its LSN minus the file's base LSN plus 32. A
new segment starts after a quarter of `checkpoint_mb`, once the full one is synced,
so only the last one can end in a torn record. (Stage 5 had one file, `walrus.wal`,
which is still read.)

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 8 | lsn | the record's own LSN; tells it from bytes left over from an older log |
| 8 | 8 | prev_lsn | previous record of the same transaction |
| 16 | 8 | undo_next_lsn | CLR only: next record still to undo |
| 24 | 8 | txn_id | |
| 32 | 4 | length | of the whole record |
| 36 | 4 | page_id | UPDATE and CLR; 0 is the file header |
| 40 | 1 | type | BEGIN, UPDATE, COMMIT, ABORT, CLR, END, CHECKPOINT_BEGIN, _END, _TXNS, _PAGES |
| 42 | 2 | ranges | how many byte ranges (or checkpoint table entries) follow |
| 44 | | ranges | each: offset (2), length (2), before (UPDATE only), after |
| end | 4 | crc32 | detects a torn final record |

There is one record per page change. An insert touches three places on a page
(header, slots, cells), so a record holds a list of changed ranges instead of one
long one. A split logs one record per page touched, inside the same transaction.
Records for new pages hold the whole page, because after a power failure the
space a file has just grown into can contain anything.

- **Appending** copies the record into memory. `wdb_log_flush(lsn)` writes and
  syncs, for several threads at once if it can: see group commit below.
- **Room to write.** A sync takes about twice as long if the file has grown, because
  the file system then has to save the new length too. So small writes extend the
  last segment by 256 KB of zeros at a time. The first zeros end the log just as the
  end of the file would, and opening the database cuts them off.
- **End of the log.** At open, records are checked one by one; the log ends before
  the first that is short, has the wrong LSN or fails its CRC32. What is left of
  that one is cut off. In any segment but the last it means damage, and the
  database is not opened.
- **Failures.** A failed sync stops the process (exit 87). A failed write stops the
  engine: every later call returns `WDB_IO`, and by the WAL rule no page reaches
  the data file any more. The database has to be reopened.

### Group commit (stage 7)

A commit has to wait for a sync, and a disk does only so many per second. But one
sync makes everything written before it durable, so threads that commit at the same
time can share it.

- **Leader and followers.** The first thread that needs a sync leads: it writes and
  syncs the log for all. Those who come meanwhile sleep. If their record was not
  part of that write, one of them leads the next sync, for all of them.
- **Gathering.** Before syncing, the leader waits until as many threads have come as
  took part last time, for at most half the time a sync takes, and 1 ms. That turns
  2 commits per sync into 4 with 4 threads. A single thread is never made to wait.
- **Off switch.** With `group_commit = -1` every commit does its own sync.

The plan was a separate flusher thread. Both were built and measured. With 4 to 16
threads they are equally fast, but with one thread every commit has to wake the
flusher and be woken by it, which cost 23 to 37% of the throughput. A
leader does the work itself, and there is no thread to start, stop and handle
failures of.

Before, threads already shared a sync now and then, by queueing on the mutex. That
gave 1.1 to 1.5 commits per sync, and it was unfair: the thread that had just synced
often got the mutex again while others starved.

Commits per second and 99th percentile latency of single puts, with every sync slowed
down by 1 ms to act like a typical SSD:

| Threads | Stage 6 | Off | On | Commits per sync, on |
|---|---|---|---|---|
| 1 | | 719, 1.8 ms | 728, 1.8 ms | 1.0 |
| 4 | 685, 165 ms | 712, 116 ms | 2,635, 2.2 ms | 4.0 |
| 16 | 687, 810 ms | 727, 1,212 ms | 8,896, 2.6 ms | 16.0 |

### Tuning (stage 7)

What `perf` found, and what was done about it. Measured on a 4-core cloud VM:

| Hot spot | Change | Before | After |
|---|---|---|---|
| Cached reads: 4 threads queue for the pool mutex, six times per read | a mutex per part of the page table, unpin without a lock, CLOCK, transaction ids only for writers | 281,000 reads/s | 1,519,000 reads/s |
| Single commits: each sync also saves the log's new length | make room ahead | 6,400 to 8,700 commits/s | 15,100 to 18,700 commits/s |
| Bulk loading: more than half of the time goes to CRC32 and to comparing pages for the log | carry-less multiplication; compare 128 bytes, then 8 at a time | 313,000 sorted and 171,000 random rows/s | 415,000 and 229,000 |

**CLOCK against LRU.** In a simulation with 10,000 pages, a cache of 1,000 and
skewed access (Zipf 0.99), CLOCK finds 67.4% of the pages in the cache and LRU 66.4%;
with a scan of 3,000 pages now and then, 67.0% and 66.0%. A page starts without its
bit set, so pages used only once go first. With uniform access they are equal. The
bigger difference is the lock: LRU has to move a page to the front of a list on every
hit, so 4 threads get 424,000 cached reads/s instead of 1,519,000. LRU stays as the
option `cache_policy = WDB_CACHE_LRU`, to compare with.

What limits writers now is the tree-wide lock and page locks (see Transactions).

### Checkpoints (stage 6)

Without checkpoints the log would grow for ever and recovery would read all of it.
The put or delete that finds `checkpoint_mb` (default 16) of log since the last one
makes the next, in passing; other threads go on. `fuzzy_checkpoint` in `txn.c`:

1. Write every dirty page and sync, with no lock held. This is nearly all of the
   work.
2. Hold off writers for a moment by locking the tree in shared mode. Append
   CHECKPOINT_BEGIN; the unfinished transactions with their last LSN; the pages
   dirtied since step 1 with their `rec_lsn`, the first change that may be missing
   on disk; and CHECKPOINT_END. Flush the log. Sync the data file, then store the
   LSN of CHECKPOINT_BEGIN in its header.
3. Delete the segments that lie wholly before the oldest of: CHECKPOINT_BEGIN, any
   `rec_lsn`, and the first record of any unfinished transaction.

BEGIN and the list of transactions are appended in one step with respect to COMMIT
records. Otherwise recovery could see a COMMIT first, then find the transaction in
the list and undo it. Writers are listed too if they are single puts outside a
transaction.

A crash before the header is written leaves the old checkpoint in force. The new
one is then just some records that recovery skips.

`wdb_sync` and `wdb_close` do more if no transaction has changes: the data file
gets everything, the end of the log becomes `checkpoint_lsn`, and the log starts
again empty.

### Recovery (stage 6)

`recovery.c` runs inside `wdb_open`, on the buffer pool, if there are records from
`checkpoint_lsn` on.

- **Analysis** reads the log from the checkpoint to the end. It starts with the
  checkpoint's unfinished transactions, adds each one it meets, and strikes those
  with a COMMIT or END. The rest are the losers. The oldest `rec_lsn` is where redo
  starts.
- **Redo** repeats every UPDATE and CLR whose LSN is above the `page_lsn` of its
  page, losers included. Afterwards every page is as it was in memory. Pages that
  were clean at the checkpoint are not even read for older records, and a record
  that holds a whole new page needs no old one on disk. Records for a page past the
  end of the file are skipped: the header is from after a rollback that gave the
  page back.
- **Undo** rolls the losers back together, newest change first, with the same code
  as `wdb_abort`: one CLR per change, pointing at the next change to undo.
- At the end the data file gets everything and the log starts again empty.

A crash during recovery is harmless. The header still has the old checkpoint, so
the next recovery starts the same way. Redo repeats the CLRs that reached the log,
and undo goes on from the last one, so nothing is undone twice.

How it is tested:

- After a crash, recovery and the independent replay in `test_txn.c` run on two
  copies and must arrive at the same pages, byte for byte.
- Failpoints crash the engine in the middle of a commit, a split, a rollback, a
  checkpoint and the deletion of log, and crash recovery itself up to 13 times in a
  row while it redoes, undoes and finishes.
- walrus-crash, see below.

### Transactions (stage 5)

`txn.c` runs tree operations with hooks: the tree asks before it uses a page
(`claim`) and reports every page change before making it (`log`).

- **Undo is physical.** `wdb_abort` walks the `prev_lsn` chain and puts the before
  bytes back, newest first, splits included. Every page ends up byte for byte as
  it was, except for `page_lsn` and the checksum. Each step is logged as a CLR.
- **Key locks** (strict 2PL) isolate transactions: shared to read, exclusive to
  write, held until the transaction is over and durable.
- **Page locks** make physical undo right: putting old bytes back must not wipe out
  another transaction's change to the same page. A writer locks each page it
  changes, and page 0 if it splits one. They are released as soon as the COMMIT
  record is in the log, before the sync, because from then on the transaction
  cannot roll back, and whoever builds on it has a later COMMIT record.
- **What that costs.** Two open transactions cannot both write keys on the same
  4 KB page, and only one at a time can split pages. Readers are not affected.
  Berkeley DB's B-trees lock pages in the same way. The alternative is logical
  undo (undoing an insert with a delete), which allows more concurrency and needs
  a more complicated recovery. It is a stretch goal.
- **Scans** in a transaction take shared page locks on the leaves they read, so no
  key can appear in or vanish from a range already scanned. Outside a transaction
  a scan waits for leaves with uncommitted changes, but keeps no locks. Either way
  it returns only what is durable.
- **Waiting.** Nobody waits for a lock while holding the tree lock: the operation
  backs out unchanged, waits, and starts again. Requests queue first come first
  served. There is no deadlock detection; a wait ends after `lock_timeout_ms` with
  `WDB_LOCK_TIMEOUT`.
- **Lock order.** A writer locks the leaf page, then the key, so transactions that
  write in ascending key order do not deadlock, apart from page splits.
- **Failed calls** change nothing and leave the transaction open.

How it is tested: pages are compared byte for byte after a rollback, with splits
and with a cache so small that uncommitted pages go to disk and back. A minimal
replay in `test_txn.c` rebuilds the data file from the log alone, and checks that no
page is newer than the log.

Known limit: a power failure can tear a 4 KB page write in half. The checksum
detects that, but the log cannot rebuild such a page. PostgreSQL logs full page
images to handle it.

## Stages and gates

Each stage ends with a gate: its tests pass and it can be demoed.

0. **Groundwork** (done). Repo, Makefile with `asan` and `tsan`, CI on every
   push, I/O helpers and failpoint macro, walrus-bench with SQLite and LevelDB
   adapters. *Gate:* baseline numbers in `bench/results/`.
1. **Disk manager** (done). Allocate, free, read, write 4 KB pages; header;
   free list; CRC32. Tests: 10,000 random pages round-trip; a flipped byte is
   caught; freed pages are reused.
2. **Buffer pool** (done). Frames, page table, pin counts, dirty flags, LRU, per-frame
   latch, hit/miss counters. Tests: pinned pages never evicted; LRU order;
   dirty pages written before reuse; 8 threads under TSan.
3. **B+tree** (done). Slotted pages, search, insert with splits, delete without merge,
   ordered scans, `btree_check`. Tests: 1 million random ops against an
   in-memory reference, `btree_check` every 1,000 ops, varied key orders.
4. **Public API and shell** (done). `walrus.h` single-op calls, walrus-shell,
   walrus-import, walrusdb adapter in walrus-bench. *Gate:* first demo.
5. **WAL, transactions, key locks** (done). LSNs, WAL rule in the buffer pool,
   begin/commit/abort, shared/exclusive key locks with timeout. Tests: abort
   restores every byte; ported banking transfer tests conserve the total.
6. **ARIES recovery and checkpoints** (done). Analysis, redo, undo, CLRs, fuzzy
   checkpoints, log truncation. *Gate:* walrus-crash survives 1,000 random
   kills. Passed on 2026-12-23: 1,000 kills and 635 more during recovery, 1.8
   million reported transactions, 470 rolled back, nothing lost (seed 2026).
7. **Group commit and tuning** (done). Shared log syncs, perf profiling, CLOCK.
   *Gate:* crash test passes with group commit; fsyncs/s drop. Passed on 2026-12-23:
   1,000 kills and 688 more during recovery, 2.6 million reported transactions,
   nothing lost (seed 2027), and 4 threads need 3.8 times fewer syncs per commit in
   the balanced workload, 16 threads 10 times fewer.
8. **Benchmarks and write-up** (done). Full suite, charts, README results, recorded
   crash demo. *Gate:* every number in the README comes from a command anyone can run:
   `bench/run_bench.sh` for the results, `walrus-crash --runs 1000` for the crash test.

Stretch: logical undo (to drop page locks), latch crabbing, page merges, overflow pages, MVCC, multiple trees per
file, an epoll TCP server reusing the banking project's `net.c`.

## Benchmarks

Same durability promise for every engine: a commit is on disk when the call
returns. Workloads: read-heavy (95/5), balanced (50/50), scans of 10 to 100
keys, two-key transfers, bulk load (sorted then random), and the time to open again after
a crash. One knob varies at a time: data size, cache size, threads, group commit,
checkpoints. Reported are the median of three runs with p50/p99, ops/s, machine and
disk.

Every timed run lasts 5 seconds, and the engines take turns: one run of each, then the
next run of each, with another engine first. The first laptop results showed why. For a
few seconds at a time its disk synced four times faster than usual, and whichever engine
was running looked better than it is. A fixed number of operations made that worse,
because with 32 threads all three runs of an engine fit into one such moment.

`bench/run_bench.sh` runs all of it and `bench/plot.py` turns the CSV into charts,
tables and the results section of the README, so none of those is typed by hand.

`bench/syncs.c` stands in for `fsync` and `fdatasync` in the whole benchmark program,
so it sees the syncs of all three engines alike. It counts and times them, which lets
`plot.py` mark results for which the disk was unusual. It can also make each take longer
(`--sync-delay-us`), because the disk of a cloud VM may answer in 50 µs where a laptop
SSD needs milliseconds.

## Crash testing

`tests/crash/walrus-crash.c` loops on one database: start a load process (two
threads of transfers between 1,000 `acct:` keys, two of transactions with 1 to 150
puts and deletes, reported over a pipe once committed), `kill -9` after 50 to
500 ms, in every third run kill recovery too, then reopen and check. The transfer
total must be unchanged. Every reported transaction must be there. What a
transaction does follows from the seed and its number, so the checker also knows
what each thread was doing when it died, and that must be there in full or not at
all. There may be no other key, and the tree and all its pages must be sound. Cache
size varies from 256 KB to 4 MB, with a checkpoint every 1 MB of log. Group commit is
on in three of four runs, and CLOCK is the policy in three of four. Gate: 1,000
loops, zero failures.

`make test-crash` runs 100 of them, also in CI.

Failpoints for exact moments: `after_log_append`, `before_commit_sync`,
`mid_split`, `during_checkpoint` (before and after the header write),
`during_log_drop`, `during_redo`, `during_undo`, `disk_before_header_write`,
`disk_after_header_write`.

`kill -9` tests process crashes, not power loss (the OS page cache survives).
