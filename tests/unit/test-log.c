#include "helmsman/compat.h"
#include "helmsman/log.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdlib.h>

static char *capture(enum hs_log_level level, void (*emit)(void *), void *arg)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *stream;

    hs_log_set_level(level);
    stream = open_memstream(&buf, &len);
    if (!stream)
        return NULL;
    hs_log_set_stream(stream);
    emit(arg);
    (void)fclose(stream);
    hs_log_set_stream(NULL);
    return buf;
}

static void emit_info(void *arg)
{
    (void)arg;
    hs_log(HS_LOG_INFO, "unit started");
}

static void emit_debug(void *arg)
{
    (void)arg;
    hs_log(HS_LOG_DEBUG, "should be filtered");
}

static void emit_warn(void *arg)
{
    (void)arg;
    hs_log(HS_LOG_WARN, "boundary level");
}

struct field_case {
    const struct hs_log_field *fields;
    size_t count;
};

static void emit_fields(void *arg)
{
    const struct field_case *fc = arg;

    hs_log_fields(HS_LOG_NOTICE, "service started", fc->fields, fc->count);
}

static void emit_errno(void *arg)
{
    (void)arg;
    hs_log_errno(HS_LOG_ERR, ENOENT, "cannot open unit file");
}

static void test_line_shape(void)
{
    char *line = capture(HS_LOG_DEBUG, emit_info, NULL);

    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "[  6] helmsman[");
    HS_STR_CONTAINS(line, ": unit started");
    HS_STR_CONTAINS(line, "T");
    HS_CHECK(line[strlen(line) - 1] == '\n');
    free(line);
}

static void test_level_filtering(void)
{
    char *line = capture(HS_LOG_INFO, emit_debug, NULL);

    HS_REQUIRE(line != NULL);
    HS_EQ_STR(line, "");
    free(line);
}

/* The configured level itself must pass; only strictly less severe is dropped. */
static void test_boundary_level_passes(void)
{
    char *line = capture(HS_LOG_WARN, emit_warn, NULL);

    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "[  4]");
    HS_STR_CONTAINS(line, "boundary level");
    free(line);
}

static void test_fields_plain_and_quoted(void)
{
    const struct hs_log_field fields[] = {
        { "UNIT", "foo.service" },
        { "MESSAGE", "two words" },
        { "EMPTY", "" },
        { "EQ", "a=b" },
    };
    struct field_case fc = { fields, HS_ARRAY_LEN(fields) };
    char *line = capture(HS_LOG_DEBUG, emit_fields, &fc);

    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "UNIT=foo.service");
    HS_STR_CONTAINS(line, "MESSAGE=\"two words\"");
    HS_STR_CONTAINS(line, "EMPTY=\"\"");
    HS_STR_CONTAINS(line, "EQ=\"a=b\"");
    free(line);
}

static void test_field_escaping(void)
{
    const struct hs_log_field fields[] = {
        { "QUOTE", "say \"hi\"" },
        { "BACKSLASH", "a\\b" },
        { "NEWLINE", "line1\nline2" },
    };
    struct field_case fc = { fields, HS_ARRAY_LEN(fields) };
    char *line = capture(HS_LOG_DEBUG, emit_fields, &fc);

    HS_REQUIRE(line != NULL);
    /* A log line never contains a raw newline: one record, one line. */
    {
        size_t i;
        int newlines = 0;

        for (i = 0; line[i]; i++) {
            if (line[i] == '\n')
                newlines++;
        }
        HS_EQ_I64(newlines, 1);
    }
    HS_STR_CONTAINS(line, "QUOTE=\"say \\\"hi\\\"\"");
    HS_STR_CONTAINS(line, "BACKSLASH=\"a\\\\b\"");
    free(line);
}

static void test_errno_suffix(void)
{
    char *line = capture(HS_LOG_DEBUG, emit_errno, NULL);

    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "[  3]");
    HS_STR_CONTAINS(line, "cannot open unit file: ");
    /* No literal percent survives into the record, so a stray printf
     * directive can never reach a log file. */
    HS_STR_LACKS(line, "%");
    free(line);
}

static void test_ident_and_pid_override(void)
{
    char *line;

    hs_log_set_ident("foo.service");
    hs_log_set_pid(1234);
    line = capture(HS_LOG_DEBUG, emit_info, NULL);
    hs_log_set_ident(NULL);
    hs_log_set_pid(0);

    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "foo.service[1234]");
    free(line);

    line = capture(HS_LOG_DEBUG, emit_info, NULL);
    HS_REQUIRE(line != NULL);
    HS_STR_CONTAINS(line, "helmsman[");
    free(line);
}

static void test_level_accessors(void)
{
    hs_log_set_level(HS_LOG_NOTICE);
    HS_EQ_I64(hs_log_get_level(), HS_LOG_NOTICE);
    hs_log_set_level(HS_LOG_INFO);
    HS_EQ_I64(hs_log_get_level(), HS_LOG_INFO);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "line_shape", test_line_shape },
        { "level_filtering", test_level_filtering },
        { "boundary_level_passes", test_boundary_level_passes },
        { "fields_plain_and_quoted", test_fields_plain_and_quoted },
        { "field_escaping", test_field_escaping },
        { "errno_suffix", test_errno_suffix },
        { "ident_and_pid_override", test_ident_and_pid_override },
        { "level_accessors", test_level_accessors },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
