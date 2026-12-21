/* Tiny test helpers: no framework, just counters and a summary line. */
#ifndef WALRUS_CHECK_H
#define WALRUS_CHECK_H

#include <stdio.h>
#include <stdlib.h>

static int check_failures;
static int check_count;

#define CHECK(cond)                                                              \
    do {                                                                         \
        check_count++;                                                           \
        if (!(cond)) {                                                           \
            check_failures++;                                                    \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                        \
    } while (0)

#define RUN(test_fn)                                                             \
    do {                                                                         \
        int before = check_failures;                                             \
        test_fn();                                                               \
        printf("%s %s\n", check_failures == before ? "PASS" : "FAIL", #test_fn); \
    } while (0)

#define CHECK_SUMMARY(suite)                                                     \
    (printf("%s: %d checks, %d failed\n", suite, check_count, check_failures),   \
     check_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE)

#endif
