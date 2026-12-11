/* Bounded file reading: the size limit is a security boundary, not a hint. */
#include "helmsman/compat.h"
#include "helmsman/file.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The temperature directory is the only place a test may write. */
static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");

    HS_REQUIRE(f != NULL);
    fwrite(content, 1, strlen(content), f);
    (void)fclose(f);
}

static void test_read(void)
{
    char path[256];
    char *text;
    size_t len = 0;

    (void)snprintf(path, sizeof(path), "/tmp/hs-file-%ld", (long)getpid());
    write_file(path, "hello\nworld\n");
    text = hs_file_read(path, 1024, &len);
    HS_REQUIRE(text != NULL);
    HS_EQ_U64(len, 12);
    HS_EQ_STR(text, "hello\nworld\n");
    free(text);
    (void)unlink(path);
}

static void test_limits(void)
{
    char path[256];
    char *text;
    size_t len = 0;

    (void)snprintf(path, sizeof(path), "/tmp/hs-file-lim-%ld", (long)getpid());
    write_file(path, "0123456789");

    /* Exactly at the limit is allowed. */
    text = hs_file_read(path, 10, &len);
    HS_REQUIRE(text != NULL);
    HS_EQ_U64(len, 10);
    free(text);

    /* One byte over is refused, not truncated. */
    errno = 0;
    text = hs_file_read(path, 9, &len);
    HS_EQ_PTR(text, NULL);
    HS_EQ_I64(errno, EFBIG);
    (void)unlink(path);
}

static void test_missing(void)
{
    char *text;
    size_t len = 0;

    errno = 0;
    text = hs_file_read("/nonexistent/hs-file-test", 1024, &len);
    HS_EQ_PTR(text, NULL);
    HS_EQ_I64(errno, ENOENT);
}

static void test_empty(void)
{
    char path[256];
    char *text;
    size_t len = 99;

    (void)snprintf(path, sizeof(path), "/tmp/hs-file-empty-%ld", (long)getpid());
    write_file(path, "");
    text = hs_file_read(path, 1024, &len);
    HS_REQUIRE(text != NULL);
    HS_EQ_U64(len, 0);
    HS_EQ_STR(text, "");
    free(text);
    (void)unlink(path);
}

/* A read that fails halfway is an error, not a short file: returning what was
 * read so far would turn a hardware problem into a valid-looking config. */
static void test_directory(void)
{
    char *text;
    size_t len = 0;

    errno = 0;
    text = hs_file_read("/tmp", 1024, &len);
    HS_EQ_PTR(text, NULL);
    HS_EQ_I64(errno, EIO);
}

static void test_bad_args(void)
{
    size_t len = 0;
    char *text;

    HS_EQ_PTR(hs_file_read(NULL, 16, &len), NULL);
    HS_EQ_PTR(hs_file_read("/etc/hostname", 16, NULL), NULL);
    (void)text;
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        { "read", test_read },
        { "limits", test_limits },
        { "missing", test_missing },
        { "empty", test_empty },
        { "directory", test_directory },
        { "bad-args", test_bad_args },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
