/* Formatting shared by the command-line tools. */
#ifndef WALRUS_TOOLS_FMT_H
#define WALRUS_TOOLS_FMT_H

#include <stdint.h>
#include <stdio.h>
#include <walrus.h>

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

/* Say what opening the database had to recover. */
static inline void print_recovery(FILE *out, const wdb_stats *s) {
    fprintf(out, "recovered after a crash: %.1f KB of log | %s change%s repeated | "
                 "%s unfinished transaction%s rolled back | %.1f ms\n",
            (double)s->recovered_bytes / 1024, COMMAS(s->recovered_changes),
            s->recovered_changes == 1 ? "" : "s", COMMAS(s->rolled_back),
            s->rolled_back == 1 ? "" : "s", s->recovery_ms);
}

#endif
