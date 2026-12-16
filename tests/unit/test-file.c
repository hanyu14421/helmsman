/* Bounded file reading: the size limit is a security boundary, not a hint. */
#include "helmsman/compat.h"
#include "helmsman/file.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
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

/* A short write is progress, not failure: the loop must keep going and report
 * the condition that actually stopped it. */
static void test_write_short(void)
{
    /* 256 KiB, and it has to be 256 KiB of real bytes: an earlier version of
     * this case filled a 64 KiB array and asked hs_write_all to send 256 KiB
     * out of it, which is a read 192 KiB past the end. Every glibc build here
     * shrugged -- the write returns short before the pointer gets there -- and
     * alpine's GCC 15.2 turned it into a SIGILL in the cold part of this very
     * function, at -O2 as well as -O3, with and without LTO. The gate was
     * right and the test was wrong. It is static so that 256 KiB of stack is
     * nobody's business. */
    static char buf[256 * 1024];
    int p[2];
    int rc;

    HS_REQUIRE(pipe(p) == 0);
    HS_REQUIRE(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0);
    (void)memset(buf, 'x', sizeof(buf));
    /* 256 KiB into a pipe that holds 64 KiB: the first write comes back short,
     * the second finds the pipe full. The answer is EAGAIN -- the buffer, not
     * the write. A single-shot write would have said the same thing here, so
     * the point is that a short write is not treated as an error on the way. */
    rc = hs_write_all(p[1], buf, sizeof(buf));
    HS_EQ_I64(rc, -EAGAIN);
    (void)close(p[0]);
    (void)close(p[1]);
}

static void test_write_errors(void)
{
    char one = 'x';
    int p[2];
    int fd;

    HS_REQUIRE(pipe(p) == 0);
    HS_EQ_I64(hs_write_all(p[1], "x", 0), 0); /* nothing to write is success */
    (void)close(p[0]);
    (void)signal(SIGPIPE, SIG_IGN);
    HS_EQ_I64(hs_write_all(p[1], &one, 1), -EPIPE);
    (void)close(p[1]);

    fd = open("/dev/full", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { /* present on most Linux hosts, absent in some sandboxes */
        HS_EQ_I64(hs_write_all(fd, &one, 1), -ENOSPC);
        (void)close(fd);
    }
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
        { "write-short", test_write_short },
        { "write-errors", test_write_errors },
        { "bad-args", test_bad_args },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
