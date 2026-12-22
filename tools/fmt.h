/* Formatting shared by the command-line tools. */
#ifndef WALRUS_TOOLS_FMT_H
#define WALRUS_TOOLS_FMT_H

#include <stdint.h>
#include <stdio.h>

/* 1234567 -> "1,234,567". Returns buf, which must hold 27 bytes. */
static inline const char *commas(uint64_t n, char buf[27]) {
    char digits[21];
    int len = snprintf(digits, sizeof(digits), "%llu", (unsigned long long)n);
    char *p = buf;
    for (int i = 0; i < len; i++) {
        if (i && (len - i) % 3 == 0) *p++ = ',';
        *p++ = digits[i];
    }
    *p = '\0';
    return buf;
}
#define COMMAS(n) commas((n), (char[27]){ 0 })

#endif
