/* Splitting ExecStart into argv: what is accepted, and what is refused. */
#include "helmsman/compat.h"
#include "helmsman/proc.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>

static int split(const char *command, char *buf, size_t cap,
                 const char *argv[], size_t max)
{
    return hs_proc_split(command, buf, cap, argv, max);
}

static void test_basic(void)
{
    char buf[128];
    const char *argv[8];

    HS_EQ_I64(split("/bin/echo hello world", buf, sizeof(buf), argv, 8), 3);
    HS_EQ_STR(argv[0], "/bin/echo");
    HS_EQ_STR(argv[1], "hello");
    HS_EQ_STR(argv[2], "world");
    HS_EQ_PTR(argv[3], NULL);
}

static void test_whitespace_runs(void)
{
    char buf[128];
    const char *argv[8];

    HS_EQ_I64(split("  /bin/true\t\t--flag   ", buf, sizeof(buf), argv, 8), 2);
    HS_EQ_STR(argv[0], "/bin/true");
    HS_EQ_STR(argv[1], "--flag");
}

static void test_refusals(void)
{
    char buf[64];
    const char *argv[4];

    HS_EQ_I64(split("", buf, sizeof(buf), argv, 4), -EINVAL);
    HS_EQ_I64(split("   ", buf, sizeof(buf), argv, 4), -EINVAL);
    /* One more argument than room for, counting the NULL. */
    HS_EQ_I64(split("a b c d", buf, sizeof(buf), argv, 3), -EINVAL);
    /* Command longer than the caller's buffer. */
    {
        char small[8];
        HS_EQ_I64(split("/bin/echo x", small, sizeof(small), argv, 4), -EINVAL);
    }
}

static void test_quotes_are_literal(void)
{
    char buf[64];
    const char *argv[8];

    /* The loader refuses quotes; should one arrive anyway, splitting must not
     * pretend to understand them. */
    HS_EQ_I64(split("/bin/echo \"a b\"", buf, sizeof(buf), argv, 8), 3);
    HS_EQ_STR(argv[1], "\"a");
    HS_EQ_STR(argv[2], "b\"");
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "basic", test_basic },
        { "whitespace-runs", test_whitespace_runs },
        { "refusals", test_refusals },
        { "quotes-are-literal", test_quotes_are_literal },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
