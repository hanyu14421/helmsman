/* String helpers: the trimming and copying rules everything else relies on. */
#include "helmsman/compat.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_duplicate(void)
{
    char *p = hs_strndup("abcdef", 3);
    char *q;

    HS_REQUIRE(p != NULL);
    HS_EQ_STR(p, "abc");
    free(p);

    /* The length is a limit, not a promise: a NUL stops the copy. */
    p = hs_strndup("ab\0cd", 5);
    HS_REQUIRE(p != NULL);
    HS_EQ_U64(strlen(p), 2);
    free(p);

    q = hs_strdup("hello");
    HS_REQUIRE(q != NULL);
    HS_EQ_STR(q, "hello");
    free(q);

    HS_EQ_PTR(hs_strdup(NULL), NULL);
}

static void test_trim(void)
{
    char buf[32];
    char *start;

    (void)snprintf(buf, sizeof(buf), "  \t value \r\n");
    start = hs_str_ltrim(buf);
    hs_str_rtrim(start);
    HS_EQ_STR(start, "value");

    (void)snprintf(buf, sizeof(buf), "   ");
    start = hs_str_ltrim(buf);
    hs_str_rtrim(start);
    HS_EQ_STR(start, "");
}

static void test_vec(void)
{
    struct hs_strvec vec = { 0 };
    char text[16];
    size_t i;

    for (i = 0; i < 20; i++) {
        (void)snprintf(text, sizeof(text), "item%zu", i);
        HS_EQ_I64(hs_strvec_push_dup(&vec, text), 0);
    }
    HS_EQ_U64(vec.len, 20);
    HS_EQ_STR(vec.items[0], "item0");
    HS_EQ_STR(vec.items[19], "item19");

    hs_strvec_clear(&vec);
    HS_EQ_U64(vec.len, 0);
    HS_EQ_PTR(vec.items, NULL);
    /* Clearing twice is allowed: teardown paths must not have to track state. */
    hs_strvec_clear(&vec);
    hs_strvec_clear(NULL);
}

static void test_relpath(void)
{
    static const char *const good[] = {
        "app", "app/cache", "app.1", ".hidden", "a-b_c", "x/y/z",
    };
    static const char *const bad[] = {
        "", "/abs", ".", "..", "a/.", "a/..", "a//b", "a/", "./a",
        "a:b", "a\nb", "a\tb",
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(good); i++)
        HS_CHECK_MSG(hs_relpath_ok(good[i]), "should accept '%s'", good[i]);
    for (i = 0; i < HS_ARRAY_LEN(bad); i++)
        HS_CHECK_MSG(!hs_relpath_ok(bad[i]), "should refuse '%s'", bad[i]);
    HS_CHECK(!hs_relpath_ok(NULL));
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "duplicate", test_duplicate },
        { "trim", test_trim },
        { "vec", test_vec },
        { "relpath", test_relpath },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
