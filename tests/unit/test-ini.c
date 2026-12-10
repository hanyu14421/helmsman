/*
 * INI reader: the shapes a unit file can take, and every way it can be
 * malformed. Line numbers are asserted because they are what the user acts on.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <string.h>

#define PARSE(text) hs_ini_parse(text, sizeof(text) - 1, &ini, &err)

static void test_basic(void)
{
    static const char *text =
        "[Unit]\n"
        "Description = hello world\n"
        "[Service]\n"
        "ExecStart=/bin/true\n";
    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse(text, strlen(text), &ini, &err), 0);
    HS_REQUIRE(ini.count == 2);
    HS_EQ_STR(ini.entries[0].section, "Unit");
    HS_EQ_STR(ini.entries[0].key, "Description");
    HS_EQ_STR(ini.entries[0].value, "hello world");
    HS_EQ_U64(ini.entries[0].lineno, 2);
    HS_EQ_STR(ini.entries[1].section, "Service");
    HS_EQ_STR(ini.entries[1].value, "/bin/true");
    hs_ini_free(&ini);
}

static void test_comments_and_blanks(void)
{
    const char *text = "# leading\n\n   \n; semicolon\n[Service]\n# mid\nA=1\n";

    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse(text, strlen(text), &ini, &err), 0);
    HS_REQUIRE(ini.count == 1);
    HS_EQ_STR(ini.entries[0].key, "A");
    HS_EQ_U64(ini.entries[0].lineno, 7);
    hs_ini_free(&ini);
}

static void test_crlf(void)
{
    const char *text = "[Unit]\r\nDescription=x\r\n";
    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse(text, strlen(text), &ini, &err), 0);
    HS_REQUIRE(ini.count == 1);
    HS_EQ_U64(ini.count, 1);
    HS_EQ_STR(ini.entries[0].section, "Unit");
    HS_EQ_STR(ini.entries[0].value, "x");
    hs_ini_free(&ini);
}

static void test_empty_value_and_no_trailing_newline(void)
{
    const char *text = "[Service]\nExecStart=\nDescription=tail";

    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse(text, strlen(text), &ini, &err), 0);
    HS_REQUIRE(ini.count == 2);
    HS_EQ_STR(ini.entries[0].value, "");
    HS_EQ_STR(ini.entries[1].value, "tail");
    hs_ini_free(&ini);
}

static void test_empty_input(void)
{
    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse("", 0, &ini, &err), 0);
    HS_EQ_U64(ini.count, 0);
    hs_ini_free(&ini);
}

/* Each malformed shape reports its own line and changes nothing else. */
static void test_errors(void)
{
    struct {
        const char *text;
        unsigned lineno;
        const char *fragment;
        size_t len; /* 0 means strlen(), the NUL case passes its real length */
    } cases[] = {
        { "[Unit\nDescription=x\n", 1, "']'", 0 },
        { "[Unit] trailing\n", 1, "after section", 0 },
        { "[]\n", 1, "empty section", 0 },
        { "Description hello\n", 1, "key=value", 0 },
        { "=x\n", 1, "empty key", 0 },
        { "Exe Start=x\n", 1, "whitespace", 0 },
        { "Key[1]=x\n", 1, "brackets", 0 },
        { "[Unit]\n\nName=a\0b\n", 3, "NUL", 17 },
    };
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(cases); i++) {
        struct hs_ini ini;
        struct hs_ini_error err;
        size_t len = cases[i].len ? cases[i].len : strlen(cases[i].text);
        int rc = hs_ini_parse(cases[i].text, len, &ini, &err);

        HS_EQ_I64(rc, -EINVAL);
        HS_EQ_U64(err.lineno, cases[i].lineno);
        HS_CHECK_MSG(strstr(err.message, cases[i].fragment) != NULL,
                     "case %zu: message was \"%s\"", i, err.message);
        /* On failure the output is empty, so a caller cannot use half of it. */
        HS_EQ_U64(ini.count, 0);
    }
}

static void test_duplicate_keys_are_kept(void)
{
    const char *text = "[Service]\nRestart=no\nRestart=always\n";
    struct hs_ini ini;
    struct hs_ini_error err;

    HS_EQ_I64(hs_ini_parse(text, strlen(text), &ini, &err), 0);
    HS_EQ_U64(ini.count, 2);
    hs_ini_free(&ini);
}

static void test_long_line(void)
{
    char text[600];
    struct hs_ini ini;
    struct hs_ini_error err;
    size_t i;

    memcpy(text, "[Unit]\nK=", 9);
    for (i = 9; i < 599; i++)
        text[i] = 'v';
    text[599] = '\0';
    HS_EQ_I64(hs_ini_parse(text, sizeof(text) - 1, &ini, &err), 0);
    HS_REQUIRE(ini.count == 1);
    HS_EQ_U64(strlen(ini.entries[0].value), 590);
    hs_ini_free(&ini);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "basic", test_basic },
        { "comments-and-blanks", test_comments_and_blanks },
        { "crlf", test_crlf },
        { "empty-value", test_empty_value_and_no_trailing_newline },
        { "empty-input", test_empty_input },
        { "errors", test_errors },
        { "duplicate-keys", test_duplicate_keys_are_kept },
        { "long-line", test_long_line },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
