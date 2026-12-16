#include "hs_test.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int current_failures;
static int current_checks;
static bool current_skipped;
static const char *current_skip_reason;
static const char *current_name;

/* printf-style forwarder for vfprintf: the attribute is what lets both GCC and
 * Clang accept a non-literal format that the caller did check. */
static void emit(const char *fmt, va_list ap) HS_PRINTF(1, 0);

static void emit(const char *fmt, va_list ap)
{
    (void)fprintf(stderr, "    ");
    (void)vfprintf(stderr, fmt, ap);
    (void)fputc('\n', stderr);
}

static void count_check(bool ok)
{
    current_checks++;
    if (!ok)
        current_failures++;
}

void hs_test_expect(bool ok, const char *file, int line, const char *expr)
{
    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr, "    FAIL %s:%d: %s\n", file, line, expr);
}

void hs_test_expect_msg(bool ok, const char *file, int line, const char *expr,
                        const char *fmt, ...)
{
    va_list ap;

    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr, "    FAIL %s:%d: %s\n", file, line, expr);
    va_start(ap, fmt);
    emit(fmt, ap);
    va_end(ap);
}

void hs_test_expect_i64(bool ok, const char *file, int line, const char *expr,
                        long long actual, long long expected)
{
    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr,
                  "    FAIL %s:%d: %s (actual %lld, expected %lld)\n",
                  file, line, expr, actual, expected);
}

void hs_test_expect_u64(bool ok, const char *file, int line, const char *expr,
                        unsigned long long actual, unsigned long long expected)
{
    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr,
                  "    FAIL %s:%d: %s (actual %llu, expected %llu)\n",
                  file, line, expr, actual, expected);
}

void hs_test_expect_str(bool ok, const char *file, int line, const char *expr,
                        const char *actual, const char *expected)
{
    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr,
                  "    FAIL %s:%d: %s\n      actual:   \"%s\"\n"
                  "      expected: \"%s\"\n",
                  file, line, expr, actual ? actual : "(null)",
                  expected ? expected : "(null)");
}

void hs_test_expect_ptr(bool ok, const char *file, int line, const char *expr,
                        const void *actual, const void *expected)
{
    count_check(ok);
    if (ok)
        return;
    (void)fprintf(stderr, "    FAIL %s:%d: %s (actual %p, expected %p)\n",
                  file, line, expr, actual, expected);
}

void hs_test_skip(const char *file, int line, const char *reason)
{
    current_skipped = true;
    current_skip_reason = reason;
    (void)file;
    (void)line;
}

static bool name_matches(const char *name, int argc, char **argv)
{
    int i;

    if (argc <= 1)
        return true;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--list") == 0)
            continue;
        if (strstr(name, argv[i]) != NULL)
            return true;
    }
    return false;
}

int hs_test_failures(void)
{
    return current_failures;
}

int hs_test_run(const struct hs_test_case *cases, size_t ncases,
                int argc, char **argv)
{
    size_t i;
    int failed_cases = 0;
    int ran = 0;
    bool list_only = false;
    int a;

    for (a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--list") == 0)
            list_only = true;
    }

    if (list_only) {
        for (i = 0; i < ncases; i++)
            (void)printf("%s\n", cases[i].name);
        return 0;
    }

    if (ncases == 0) {
        (void)fprintf(stderr, "no test cases registered\n");
        return 1;
    }

    for (i = 0; i < ncases; i++) {
        if (!name_matches(cases[i].name, argc, argv))
            continue;

        current_name = cases[i].name;
        current_failures = 0;
        current_checks = 0;
        current_skipped = false;
        current_skip_reason = NULL;
        ran++;

        cases[i].fn();

        /* A skip is a statement about the environment, and it cannot outrank a
         * check that already failed. Checking it first is how a case that
         * asserted something and then asked to skip -- which is what any test
         * does when it discovers too late that it cannot run -- reported SKIP,
         * dropped the failure, and exited zero. */
        if (current_failures > 0) {
            if (current_skipped)
                (void)printf("FAIL %s (%d of %d checks failed, then the case "
                             "asked to skip: %s)\n",
                             current_name, current_failures, current_checks,
                             current_skip_reason ? current_skip_reason : "");
            else
                (void)printf("FAIL %s (%d of %d checks failed)\n",
                             current_name, current_failures, current_checks);
            failed_cases++;
            continue;
        }
        if (current_skipped) {
            (void)printf("SKIP %s: %s\n", current_name,
                         current_skip_reason ? current_skip_reason : "");
            continue;
        }
        if (current_checks == 0) {
            /* A test that asserts nothing proves nothing. */
            (void)printf("FAIL %s (no assertions)\n", current_name);
            failed_cases++;
            continue;
        }
        (void)printf("PASS %s (%d checks)\n", current_name, current_checks);
    }

    if (ran == 0) {
        (void)fprintf(stderr, "no test case matched the filter\n");
        return 1;
    }
    if (failed_cases > 0) {
        (void)printf("%d of %d cases failed\n", failed_cases, ran);
        return 1;
    }
    (void)printf("%d cases passed\n", ran);
    return 0;
}
