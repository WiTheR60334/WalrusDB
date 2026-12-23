/* Transactions over the B+tree: atomic, isolated and durable.
 *
 * Undo and redo are physical. Every page change is logged with the bytes before
 * and after it, and rolling back puts the bytes before it back, newest change
 * first. That is only right if nobody else changed the page in between, so a
 * transaction locks two kinds of things:
 *
 *   key locks   shared to read, exclusive to write, until the transaction is
 *               over and durable. They are what isolates transactions.
 *   page locks  exclusive on every page it changes, until its COMMIT record is
 *               in the log (from then on it cannot roll back) or its rollback
 *               is done. They protect undo. Page 0 stands for the file header,
 *               which a page split changes. A scan also takes them, shared, on
 *               the leaves it reads, so nobody can add a key to a range that a
 *               transaction has scanned.
 *
 * Order: a writer takes the lock on a key's leaf before the lock on the key. As
 * leaves are in key order, transactions that write in ascending key order do not
 * deadlock, apart from page splits.
 *
 * Nothing waits for a lock while holding the tree lock. An operation that finds
 * a lock taken backs out unchanged, waits, and starts again.
 *
 * With a NULL transaction, an operation runs in a transaction of its own.
 *
 * A failed log write, or a rollback that cannot finish, stops the engine: every
 * call from then on returns WDB_LOG_IO, and the database must be reopened.
 *
 * Functions return WDB_BT_*, WDB_BP_*, WDB_DISK_*, WDB_LOG_* or WDB_LOCK_*
 * codes. After an error the transaction is still open and the failed call
 * changed nothing.
 */
#ifndef WALRUS_TXN_H
#define WALRUS_TXN_H

#include "../btree/btree.h"
#include "../wal/log.h"
#include "lockmgr.h"

typedef struct wdb_txnmgr wdb_txnmgr;
typedef struct wdb_txn wdb_txn;
typedef struct wdb_txn_cursor wdb_txn_cursor;

/* Uses tree and log but does not own them. The buffer pool under the tree must
 * already follow the WAL rule for this log. A put or delete that finds more than
 * checkpoint_bytes of log since the last checkpoint makes one first (0 = never). */
int wdb_txnmgr_create(wdb_btree *tree, wdb_log *log, unsigned lock_timeout_ms,
                      uint64_t checkpoint_bytes, wdb_txnmgr **out);

/* Roll back every open transaction. Their handles are gone. */
void wdb_txnmgr_abort_all(wdb_txnmgr *m);

/* Free m, and forget about transactions that are still open. */
void wdb_txnmgr_destroy(wdb_txnmgr *m);

/* Write the changed pages to the data file and drop the log that recovery no
 * longer needs. If no open transaction has made changes, that is all of it. Must
 * not be called by a thread that has the tree locked. */
int wdb_txnmgr_checkpoint(wdb_txnmgr *m);

/* A transaction belongs to one thread at a time. */
int wdb_txn_begin(wdb_txnmgr *m, wdb_txn **out);

/* Both end t in every case. If commit fails, it is unknown whether the
 * transaction will be there after reopening. */
int  wdb_txn_commit(wdb_txn *t);
void wdb_txn_abort(wdb_txn *t);

wdb_txnmgr *wdb_txn_manager(const wdb_txn *t);

/* With for_update, takes the locks that writing key would. */
int wdb_txn_get(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen, void *val, size_t cap,
                size_t *vlen, int for_update);
int wdb_txn_put(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen, const void *val,
                size_t vlen);
int wdb_txn_delete(wdb_txnmgr *m, wdb_txn *t, const void *key, size_t klen);

/* See wdb_bt_scan. Only committed data is returned, besides t's own changes.
 * Close the cursor before ending t. */
int  wdb_txn_scan(wdb_txnmgr *m, wdb_txn *t, const void *lo, size_t lolen, const void *hi,
                  size_t hilen, wdb_txn_cursor **out);
int  wdb_txn_cursor_next(wdb_txn_cursor *c, const void **key, size_t *klen, const void **val,
                         size_t *vlen);
void wdb_txn_cursor_close(wdb_txn_cursor *c);

/* Transactions committed so far that changed something. */
uint64_t wdb_txnmgr_commits(wdb_txnmgr *m);
uint64_t wdb_txnmgr_checkpoints(wdb_txnmgr *m);

#endif
