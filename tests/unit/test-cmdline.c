/* Splitting ExecStart= into argv: what is accepted, and what is refused. */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_plain_words(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("/bin/echo hello world", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 3);
    HS_EQ_STR(cmd.argv[0], "/bin/echo");
    HS_EQ_STR(cmd.argv[1], "hello");
    HS_EQ_STR(cmd.argv[2], "world");
    HS_EQ_PTR(cmd.argv[3], NULL);
    free(cmd.buf);
}

static void test_whitespace_runs(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("  /bin/true\t\t--flag   ", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 2);
    HS_EQ_STR(cmd.argv[0], "/bin/true");
    HS_EQ_STR(cmd.argv[1], "--flag");
    free(cmd.buf);
}

static void test_double_quotes_group(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("/bin/echo \"two words\" plain", &cmd, NULL, 0),
              0);
    HS_EQ_U64(cmd.argc, 3);
    HS_EQ_STR(cmd.argv[1], "two words");
    HS_EQ_STR(cmd.argv[2], "plain");
    free(cmd.buf);
}

static void test_quotes_can_start_mid_word(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("/bin/echo ab\"cd ef\"gh", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 2);
    HS_EQ_STR(cmd.argv[1], "abcd efgh");
    free(cmd.buf);
}

static void test_single_quotes_are_literal(void)
{
    struct hs_cmdline cmd;

    /* No escapes inside '...': the backslash is a character. */
    HS_EQ_ERR(hs_cmdline_split("/bin/echo 'a \"b\" \\c'", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 2);
    HS_EQ_STR(cmd.argv[1], "a \"b\" \\c");
    free(cmd.buf);
}

static void test_backslash_escapes(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("/bin/echo a\\ b", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 2);
    HS_EQ_STR(cmd.argv[1], "a b");
    free(cmd.buf);

    HS_EQ_ERR(hs_cmdline_split("/bin/echo \"a \\\"b\\\"\"", &cmd, NULL, 0), 0);
    HS_EQ_STR(cmd.argv[1], "a \"b\"");
    free(cmd.buf);
}

static void test_unknown_escape_keeps_the_backslash(void)
{
    struct hs_cmdline cmd;

    /* We do not invent C escapes: "\n" stays two characters. */
    HS_EQ_ERR(hs_cmdline_split("/bin/echo \\n", &cmd, NULL, 0), 0);
    HS_EQ_STR(cmd.argv[1], "\\n");
    free(cmd.buf);
}

static void test_empty_argument_is_kept(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("/bin/echo \"\" x", &cmd, NULL, 0), 0);
    HS_EQ_U64(cmd.argc, 3);
    HS_EQ_STR(cmd.argv[1], "");
    HS_EQ_STR(cmd.argv[2], "x");
    free(cmd.buf);
}

static void test_unterminated_quote_is_refused(void)
{
    struct hs_cmdline cmd;
    char why[96];

    HS_EQ_ERR(hs_cmdline_split("/bin/echo \"open", &cmd, why, sizeof(why)),
              EINVAL);
    HS_CHECK(strstr(why, "ends inside") != NULL);
    HS_CHECK(cmd.buf == NULL);

    HS_EQ_ERR(hs_cmdline_split("/bin/echo 'open", &cmd, why, sizeof(why)),
              EINVAL);
    HS_CHECK(cmd.buf == NULL);
}

static void test_refusals(void)
{
    struct hs_cmdline cmd;

    HS_EQ_ERR(hs_cmdline_split("   ", &cmd, NULL, 0), EINVAL);
    HS_EQ_ERR(hs_cmdline_split("\"\"", &cmd, NULL, 0), EINVAL);
    HS_EQ_ERR(hs_cmdline_split(NULL, &cmd, NULL, 0), EINVAL);
    HS_EQ_ERR(hs_cmdline_split("/bin/echo", NULL, NULL, 0), EINVAL);
}

static void test_argument_limit(void)
{
    struct hs_cmdline cmd;
    char line[512];
    size_t i;
    size_t n = 0;

    n += (size_t)snprintf(line + n, sizeof(line) - n, "/bin/true");
    for (i = 0; i < HS_EXEC_MAX_ARGS; i++)
        n += (size_t)snprintf(line + n, sizeof(line) - n, " x");
    HS_EQ_ERR(hs_cmdline_split(line, &cmd, NULL, 0), EINVAL);
    HS_CHECK(cmd.buf == NULL);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "plain-words", test_plain_words },
        { "whitespace-runs", test_whitespace_runs },
        { "double-quotes", test_double_quotes_group },
        { "mid-word-quotes", test_quotes_can_start_mid_word },
        { "single-quotes", test_single_quotes_are_literal },
        { "backslash-escapes", test_backslash_escapes },
        { "unknown-escape", test_unknown_escape_keeps_the_backslash },
        { "empty-argument", test_empty_argument_is_kept },
        { "unterminated-quote", test_unterminated_quote_is_refused },
        { "refusals", test_refusals },
        { "argument-limit", test_argument_limit },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
