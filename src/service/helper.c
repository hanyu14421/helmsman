#include "helmsman/helper.h"

#include "helmsman/compat.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

/* Eight at once is not a tuning knob, it is a ceiling that says "something is
 * wrong" -- the manager starts one helper per unit transition, and a transition
 * only ends when its answer arrives. */
#define HS_HELPER_MAX 8

struct hs_helper {
    pid_t pid;
    int fd;
    hs_helper_done done;
    void *done_user;
};

static struct hs_helper helpers[HS_HELPER_MAX];

static struct hs_helper *find_by_pid(pid_t pid)
{
    size_t i;

    for (i = 0; i < HS_HELPER_MAX; i++) {
        if (helpers[i].pid == pid && helpers[i].pid > 0)
            return &helpers[i];
    }
    return NULL;
}

static void forget(struct hs_helper *h)
{
    if (h->fd >= 0)
        (void)close(h->fd);
    h->fd = -1;
    h->pid = 0;
    h->done = NULL;
    h->done_user = NULL;
}

/* Only in the child, between the fork and the answer: one write of four bytes
 * to a pipe whose reader is alive. Short writes and EINTR are handled because
 * the alternative is a parent that reads nothing and calls it -EIO. */
static void child_write(int fd, int rc)
{
    const char *p = (const char *)&rc;
    size_t left = sizeof(rc);

    while (left > 0) {
        ssize_t n = write(fd, p, left);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        p += n;
        left -= (size_t)n;
    }
}

int hs_helper_spawn(hs_helper_fn fn, void *fn_user, hs_helper_done done,
                    void *done_user, struct hs_helper **out)
{
    struct hs_helper *h = NULL;
    int pfd[2];
    int save;
    pid_t pid;
    size_t i;

    if (!fn || !done || !out)
        return -EINVAL;
    for (i = 0; i < HS_HELPER_MAX; i++) {
        if (helpers[i].pid == 0) {
            h = &helpers[i];
            break;
        }
    }
    if (!h)
        return -EAGAIN;

    /* No O_CLOEXEC need: there is no exec on either side. */
    if (pipe(pfd) != 0)
        return -errno;

    pid = fork();
    if (pid < 0) {
        save = errno;
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return -save;
    }
    if (pid == 0) {
        int rc;

        (void)close(pfd[0]);
        rc = fn(fn_user);
        child_write(pfd[1], rc);
        /* _exit, not exit: the child is a copy of the manager and must not run
         * its atexit handlers or flush its buffers a second time. */
        _exit(0);
    }

    (void)close(pfd[1]);
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    h->pid = pid;
    h->fd = pfd[0];
    h->done = done;
    h->done_user = done_user;
    *out = h;
    return 0;
}

pid_t hs_helper_pid(const struct hs_helper *h)
{
    return h ? h->pid : -1;
}

int hs_helper_kill(struct hs_helper *h, int sig)
{
    if (!h || h->pid <= 0)
        return -EINVAL;
    if (kill(h->pid, sig) != 0)
        return -errno;
    return 0;
}

/* The writer is gone by the time this runs, so the read cannot block: either
 * the four bytes are in the pipe or the pipe is at its end. A short read is
 * treated as no answer at all -- half an errno is not one. */
static int read_answer(int fd)
{
    int rc = 0;
    size_t got = 0;
    size_t want = sizeof(rc);
    char *p = (char *)&rc;
    while (got < want) {
        ssize_t n = read(fd, p + got, want - got);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -EIO;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    if (got != want)
        return -EIO;
    return rc;
}

bool hs_helper_claim(pid_t pid)
{
    struct hs_helper *h = find_by_pid(pid);
    hs_helper_done done;
    void *user;
    int rc;

    if (!h)
        return false;
    rc = read_answer(h->fd);
    done = h->done;
    user = h->done_user;
    forget(h);
    /* The answer is delivered after the record is forgotten, so a callback
     * that starts the next helper cannot collide with this one's slot. */
    done(user, rc);
    return true;
}

void hs_helper_reset(void)
{
    size_t i;

    for (i = 0; i < HS_HELPER_MAX; i++) {
        if (helpers[i].pid <= 0)
            continue;
        (void)kill(helpers[i].pid, SIGKILL);
        forget(&helpers[i]);
    }
}
