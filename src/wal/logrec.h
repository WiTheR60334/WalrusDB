/* Log records: what one looks like in the log files, and how to build and read
 * one. Pure functions over bytes; no I/O.
 *
 *   offset size field
 *        0    8 lsn            the record's own position in the log
 *        8    8 prev_lsn       previous record of the same transaction, 0 if none
 *       16    8 undo_next_lsn  CLR: next record still to undo, 0 if none
 *       24    8 txn_id
 *       32    4 length         of the whole record, checksum included
 *       36    4 page_id        UPDATE and CLR: the page changed; 0 is the header
 *       40    1 type
 *       41    1 reserved
 *       42    2 ranges         UPDATE and CLR: number of byte ranges
 *       44      ranges         see below
 *    end-4    4 crc32          of everything before it
 *
 * A range is offset (2), length (2), then in an UPDATE the bytes before and
 * after the change, and in a CLR only the bytes after it. One record covers one
 * page change, which touches several places on the page: a B+tree insert
 * changes the page header, the slot array and the cell area.
 *
 * A checkpoint is a CHECKPOINT_BEGIN, then the tables, then a CHECKPOINT_END. In
 * a table record "ranges" counts entries instead: txn_id (8), last LSN (8) for
 * each transaction with changes, and page (4), LSN (8) for each page that may be
 * newer in memory than on disk, with the first change that may be missing there.
 *
 * The page's own id, page_lsn and checksum are never in a range. Whoever
 * applies a record sets page_lsn to the record's LSN.
 */
#ifndef WALRUS_LOGREC_H
#define WALRUS_LOGREC_H

#include <stddef.h>
#include <stdint.h>

#include "../storage/page.h"

typedef enum {
    WDB_LOG_BEGIN = 1,
    WDB_LOG_UPDATE = 2, /* one page change */
    WDB_LOG_COMMIT = 3, /* the transaction is committed once this is durable */
    WDB_LOG_ABORT = 4,  /* the transaction started to roll back */
    WDB_LOG_CLR = 5,    /* compensation: one UPDATE has been undone */
    WDB_LOG_END = 6,    /* the rollback is complete */
    WDB_LOG_CHECKPOINT_BEGIN = 7,
    WDB_LOG_CHECKPOINT_END = 8,
    WDB_LOG_CHECKPOINT_TXNS = 9,
    WDB_LOG_CHECKPOINT_PAGES = 10,
} wdb_logrec_type;

#define WDB_LOGREC_HEADER 44
#define WDB_LOGREC_MIN (WDB_LOGREC_HEADER + 4)

/* Two changed bytes closer together than this share a range. It bounds the
 * number of ranges, and so the size of a record. */
#define WDB_LOGREC_GAP 8
#define WDB_LOGREC_MAX_RANGES (WDB_PAGE_SIZE / (WDB_LOGREC_GAP + 1) + 2)
#define WDB_LOGREC_MAX (WDB_LOGREC_MIN + 2 * WDB_PAGE_SIZE + 4 * WDB_LOGREC_MAX_RANGES)

typedef struct {
    uint64_t lsn, prev_lsn, undo_next_lsn, txn_id;
    uint32_t length;
    wdb_pgno page;
    uint8_t type;
    uint16_t nranges;
    const unsigned char *ranges; /* encoded */
    size_t ranges_len;
} wdb_logrec;

typedef struct {
    unsigned off, len;
    const unsigned char *before; /* NULL in a CLR */
    const unsigned char *after;
} wdb_logrange;

/* Encode the difference between two images of a page into out, which needs
 * WDB_LOGREC_MAX bytes, and point rec->ranges at it. With whole = 1 every byte
 * is included even if it did not change, so that the record alone is enough to
 * rebuild the page. */
void wdb_logrec_diff(wdb_logrec *rec, const unsigned char *before, const unsigned char *after,
                     int whole, unsigned char *out);

/* Make clr the record that undoes upd: the same ranges, writing upd's before
 * bytes. out needs WDB_LOGREC_MAX bytes. The caller sets clr's prev_lsn. */
void wdb_logrec_compensate(const wdb_logrec *upd, wdb_logrec *clr, unsigned char *out);

/* Step through the ranges: start with *pos = 0. Returns 0 after the last. */
int wdb_logrec_next(const wdb_logrec *rec, size_t *pos, wdb_logrange *out);

/* Does the record cover every byte of its page, so that applying it does not
 * need the old contents? */
int wdb_logrec_is_whole(const wdb_logrec *rec);

/* Table entries of a checkpoint. A record holds up to WDB_LOGREC_TABLE_MAX. */
#define WDB_LOGREC_TXN_ENTRY 16
#define WDB_LOGREC_PAGE_ENTRY 12
#define WDB_LOGREC_TABLE_MAX (2 * WDB_PAGE_SIZE / WDB_LOGREC_TXN_ENTRY)

static inline size_t wdb_logrec_size(const wdb_logrec *rec) {
    return WDB_LOGREC_MIN + rec->ranges_len;
}

/* Write the record to buf (wdb_logrec_size bytes), checksum included. */
void wdb_logrec_encode(const wdb_logrec *rec, unsigned char *buf);

/* Read the record that should be at lsn from the avail bytes at buf. Returns 0,
 * or -1 if there is no whole, undamaged record there. rec->ranges points into
 * buf. */
int wdb_logrec_decode(const unsigned char *buf, size_t avail, uint64_t lsn, wdb_logrec *rec);

#endif
