#include "helmsman/compat.h"

#include "framework/hs_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* The framework is the one piece of this tree whose mistakes are invisible by
 * construction: a wrong verdict does not fail a test, it decides what a test
 * means. So it gets a test of its own, and the way to observe a verdict is to
 * run one in a process that has its own copy of the counters and its own
 * stdout. The inner run is a real hs_test_run() over one case, exactly the
 * shape a broken test binary would take.
 *
 * fork() is the isolation: the counters are file-static and the output is
 * printf to stdout, so a second copy of the process is the only way to see
 * both without resetting anything or parsing our own buffered output. */

static void inner_fail_then_skip(void)
{
    hs_test_expect(false, __FILE__, __LINE__, "the check that failed");
    HS_SKIP("the environment turned out to be missing");
}

static void inner_skip_only(void)
{
    HS_SKIP("nothing to run here");
}

static void inner_fail_only(void)
{
    hs_test_expect(false, __FILE__, __LINE__, "the check that failed");
}

struct inner_result {
    int status;   /* exit status of the inner run, or -1 */
    char out[1024];
};

static void run_inner(void (*fn)(void), struct inner_result *res)
{
    int fds[2];
    pid_t pid;
    ssize_t n;
    size_t used;
    int st = 0;

    res->out[0] = '\0';
    res->status = -1;
    /* Anything this process has printed is still in stdio's buffer and would
     * be inherited and written by the child -- into the pipe this function is
     * about to read. The child must own the pipe from its first byte. */
    (void)fflush(NULL);
    if (pipe(fds) != 0)
        return;

    pid = fork();
    if (pid < 0) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        return;
    }
    if (pid == 0) {
        struct hs_test_case one[1];
        int rc;

        (void)close(fds[0]);
        (void)dup2(fds[1], STDOUT_FILENO);
        (void)close(fds[1]);
        /* Diagnostics go to the same pipe as the verdict: the case below reads
         * the whole stream, so nothing is decided out of sight. */
        (void)dup2(STDOUT_FILENO, STDERR_FILENO);

        one[0].name = "inner";
        one[0].fn = fn;
        /* stdout is a pipe here, so the verdict sits in stdio's buffer until
         * it is flushed; _exit() would drop it. */
        rc = hs_test_run(one, 1, 0, NULL);
        (void)fflush(NULL);
        _exit(rc);
    }

    (void)close(fds[1]);
    /* Until EOF, not one read: the first read returns as soon as the child has
     * written anything, and closing the read end then turns the child's verdict
     * into SIGPIPE -- the framework would be killed by a pipe instead of
     * reporting what it decided. */
    used = 0;
    while (used + 1 < sizeof res->out &&
           (n = read(fds[0], res->out + used, sizeof res->out - 1 - used)) > 0)
        used += (size_t)n;
    res->out[used] = '\0';
    (void)close(fds[0]);

    if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
        res->status = WEXITSTATUS(st);
}

/* A failed check followed by a skip is still a failure, and it says why the
 * case wanted to skip. Before this rule, the verdict was SKIP and the process
 * exited zero: an assertion could be erased by a line added to make the test
 * portable. */
static void case_fail_then_skip_is_a_failure(void)
{
    struct inner_result r;

    run_inner(inner_fail_then_skip, &r);
    HS_CHECK(r.status != 0);
    HS_CHECK(strstr(r.out, "FAIL inner") != NULL);
    HS_CHECK(strstr(r.out, "1 of 1 checks failed") != NULL);
    HS_CHECK(strstr(r.out, "asked to skip") != NULL);
    HS_CHECK(strstr(r.out, "missing") != NULL);
    HS_CHECK(strstr(r.out, "SKIP inner") == NULL);
}

/* The other half: a case that asserts nothing and says it cannot run is still
 * a skip, and its reason is still printed. Requiring this keeps the fix from
 * becoming "skip is never believed". */
static void case_skip_alone_is_a_skip(void)
{
    struct inner_result r;

    run_inner(inner_skip_only, &r);
    HS_EQ_I64(r.status, 0);
    HS_CHECK(strstr(r.out, "SKIP inner") != NULL);
    HS_CHECK(strstr(r.out, "nothing to run here") != NULL);
    HS_CHECK(strstr(r.out, "FAIL") == NULL);
}

/* And the baseline the whole tree depends on: a plain failure is a failure. */
static void case_failure_alone_is_a_failure(void)
{
    struct inner_result r;

    run_inner(inner_fail_only, &r);
    HS_CHECK(r.status != 0);
    HS_CHECK(strstr(r.out, "FAIL inner") != NULL);
    HS_CHECK(strstr(r.out, "1 of 1 checks failed") != NULL);
}

/* A case that asserts nothing and does not skip proves nothing, and says so. */
static void inner_silent(void)
{
}

static void case_silence_is_a_failure(void)
{
    struct inner_result r;

    run_inner(inner_silent, &r);
    HS_CHECK(r.status != 0);
    HS_CHECK(strstr(r.out, "no assertions") != NULL);
}

int main(int argc, char **argv)
{
    static const struct hs_test_case cases[] = {
        {"fail then skip is a failure", case_fail_then_skip_is_a_failure},
        {"skip alone is a skip", case_skip_alone_is_a_skip},
        {"failure alone is a failure", case_failure_alone_is_a_failure},
        {"silence is a failure", case_silence_is_a_failure},
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
