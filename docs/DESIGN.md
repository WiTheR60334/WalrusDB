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
| PREPARED then COMMITTED journal with idempotent redo | the WAL: UPDATE, COMMIT, ABORT, CLR, checkpoint records, with undo | stage 5-6 |
| `repair_partial_tail` | log tail check with a CRC32 on every record | stage 5 |
| Locking two records in ascending order | the lock manager's rule for multi-key transactions | stage 5 |
| `tests/test_transactions.c` (forked children crash at a failpoint) | template for `tests/crash/` | stage 5-6 |
| 200 threaded and 50 cross-process transfers | the transfer workload in walrus-bench and walrus-crash | bench: done; crash: stage 6 |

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

## Public API (stage 4 onward)

```c
typedef struct wdb wdb;
typedef struct wdb_txn wdb_txn;
typedef struct wdb_iter wdb_iter;

typedef struct {
    size_t cache_pages;       /* buffer pool size, in 4 KB pages */
    int group_commit;         /* 1 = share log syncs across commits */
    size_t checkpoint_mb;     /* take a checkpoint every N MB of log */
    unsigned lock_timeout_ms; /* give up waiting for a key lock after this */
} wdb_options;

int  wdb_open(const char *dir, const wdb_options *opt, wdb **out); /* runs recovery first */
void wdb_close(wdb *db);

int  wdb_begin(wdb *db, wdb_txn **out);
int  wdb_commit(wdb_txn *t);  /* returns only when durable */
void wdb_abort(wdb_txn *t);

int wdb_get(wdb_txn *t, const void *key, size_t klen, void *val, size_t cap, size_t *vlen);
int wdb_get_for_update(wdb_txn *t, const void *key, size_t klen, void *val, size_t cap, size_t *vlen);
int wdb_put(wdb_txn *t, const void *key, size_t klen, const void *val, size_t vlen);
int wdb_delete(wdb_txn *t, const void *key, size_t klen);

int  wdb_scan(wdb_txn *t, const void *lo, size_t lolen, const void *hi, size_t hilen, wdb_iter **out);
int  wdb_iter_next(wdb_iter *it, const void **key, size_t *klen, const void **val, size_t *vlen);
void wdb_iter_close(wdb_iter *it);

int wdb_stats(wdb *db, wdb_stats *out);
```

Keys up to 64 bytes, values up to 1 KB in version 1, kept in byte order. A NULL
transaction runs one operation in its own transaction. Errors: `WDB_NOTFOUND`,
`WDB_TOO_LARGE`, `WDB_LOCK_TIMEOUT` (abort and retry), `WDB_IO` (the engine
stopped; reopen to recover). `wdb_get_for_update` takes an exclusive lock
immediately so read-then-write transactions do not deadlock on lock upgrades.

`walrus-import` bulk-loads a two-column `key,value` CSV in batches of 10,000,
with `--resume-from <line>`, reporting and skipping oversize rows.

## Layout

```
include/walrus.h
src/
  common/   io.c, failpoint.c                      (stage 0)
  storage/  disk.c, page.h, crc32.c                (stage 1, done)
  buffer/   bufpool.c, replacer_lru.c              (stage 2, done)
  btree/    btree.c, node.c, btree_check.c         (stage 3, done)
  txn/      txn.c, lockmgr.c                       (stage 5)
  wal/      log.c, logrec.h, recovery.c, checkpoint.c (stages 5-6)
  walrus.c  glues the layers behind walrus.h
tools/      walrus-shell, walrus-import, walrus-dump, walrus-check
bench/      walrus-bench, adapters, run_bench.sh, plot.py, results/
tests/      unit/, crash/
```

A layer only calls the layer directly below it. SQLite and LevelDB are only
linked into walrus-bench, never into the engine.

## On-disk formats

A database is a folder with `walrus.db` (4 KB pages) and `walrus.wal`
(append-only log). Integers are little-endian, fixed width.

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
  CRC32 (slicing-by-8) of the page, with the checksum field zeroed, into
  `checksum`. Every read checks both, so a flipped bit, a torn write or a page
  written to the wrong offset comes back as `WDB_DISK_CORRUPT`.
- **Free list.** A freed page is rewritten as type 3 with `link` pointing at
  the previous head, and becomes the new head. Allocation pops the head (most
  recently freed first) and rewrites it as type 0; with an empty list it grows
  the file by one page. Freeing page 0, a page past the end or a page that is
  already free is refused.
- **Header writes.** Header and free-list changes are kept in memory and
  written by `wdb_disk_sync` / `wdb_disk_close`: data pages are synced first,
  then the header is written and synced, so the header never refers to bytes
  that could still be lost.
- **Crash behaviour before the WAL.** A crash between those two syncs leaves the
  previous header, which is valid. Pages allocated since then are leaked, not
  lost. If the old header's free list now points at a reused page, open detects
  the malformed list (wrong type, bad checksum, out of range or a cycle), drops
  it and leaks its pages rather than ever handing out a page in use. From stage
  5, header and free-list changes are logged and recovered instead.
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
- **LRU.** A frame joins the replacer when its last pin is dropped, and the
  victim is the frame unpinned longest ago. The replacer has its own small
  interface so CLOCK can be tried in stage 7.
- **Latches.** Each frame has a read-write latch for the page's bytes. One pool
  mutex guards everything else: page table, pin counts, dirty flags, LRU list.
- **Misses do not block hits.** Disk reads and eviction writes run outside the
  pool mutex. Meanwhile both the outgoing and the incoming page number map to
  the frame, which is marked busy, so a thread wanting either page waits rather
  than reading a stale copy from disk.
- **Dirty pages.** A dirty page is written before its frame is reused. If that
  write fails, the page stays in memory, still dirty, and the fetch that needed
  the frame gets the error.
- **WAL rule.** `wdb_bp_set_wal_hook` installs a function called with a page's
  `page_lsn` before every data-page write; if it fails, the write does not
  happen. Stage 5 plugs the log manager in here.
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
  and allocates the new pages; only then does it change anything. If a page
  cannot be read or allocated, the tree is exactly as before. This needs up to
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

### Log record

| Field | Size | Meaning |
|---|---|---|
| lsn | 8 | byte offset in the log |
| prev_lsn | 8 | previous record of the same transaction |
| txn_id | 8 | |
| type | 1 | BEGIN, UPDATE, COMMIT, ABORT, CLR, END, CHECKPOINT_BEGIN, CHECKPOINT_END |
| page_id | 4 | UPDATE and CLR |
| offset, length | 2 + 2 | byte range changed |
| before, after | length each | undo writes before, redo writes after |
| undo_next_lsn | 8 | CLR only |
| crc32 | 4 | detects a torn final record |

Physiological logging: one record per page change; a split logs one record per
page touched, inside the same transaction. Checkpoints record active
transactions and dirty pages with their recLSN.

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
4. **Public API and shell.** `walrus.h` single-op calls, walrus-shell,
   walrus-import, walrusdb adapter in walrus-bench. *Gate:* first demo.
5. **WAL, transactions, key locks.** LSNs, WAL rule in the buffer pool,
   begin/commit/abort, shared/exclusive key locks with timeout. Tests: abort
   restores every byte; ported banking transfer tests conserve the total.
6. **ARIES recovery and checkpoints.** Analysis, redo, undo, CLRs, fuzzy
   checkpoints, log truncation. *Gate:* walrus-crash survives 1,000 random
   kills.
7. **Group commit and tuning.** Log flusher thread, perf profiling, optional
   CLOCK. *Gate:* crash test passes with group commit; fsyncs/s drop.
8. **Benchmarks and write-up.** Full suite, charts, README results, recorded
   crash demo.

Stretch: latch crabbing, page merges, overflow pages, MVCC, multiple trees per
file, an epoll TCP server reusing the banking project's `net.c`.

## Benchmarks

Same durability promise for every engine: a commit is on disk when the call
returns. Workloads: read-heavy (95/5), balanced (50/50), scans of 10 to 100
keys, two-key transfers, bulk load (sorted then random), and later recovery
time. Vary one knob at a time: data size, cache size, threads, group commit.
Report the median of three runs with p50/p99, ops/s, machine and disk.

## Crash testing

`walrus-crash.sh` loops: start a load process (transfers between 1,000 `acct:`
keys plus checkable puts, acknowledged over a pipe), `kill -9` after 50 to
500 ms, reopen (recovery), then check the transfer total, every acknowledged
put, and `walrus-check`. Gate: 1,000 loops, zero failures.

Failpoints for exact moments: `after_log_append`, `before_commit_sync`,
`mid_split`, `during_checkpoint`, `during_redo`, `during_undo`.

`kill -9` tests process crashes, not power loss (the OS page cache survives).
