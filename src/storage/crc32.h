/* CRC-32 (IEEE 802.3, the zlib/PNG polynomial 0xEDB88320), used to detect
 * torn or corrupted pages and log records. */
#ifndef WALRUS_CRC32_H
#define WALRUS_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* One-shot CRC of a buffer. crc32("123456789") == 0xCBF43926. */
uint32_t wdb_crc32(const void *data, size_t len);

/* Incremental form: start with crc = 0, feed pieces in order.
 * wdb_crc32_update(wdb_crc32_update(0, a, n), b, m) == wdb_crc32(a ++ b). */
uint32_t wdb_crc32_update(uint32_t crc, const void *data, size_t len);

#endif
