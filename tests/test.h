/* Minimal test harness: no dependency, no framework, no magic. */
#ifndef HELMSMAN_TEST_H
#define HELMSMAN_TEST_H

#include "helmsman/compat.h"

#include <stdio.h>
#include <string.h>

static int hs_test_failures;
static int hs_test_checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        hs_test_checks++;                                                    \
        if (!(cond)) {                                                       \
            hs_test_failures++;                                              \
            (void)fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,    \
                          #cond);                                            \
        }                                                                    \
    } while (0)

#define CHECK_MSG(cond, ...)                                                 \
    do {                                                                     \
        hs_test_checks++;                                                    \
        if (!(cond)) {                                                       \
            hs_test_failures++;                                              \
            (void)fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__,    \
                          #cond);                                            \
            (void)fprintf(stderr, __VA_ARGS__);                              \
            (void)fputc('\n', stderr);                                       \
        }                                                                    \
    } while (0)

#define CHECK_STR_CONTAINS(haystack, needle)                                 \
    CHECK_MSG(strstr((haystack), (needle)) != NULL, "expected \"%s\" in \"%s\"", \
              (needle), (haystack))

#define CHECK_STR_NOT_CONTAINS(haystack, needle)                             \
    CHECK_MSG(strstr((haystack), (needle)) == NULL, "unexpected \"%s\" in \"%s\"", \
              (needle), (haystack))

#define TEST_REPORT(name)                                                    \
    do {                                                                     \
        if (hs_test_failures) {                                              \
            (void)fprintf(stderr, "%s: %d of %d checks failed\n", (name),    \
                          hs_test_failures, hs_test_checks);                 \
            return 1;                                                        \
        }                                                                    \
        (void)printf("%s: %d checks passed\n", (name), hs_test_checks);       \
        return 0;                                                            \
    } while (0)

#endif /* HELMSMAN_TEST_H */
