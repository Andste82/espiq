/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Minimal test harness: CHECK records a failure and continues; each test binary returns non-zero on any failure. */
#ifndef ESPIQ_TEST_H
#define ESPIQ_TEST_H

#include <stdio.h>
#include <stdlib.h>

static int test_failures;
static int test_checks;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        test_checks++;                                                                    \
        if (!(cond)) {                                                                    \
            test_failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                    \
    do {                                                                                  \
        long long _a = (long long)(a), _b = (long long)(b);                               \
        test_checks++;                                                                    \
        if (_a != _b) {                                                                   \
            test_failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__,   \
                    __LINE__, #a, _a, #b, _b);                                            \
        }                                                                                 \
    } while (0)

#define RUN(fn)                                                                           \
    do {                                                                                  \
        int _f = test_failures;                                                           \
        fn();                                                                             \
        printf("%-40s %s\n", #fn, test_failures == _f ? "ok" : "FAILED");                 \
    } while (0)

static inline int test_summary(void)
{
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}

#endif
