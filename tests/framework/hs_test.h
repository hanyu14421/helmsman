/*
 * Test framework.
 *
 * Requirements, from the same rule that governs production code:
 *   - A test that asserts nothing is a failure, not a pass.
 *   - A failing check reports file, line, expression and both values.
 *   - Tests are selected by name so a single case can be run in isolation.
 *   - Skipping is explicit and visible in the output, and a skip never hides a
 *     check that already failed: the case still fails, and the reason it asked
 *     to skip is printed with the failure.
 *
 * Every test binary is: this framework + the module under test + one file
 * listing its cases.
 */
#ifndef HELMSMAN_TEST_FRAMEWORK_H
#define HELMSMAN_TEST_FRAMEWORK_H

#include "helmsman/compat.h"

#include <stdbool.h>
#include <string.h>

struct hs_test_case {
    const char *name;
    void (*fn)(void);
};

/* Returns 0 when every selected case passed. */
int hs_test_run(const struct hs_test_case *cases, size_t ncases,
                int argc, char **argv);

/* Checks that failed since the process started. A test that drives its own
 * loop -- one that has to create and tear down a directory per case -- ends
 * with this, so its result still reaches the exit status. */
int hs_test_failures(void);

/* Called by the macros below; not interesting to test authors. */
void hs_test_expect(bool ok, const char *file, int line, const char *expr);
void hs_test_expect_msg(bool ok, const char *file, int line, const char *expr,
                        const char *fmt, ...) HS_PRINTF(5, 6);
void hs_test_expect_i64(bool ok, const char *file, int line, const char *expr,
                        long long actual, long long expected);
void hs_test_expect_u64(bool ok, const char *file, int line, const char *expr,
                        unsigned long long actual, unsigned long long expected);
void hs_test_expect_str(bool ok, const char *file, int line, const char *expr,
                        const char *actual, const char *expected);
void hs_test_expect_ptr(bool ok, const char *file, int line, const char *expr,
                        const void *actual, const void *expected);
void hs_test_skip(const char *file, int line, const char *reason);

/*
 * Every macro below evaluates each argument exactly once. Expression
 * arguments are often calls with side effects (hs_loop_timer_add, a probe
 * that counts), and a macro that evaluated them twice would test something
 * nobody wrote.
 */
#define HS_CHECK(cond)                                                       \
    do {                                                                     \
        bool hs_ok_ = (cond) ? true : false;                                 \
        hs_test_expect(hs_ok_, __FILE__, __LINE__, #cond);                   \
    } while (0)

#define HS_CHECK_MSG(cond, ...)                                              \
    do {                                                                     \
        bool hs_ok_ = (cond) ? true : false;                                 \
        hs_test_expect_msg(hs_ok_, __FILE__, __LINE__, #cond, __VA_ARGS__);  \
    } while (0)

/* Fatal: leaves the test case immediately when the condition fails. */
#define HS_REQUIRE(cond)                                                     \
    do {                                                                     \
        bool hs_ok_ = (cond) ? true : false;                                 \
        hs_test_expect(hs_ok_, __FILE__, __LINE__, #cond);                   \
        if (!hs_ok_)                                                         \
            return;                                                          \
    } while (0)

#define HS_SKIP(...)                                                         \
    do {                                                                     \
        hs_test_skip(__FILE__, __LINE__, __VA_ARGS__);                       \
        return;                                                              \
    } while (0)

#define HS_EQ_I64(actual, expected)                                          \
    do {                                                                     \
        long long hs_a_ = (long long)(actual);                               \
        long long hs_e_ = (long long)(expected);                             \
        hs_test_expect_i64(hs_a_ == hs_e_, __FILE__, __LINE__,               \
                           #actual " == " #expected, hs_a_, hs_e_);          \
    } while (0)

#define HS_EQ_U64(actual, expected)                                          \
    do {                                                                     \
        unsigned long long hs_a_ = (unsigned long long)(actual);             \
        unsigned long long hs_e_ = (unsigned long long)(expected);           \
        hs_test_expect_u64(hs_a_ == hs_e_, __FILE__, __LINE__,               \
                           #actual " == " #expected, hs_a_, hs_e_);          \
    } while (0)

#define HS_EQ_ERR(rc, expected_errno)                                        \
    do {                                                                     \
        long long hs_a_ = (long long)(rc);                                   \
        long long hs_e_ = -(long long)(expected_errno);                      \
        hs_test_expect_i64(hs_a_ == hs_e_, __FILE__, __LINE__,               \
                           #rc " == -" #expected_errno, hs_a_, hs_e_);       \
    } while (0)

#define HS_EQ_STR(actual, expected)                                          \
    do {                                                                     \
        const char *hs_a_ = (actual);                                        \
        const char *hs_e_ = (expected);                                      \
        bool hs_ok_ = (hs_a_ == hs_e_) ||                                    \
                      (hs_a_ != NULL && hs_e_ != NULL &&                     \
                       strcmp(hs_a_, hs_e_) == 0);                           \
        hs_test_expect_str(hs_ok_, __FILE__, __LINE__,                       \
                           #actual " == " #expected, hs_a_, hs_e_);          \
    } while (0)

#define HS_EQ_PTR(actual, expected)                                          \
    do {                                                                     \
        const void *hs_a_ = (const void *)(actual);                          \
        const void *hs_e_ = (const void *)(expected);                        \
        hs_test_expect_ptr(hs_a_ == hs_e_, __FILE__, __LINE__,               \
                           #actual " == " #expected, hs_a_, hs_e_);          \
    } while (0)

#define HS_NOT_NULL(p) HS_CHECK((p) != NULL)
#define HS_NULL(p)     HS_CHECK((p) == NULL)

#define HS_STR_CONTAINS(haystack, needle)                                    \
    do {                                                                     \
        const char *hs_h_ = (haystack);                                      \
        const char *hs_n_ = (needle);                                        \
        hs_test_expect_msg(hs_h_ != NULL && strstr(hs_h_, hs_n_) != NULL,     \
                           __FILE__, __LINE__,                               \
                           #haystack " contains " #needle,                   \
                           "haystack: \"%s\"",                               \
                           hs_h_ ? hs_h_ : "(null)");                        \
    } while (0)

#define HS_STR_LACKS(haystack, needle)                                       \
    do {                                                                     \
        const char *hs_h_ = (haystack);                                      \
        const char *hs_n_ = (needle);                                        \
        hs_test_expect_msg(hs_h_ != NULL && strstr(hs_h_, hs_n_) == NULL,     \
                           __FILE__, __LINE__,                               \
                           #haystack " lacks " #needle,                      \
                           "haystack: \"%s\"",                               \
                           hs_h_ ? hs_h_ : "(null)");                        \
    } while (0)

#endif /* HELMSMAN_TEST_FRAMEWORK_H */
