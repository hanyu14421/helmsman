/*
 * The out-of-process call: a child, one int back, and an answer that is "no
 * answer" when the child dies first.
 *
 * These cases are about the three things the shape promises: the child's return
 * value arrives intact (a real errno, not eight bits of exit status), a child
 * that never writes is reported as -EIO rather than as success, and the manager
 * is not holding a pid it cannot account for afterwards.
 */
#include "helmsman/helper.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct seen {
    int calls;
    int rc;
    pid_t child;
};

/* Left behind by the child on purpose, to prove the closure ran there and that
 * its answer is the only thing that came back. */
static int scratch;

static int returns(void *user)
{
    scratch = 99;
    return *(int *)user;
}

/* Does the child still see a descriptor the parent had open? Answering with
 * the errno is the only way to tell "closed" from "nobody looked". */
static int sees_fd(void *user)
{
    int fd = *(int *)user;

    if (fcntl(fd, F_GETFD) < 0)
        return -errno;
    return 0;
}

static int never(void *user)
{
    (void)user;
    for (;;) {
        struct timespec nap = { 1, 0 };

        (void)nanosleep(&nap, NULL);
    }
    return 0; /* unreached */
}

static int records_pid(void *user)
{
    struct seen *s = user;

    s->child = getpid();
    s->calls = 1234;
    return 0;
}

static void remember(void *user, int rc)
{
    struct seen *s = user;

    s->calls++;
    s->rc = rc;
}

/* Wait for a child the test just started. Nothing in this file needs the
 * manager's loop: the reap path is what would call hs_helper_claim() in
 * production, and the test is playing that part. */
static void wait_for(pid_t pid)
{
    int status = 0;

    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        continue;
}

static void answer(void)
{
    struct hs_helper *h = NULL;
    struct seen s = { 0, 0, 0 };
    int want = -ENOENT;
    pid_t pid;

    scratch = 0;
    HS_EQ_I64(hs_helper_spawn(returns, &want, remember, &s, &h), 0);
    HS_NOT_NULL(h);
    pid = hs_helper_pid(h);
    HS_CHECK(pid > 0);

    /* Long enough for any child to finish, and the manager does nothing but
     * wait: that is the point of the shape. */
    wait_for(pid);

    HS_EQ_I64(s.calls, 0);
    HS_CHECK(hs_helper_claim(pid));
    HS_EQ_I64(s.calls, 1);
    /* A real errno crosses the pipe; eight bits of exit status could not. */
    HS_EQ_I64(s.rc, -ENOENT);
    /* The child's write to its own copy of the address space did not come
     * back with the answer. */
    HS_EQ_I64(scratch, 0);
    /* Claiming it twice is not a thing: the record is gone. */
    HS_CHECK(!hs_helper_claim(pid));
    HS_EQ_I64(s.calls, 1);
}

static void no_answer(void)
{
    struct hs_helper *h = NULL;
    struct seen s = { 0, 0, 0 };
    pid_t pid;

    HS_EQ_I64(hs_helper_spawn(never, NULL, remember, &s, &h), 0);
    HS_NOT_NULL(h);
    pid = hs_helper_pid(h);

    /* What a stop deadline does to a call that will not come back. */
    HS_EQ_I64(hs_helper_kill(h, SIGKILL), 0);
    wait_for(pid);
    HS_CHECK(hs_helper_claim(pid));
    HS_EQ_I64(s.calls, 1);
    HS_EQ_I64(s.rc, -EIO);
}

static void child_is_a_child(void)
{
    struct hs_helper *h = NULL;
    struct seen s = { 0, 0, 0 };
    pid_t pid;

    HS_EQ_I64(hs_helper_spawn(records_pid, &s, remember, &s, &h), 0);
    pid = hs_helper_pid(h);
    HS_CHECK(pid > 0);
    HS_CHECK(pid != getpid());
    wait_for(pid);
    /* The child wrote its pid and a counter into its own copy of this struct.
     * Neither came back: the answer is the only thing that crosses, which is
     * what makes the child safe to run manager code-shaped calls in. */
    HS_EQ_I64(s.child, 0);
    HS_EQ_I64(s.calls, 0);
    HS_CHECK(hs_helper_claim(pid));
    HS_EQ_I64(s.calls, 1);
    HS_EQ_I64(s.rc, 0);
    HS_EQ_I64(s.child, 0);
}

static void no_inherited_fds(void)
{
    struct hs_helper *h = NULL;
    struct seen s = { 0, 0, 0 };
    int fd = open("/dev/null", O_RDONLY);

    HS_CHECK(fd > 2);
    HS_EQ_I64(hs_helper_spawn(sees_fd, &fd, remember, &s, &h), 0);
    wait_for(hs_helper_pid(h));
    HS_CHECK(hs_helper_claim(hs_helper_pid(h)));
    /* No exec means FD_CLOEXEC never fires: without the close in the child,
     * this descriptor -- and the control socket, and every client connection
     * -- would be held for as long as mount(2) refuses to return. */
    HS_EQ_I64(s.rc, -EBADF);
    (void)close(fd);
}

static void two_at_once(void)
{
    struct hs_helper *a = NULL, *b = NULL;
    struct seen sa = { 0, 0, 0 }, sb = { 0, 0, 0 };
    int wa = 7, wb = -EPERM;

    HS_EQ_I64(hs_helper_spawn(returns, &wa, remember, &sa, &a), 0);
    HS_EQ_I64(hs_helper_spawn(returns, &wb, remember, &sb, &b), 0);
    HS_CHECK(hs_helper_pid(a) != hs_helper_pid(b));
    wait_for(hs_helper_pid(a));
    wait_for(hs_helper_pid(b));
    /* Claiming one does not answer the other, and the order does not matter. */
    HS_CHECK(hs_helper_claim(hs_helper_pid(b)));
    HS_EQ_I64(sb.rc, -EPERM);
    HS_EQ_I64(sa.calls, 0);
    HS_CHECK(hs_helper_claim(hs_helper_pid(a)));
    HS_EQ_I64(sa.rc, 7);
}

static void not_ours(void)
{
    struct seen s = { 0, 0, 0 };
    struct hs_helper *h = NULL;
    int want = 1;

    HS_EQ_I64(hs_helper_spawn(returns, &want, remember, &s, &h), 0);
    wait_for(hs_helper_pid(h));
    /* A pid nobody registered is not claimed, and the callback stays quiet:
     * the reap path says "unknown child" for those, it does not invent one. */
    HS_CHECK(!hs_helper_claim((pid_t)(hs_helper_pid(h) + 1)));
    HS_CHECK(!hs_helper_claim(getpid()));
    HS_EQ_I64(s.calls, 0);
    HS_CHECK(hs_helper_claim(hs_helper_pid(h)));
    HS_EQ_I64(s.calls, 1);
}

static void refuses_without_arguments(void)
{
    struct hs_helper *h = NULL;
    int want = 0;

    HS_EQ_I64(hs_helper_spawn(NULL, NULL, remember, NULL, &h), -EINVAL);
    HS_EQ_I64(hs_helper_spawn(returns, &want, NULL, NULL, &h), -EINVAL);
    HS_EQ_I64(hs_helper_spawn(returns, &want, remember, NULL, NULL), -EINVAL);
    HS_NULL(h);
    HS_EQ_I64(hs_helper_pid(NULL), -1);
    HS_EQ_I64(hs_helper_kill(NULL, SIGTERM), -EINVAL);
}

static const struct hs_test_case cases[] = {
    { "answer", answer },
    { "no-answer", no_answer },
    { "child-is-a-child", child_is_a_child },
    { "no-inherited-fds", no_inherited_fds },
    { "two-at-once", two_at_once },
    { "not-ours", not_ours },
    { "refuses", refuses_without_arguments },
};

int main(int argc, char **argv)
{
    int rc = hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);

    hs_helper_reset();
    return rc;
}
