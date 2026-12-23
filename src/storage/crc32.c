#include "crc32.h"

#include <pthread.h>

#if defined(__x86_64__) && defined(__GNUC__)
#define HAVE_FOLD 1
#include <immintrin.h>
#else
#define HAVE_FOLD 0
#endif

/* Every page read or written and every log record is checksummed, so speed
 * matters here. The portable way is slicing-by-8: eight 256-entry tables, built
 * once on first use. */
static uint32_t table[8][256];
static pthread_once_t once = PTHREAD_ONCE_INIT;
#if HAVE_FOLD
static int can_fold; /* the CPU has the instructions for fold() */
#endif

static void set_up(void) {
#if HAVE_FOLD
    can_fold = __builtin_cpu_supports("pclmul") && __builtin_cpu_supports("sse4.1");
#endif
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (int s = 1; s < 8; s++)
            table[s][i] = (table[s - 1][i] >> 8) ^ table[0][table[s - 1][i] & 0xFF];
}

#if HAVE_FOLD
/* The fast way on x86-64, about ten times faster: fold 64 bytes at a time with
 * carry-less multiplication. From Gopal et al., "Fast CRC Computation for Generic
 * Polynomials Using PCLMULQDQ Instruction" (Intel, 2009), whose constants for this
 * polynomial these are. len must be a multiple of 16 and at least 64. */
__attribute__((target("pclmul,sse4.1")))
static uint32_t fold(uint32_t crc, const unsigned char *p, size_t len) {
    const __m128i by64 = _mm_set_epi64x(0x1c6e41596, 0x154442bd4);
    const __m128i by16 = _mm_set_epi64x(0x0ccaa009e, 0x1751997d0);
    const __m128i by8 = _mm_set_epi64x(0, 0x163cd6124);
    const __m128i poly = _mm_set_epi64x(0x1f7011641, 0x1db710641);
    const __m128i low = _mm_setr_epi32(-1, 0, -1, 0);
    __m128i x[4], t;
    for (int i = 0; i < 4; i++) x[i] = _mm_loadu_si128((const __m128i *)(const void *)(p + 16 * i));
    x[0] = _mm_xor_si128(x[0], _mm_cvtsi32_si128((int)crc));
    for (p += 64, len -= 64; len >= 64; p += 64, len -= 64)
        for (int i = 0; i < 4; i++) {
            t = _mm_xor_si128(_mm_clmulepi64_si128(x[i], by64, 0x00),
                              _mm_clmulepi64_si128(x[i], by64, 0x11));
            x[i] = _mm_xor_si128(t, _mm_loadu_si128((const __m128i *)(const void *)(p + 16 * i)));
        }
    __m128i sum = x[0];
    for (int i = 1; i < 4; i++) {
        t = _mm_xor_si128(_mm_clmulepi64_si128(sum, by16, 0x00),
                          _mm_clmulepi64_si128(sum, by16, 0x11));
        sum = _mm_xor_si128(t, x[i]);
    }
    for (; len >= 16; p += 16, len -= 16) {
        t = _mm_xor_si128(_mm_clmulepi64_si128(sum, by16, 0x00),
                          _mm_clmulepi64_si128(sum, by16, 0x11));
        sum = _mm_xor_si128(t, _mm_loadu_si128((const __m128i *)(const void *)p));
    }
    /* 128 bits to 64, then to 32 (Barrett reduction) */
    sum = _mm_xor_si128(_mm_srli_si128(sum, 8), _mm_clmulepi64_si128(sum, by16, 0x10));
    sum = _mm_xor_si128(_mm_srli_si128(sum, 4),
                        _mm_clmulepi64_si128(_mm_and_si128(sum, low), by8, 0x00));
    t = _mm_and_si128(_mm_clmulepi64_si128(_mm_and_si128(sum, low), poly, 0x10), low);
    sum = _mm_xor_si128(sum, _mm_clmulepi64_si128(t, poly, 0x00));
    return (uint32_t)_mm_extract_epi32(sum, 1);
}
#endif

uint32_t wdb_crc32_update(uint32_t crc, const void *data, size_t len) {
    pthread_once(&once, set_up);
    const unsigned char *p = data;
    crc = ~crc;
#if HAVE_FOLD
    if (can_fold && len >= 64) {
        size_t n = len & ~(size_t)15;
        crc = fold(crc, p, n);
        p += n;
        len -= n;
    }
#endif
    while (len >= 8) {
        uint32_t lo = crc ^ ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
                             (uint32_t)p[3] << 24);
        uint32_t hi = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 |
                      (uint32_t)p[7] << 24;
        crc = table[7][lo & 0xFF] ^ table[6][(lo >> 8) & 0xFF] ^ table[5][(lo >> 16) & 0xFF] ^
              table[4][lo >> 24] ^ table[3][hi & 0xFF] ^ table[2][(hi >> 8) & 0xFF] ^
              table[1][(hi >> 16) & 0xFF] ^ table[0][hi >> 24];
        p += 8;
        len -= 8;
    }
    while (len--) crc = table[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t wdb_crc32(const void *data, size_t len) {
    return wdb_crc32_update(0, data, len);
}
