#include "logrec.h"

#include <string.h>

#include "../storage/crc32.h"

/* ---------- building ranges ---------- */

static size_t put_range(unsigned char *out, const unsigned char *before,
                        const unsigned char *after, unsigned off, unsigned len) {
    wdb_put16(out, 0, (uint16_t)off);
    wdb_put16(out, 2, (uint16_t)len);
    memcpy(out + 4, before + off, len);
    memcpy(out + 4 + len, after + off, len);
    return 4 + 2 * (size_t)len;
}

/* Bytes that belong to the disk manager or to whoever applies the record. The
 * file header has no such fields at these offsets, but has its own. */
static int is_stamp(wdb_pgno page, unsigned i) {
    if (page == 0)
        return (i >= WDB_HDR_CHECKSUM && i < WDB_HDR_CHECKSUM + 4) ||
               (i >= WDB_HDR_LSN && i < WDB_HDR_LSN + 8);
    return i < WDB_PG_ID + 4 || (i >= WDB_PG_LSN && i < WDB_PG_CHECKSUM + 4);
}

#define NO_STAMP_FROM 64

static int has_zero_byte(uint64_t v) {
    return ((v - 0x0101010101010101u) & ~v & 0x8080808080808080u) != 0;
}

/* The two pages' next 8 bytes, 0 where they are equal. */
static uint64_t differing(const unsigned char *before, const unsigned char *after, unsigned i) {
    uint64_t b, a;
    memcpy(&b, before + i, 8);
    memcpy(&a, after + i, 8);
    return b ^ a;
}

/* Skip equal bytes from i on, many at a time, but maybe not the last few. */
static unsigned skip_equal(const unsigned char *before, const unsigned char *after, unsigned i) {
    while (i + 128 <= WDB_PAGE_SIZE && memcmp(before + i, after + i, 128) == 0) i += 128;
    while (i + 8 <= WDB_PAGE_SIZE && !differing(before, after, i)) i += 8;
    return i;
}

void wdb_logrec_diff(wdb_logrec *rec, const unsigned char *before, const unsigned char *after,
                     int whole, unsigned char *out) {
    size_t n = 0;
    unsigned ranges = 0, i = 0;
    for (;;) {
        if (!whole) i = skip_equal(before, after, i);
        if (i >= WDB_PAGE_SIZE) break;
        if (is_stamp(rec->page, i) || (!whole && before[i] == after[i])) {
            i++;
            continue;
        }
        unsigned start = i, last = i; /* last byte known to belong to the range */
        for (i++; i < WDB_PAGE_SIZE && i - last <= WDB_LOGREC_GAP && !is_stamp(rec->page, i); i++) {
            /* past the stamps, eight at a time if all eight belong to it */
            for (; i >= NO_STAMP_FROM && i + 8 <= WDB_PAGE_SIZE &&
                   (whole || !has_zero_byte(differing(before, after, i))); i += 8)
                last = i + 7;
            if (i == WDB_PAGE_SIZE) break;
            if (whole || before[i] != after[i]) last = i;
        }
        n += put_range(out + n, before, after, start, last - start + 1);
        ranges++;
        i = last + 1;
    }
    rec->nranges = (uint16_t)ranges;
    rec->ranges = out;
    rec->ranges_len = n;
}

void wdb_logrec_compensate(const wdb_logrec *upd, wdb_logrec *clr, unsigned char *out) {
    *clr = (wdb_logrec){
        .undo_next_lsn = upd->prev_lsn,
        .txn_id = upd->txn_id,
        .page = upd->page,
        .type = WDB_LOG_CLR,
        .nranges = upd->nranges,
        .ranges = out,
    };
    wdb_logrange r;
    for (size_t pos = 0; wdb_logrec_next(upd, &pos, &r);) {
        unsigned char *p = out + clr->ranges_len;
        wdb_put16(p, 0, (uint16_t)r.off);
        wdb_put16(p, 2, (uint16_t)r.len);
        memcpy(p + 4, r.before, r.len);
        clr->ranges_len += 4 + r.len;
    }
}

/* ---------- reading ranges ---------- */

/* The range at pos, or NULL if it does not fit in the record or the page. */
static const unsigned char *range_at(const wdb_logrec *rec, size_t pos, wdb_logrange *r,
                                     size_t *size) {
    if (rec->ranges_len - pos < 4) return NULL;
    const unsigned char *p = rec->ranges + pos;
    unsigned copies = rec->type == WDB_LOG_UPDATE ? 2 : 1;
    r->off = wdb_get16(p, 0);
    r->len = wdb_get16(p, 2);
    *size = 4 + (size_t)copies * r->len;
    if (r->off + r->len > WDB_PAGE_SIZE || rec->ranges_len - pos < *size) return NULL;
    r->before = copies == 2 ? p + 4 : NULL;
    r->after = p + 4 + (copies == 2 ? r->len : 0);
    return p;
}

int wdb_logrec_next(const wdb_logrec *rec, size_t *pos, wdb_logrange *out) {
    size_t size;
    if (*pos >= rec->ranges_len || !range_at(rec, *pos, out, &size)) return 0;
    *pos += size;
    return 1;
}

int wdb_logrec_is_whole(const wdb_logrec *rec) {
    wdb_logrange r;
    unsigned covered = 0;
    if (rec->page == 0) return 0;
    for (size_t pos = 0; wdb_logrec_next(rec, &pos, &r);) covered += r.len;
    return covered == WDB_PAGE_SIZE - 16; /* all but id, LSN and checksum */
}

/* ---------- whole records ---------- */

/* Does the variable part make sense for this type? */
static int body_ok(const wdb_logrec *rec) {
    size_t pos = 0;
    unsigned n = 0;
    wdb_logrange r;
    switch (rec->type) {
    case WDB_LOG_UPDATE:
    case WDB_LOG_CLR:
        while (wdb_logrec_next(rec, &pos, &r)) n++;
        return pos == rec->ranges_len && n == rec->nranges;
    case WDB_LOG_CHECKPOINT_TXNS:
        return rec->ranges_len == (size_t)rec->nranges * WDB_LOGREC_TXN_ENTRY;
    case WDB_LOG_CHECKPOINT_PAGES:
        return rec->ranges_len == (size_t)rec->nranges * WDB_LOGREC_PAGE_ENTRY;
    default:
        return rec->type >= WDB_LOG_BEGIN && rec->type <= WDB_LOG_CHECKPOINT_PAGES &&
               rec->ranges_len == 0;
    }
}

void wdb_logrec_encode(const wdb_logrec *rec, unsigned char *buf) {
    size_t size = wdb_logrec_size(rec);
    wdb_put64(buf, 0, rec->lsn);
    wdb_put64(buf, 8, rec->prev_lsn);
    wdb_put64(buf, 16, rec->undo_next_lsn);
    wdb_put64(buf, 24, rec->txn_id);
    wdb_put32(buf, 32, (uint32_t)size);
    wdb_put32(buf, 36, rec->page);
    buf[40] = rec->type;
    buf[41] = 0;
    wdb_put16(buf, 42, rec->nranges);
    if (rec->ranges_len) memcpy(buf + WDB_LOGREC_HEADER, rec->ranges, rec->ranges_len);
    wdb_put32(buf, (unsigned)size - 4, wdb_crc32(buf, size - 4));
}

int wdb_logrec_decode(const unsigned char *buf, size_t avail, uint64_t lsn, wdb_logrec *rec) {
    if (avail < WDB_LOGREC_MIN) return -1;
    uint32_t length = wdb_get32(buf, 32);
    /* The LSN check rejects bytes left over from an older log. */
    if (wdb_get64(buf, 0) != lsn || length < WDB_LOGREC_MIN || length > WDB_LOGREC_MAX ||
        length > avail || wdb_get32(buf, length - 4) != wdb_crc32(buf, length - 4))
        return -1;
    *rec = (wdb_logrec){
        .lsn = lsn,
        .prev_lsn = wdb_get64(buf, 8),
        .undo_next_lsn = wdb_get64(buf, 16),
        .txn_id = wdb_get64(buf, 24),
        .length = length,
        .page = wdb_get32(buf, 36),
        .type = buf[40],
        .nranges = wdb_get16(buf, 42),
        .ranges = buf + WDB_LOGREC_HEADER,
        .ranges_len = length - WDB_LOGREC_MIN,
    };
    /* The checksum matched, so this only fails on a record written wrongly. */
    return body_ok(rec) ? 0 : -1;
}
