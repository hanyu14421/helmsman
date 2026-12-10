#include "helmsman/compat.h"
#include "helmsman/strerror.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>

static void test_known_error(void)
{
    char buf[128];
    const char *msg = hs_strerror(ENOENT, buf, sizeof(buf));

    HS_EQ_PTR(msg, buf);
    HS_CHECK(strlen(buf) > 0);
    HS_CHECK(strstr(buf, "No such file") != NULL || strstr(buf, "not found") != NULL);
}

static void test_truncation_stays_terminated(void)
{
    char big[128];
    char small[4];
    const char *msg;

    (void)hs_strerror(ENOENT, big, sizeof(big));
    HS_CHECK(strlen(big) > 3);

    msg = hs_strerror(ENOENT, small, sizeof(small));
    HS_EQ_PTR(msg, small);
    HS_EQ_U64(strlen(small), 3);
    HS_CHECK(memcmp(small, big, 3) == 0);
}

static void test_capacity_one_is_empty(void)
{
    char buf[1] = { 'x' };

    HS_EQ_PTR(hs_strerror(ENOENT, buf, 1), buf);
    HS_EQ_STR(buf, "");
}

static void test_null_buffer(void)
{
    HS_EQ_STR(hs_strerror(ENOENT, NULL, 10), "");
    HS_EQ_STR(hs_strerror(ENOENT, (char[8]){ 0 }, 0), "");
}

static void test_unknown_error_is_still_text(void)
{
    char buf[128];

    (void)hs_strerror(9999, buf, sizeof(buf));
    HS_CHECK(strlen(buf) > 0);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "known_error", test_known_error },
        { "truncation_stays_terminated", test_truncation_stays_terminated },
        { "capacity_one_is_empty", test_capacity_one_is_empty },
        { "null_buffer", test_null_buffer },
        { "unknown_error_is_still_text", test_unknown_error_is_still_text },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
