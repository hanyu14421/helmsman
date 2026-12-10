#include "helmsman/compat.h"
#include "helmsman/clock.h"
#include "helmsman/log.h"

#include "../test.h"

#include <errno.h>
#include <stdlib.h>

static char *capture_line(enum hs_log_level level, void (*emit)(void *), void *arg)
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

struct fields_arg {
    int unused;
};

static void emit_fields(void *arg)
{
    const struct hs_log_field fields[] = {
        { "UNIT", "foo.service" },
        { "MESSAGE", "two words" },
        { "EMPTY", "" },
    };

    (void)arg;
    hs_log_fields(HS_LOG_NOTICE, "service started", fields,
                  HS_ARRAY_LEN(fields));
}

static void emit_errno(void *arg)
{
    (void)arg;
    hs_log_errno(HS_LOG_ERR, ENOENT, "cannot open unit file");
}

static void test_basic_line(void)
{
    char *line = capture_line(HS_LOG_DEBUG, emit_info, NULL);

    CHECK(line != NULL);
    if (!line)
        return;
    CHECK_STR_CONTAINS(line, "[  6] helmsman[");
    CHECK_STR_CONTAINS(line, ": unit started");
    CHECK_STR_CONTAINS(line, "T");
    free(line);
}

static void test_level_filter(void)
{
    char *line = capture_line(HS_LOG_INFO, emit_debug, NULL);

    CHECK(line != NULL);
    if (!line)
        return;
    CHECK(line[0] == '\0');
    free(line);
}

static void test_fields(void)
{
    char *line = capture_line(HS_LOG_DEBUG, emit_fields, NULL);

    CHECK(line != NULL);
    if (!line)
        return;
    CHECK_STR_CONTAINS(line, "UNIT=foo.service");
    CHECK_STR_CONTAINS(line, "MESSAGE=\"two words\"");
    CHECK_STR_CONTAINS(line, "EMPTY=\"\"");
    free(line);
}

static void test_errno(void)
{
    char *line = capture_line(HS_LOG_DEBUG, emit_errno, NULL);

    CHECK(line != NULL);
    if (!line)
        return;
    CHECK_STR_CONTAINS(line, "[  3]");
    CHECK_STR_CONTAINS(line, "cannot open unit file: ");
    CHECK_STR_NOT_CONTAINS(line, "%m");
    free(line);
}

static void test_ident_override(void)
{
    char *line;

    hs_log_set_ident("foo.service");
    hs_log_set_pid(1234);
    line = capture_line(HS_LOG_DEBUG, emit_info, NULL);
    hs_log_set_ident(NULL);
    hs_log_set_pid(0);

    CHECK(line != NULL);
    if (!line)
        return;
    CHECK_STR_CONTAINS(line, "foo.service[1234]");
    free(line);
}

int main(void)
{
    test_basic_line();
    test_level_filter();
    test_fields();
    test_errno();
    test_ident_override();
    TEST_REPORT("test-log");
}
