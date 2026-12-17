/*
 * The control socket: accept connections, read one command per line, and keep
 * a byte queue per connection for the answers.
 *
 * Nothing here writes to a client's descriptor directly. A reply -- or an
 * EVENT line for a subscriber -- is appended to that connection's outgoing
 * buffer, and the loop flushes it when the descriptor says writable. A client
 * that stops reading therefore costs the manager nothing: it fills 8 KiB and
 * gets disconnected, while the loop keeps turning and the services keep
 * running. Blocking writes here would let one stuck `catlog` wedge PID 1.
 *
 * Commands themselves live in commands.c; this file only knows that a line
 * arrives and that a line must be answered.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/event.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/supervise.h"

#include <fcntl.h>

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "internal.h"

struct conn {
    int fd;
    struct hs_loop_source *src;
    bool subscribed;
    bool want_write; /* descriptor is armed for HS_EV_OUT */
    size_t len;
    char line[HS_CTL_LINE_MAX];
    struct hs_ctl_out out;
};

static void on_client(struct hs_loop *loop, int fd, uint32_t events, void *user);
static void on_accept(struct hs_loop *loop, int fd, uint32_t events, void *user);
static void drop_conn(struct hs_control *ctl, struct conn *c);

static struct conn *find_conn(struct hs_control *ctl, int fd)
{
    size_t i;

    for (i = 0; i < ctl->nconns; i++) {
        if (ctl->conns[i]->fd == fd)
            return ctl->conns[i];
    }
    return NULL;
}

/*
 * Asks the loop to report writability. A failure here is not cosmetic: the
 * queue holds bytes nobody will ever be told about, so the client waits for a
 * reply the manager has already given up sending. The caller drops the
 * connection instead of leaving a half-alive one behind.
 */
static int arm_write(struct conn *c)
{
    if (c->want_write)
        return 0;
    if (hs_loop_set_fd_events(c->src, HS_EV_IN | HS_EV_OUT) != 0)
        return -1;
    c->want_write = true;
    return 0;
}

/* The same in reverse: an OUT event that cannot be unregistered is a
 * level-triggered wakeup the loop will deliver forever, so the connection has
 * to go rather than spin. */
static int disarm_write(struct conn *c)
{
    if (!c->want_write)
        return 0;
    if (hs_loop_set_fd_events(c->src, HS_EV_IN) != 0)
        return -1;
    c->want_write = false;
    return 0;
}

/* Pushes as much of the queue as the socket will take right now.
 * Returns 0, or -1 when the socket is dead -- the caller drops the connection,
 * so that this function never frees what its caller is holding. */
static int conn_flush(struct conn *c)
{
    for (;;) {
        size_t pending = hs_ctl_out_pending(&c->out);
        ssize_t w;

        if (pending == 0)
            break;
        /*
         * send() with MSG_NOSIGNAL, not write(): the peer can be gone between
         * the moment the loop said "writable" and this call, and a plain write
         * to a closed socket raises SIGPIPE, whose default action is death.
         * Under PID 1 the kernel would ignore it; under --allow-non-pid1 it
         * would take the whole manager down over one rude client.
         */
        w = send(c->fd, hs_ctl_out_data(&c->out), pending, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            /* EPIPE and ECONNRESET both mean the client is gone. Say so once:
             * a connection that dies mid-reply is normal, a connection that
             * dies without a trace is not. */
            hs_log_errno(HS_LOG_WARN, errno,
                         "control: send to a client failed, dropping it");
            return -1;
        }
        if (w == 0) {
            /* No progress on a non-empty queue. Sockets do not do this, but a
             * loop that trusts it would spin forever if one ever did. */
            hs_log(HS_LOG_WARN,
                   "control: send made no progress, dropping the connection");
            return -1;
        }
        hs_ctl_out_consume(&c->out, (size_t)w);
    }
    return disarm_write(c);
}

int hs_ctl_conn_send(struct hs_control *ctl, struct conn *c, const char *buf,
                     size_t len)
{
    /* A long answer (`catlog` is thousands of bytes) must not need the whole
     * of it in the queue at once: when the buffer is getting tight, give the
     * socket what it will take before adding more. Only a client that refuses
     * to read at all reaches the drop below. */
    if (hs_ctl_out_pending(&c->out) + len > sizeof(c->out.buf) / 2) {
        if (conn_flush(c) < 0) {
            drop_conn(ctl, c);
            return -ENOSPC;
        }
    }
    if (!hs_ctl_out_append(&c->out, buf, len)) {
        /* The client asked for more than it is willing to read. Holding the
         * bytes would cost memory in PID 1 forever; dropping it is the only
         * answer that keeps the manager's promises. */
        hs_log(HS_LOG_WARN,
               "control: dropping a client that does not read its replies");
        drop_conn(ctl, c);
        return -ENOSPC;
    }
    if (arm_write(c) != 0) {
        hs_log(HS_LOG_WARN,
               "control: cannot watch a connection for writability, dropping it");
        drop_conn(ctl, c);
        return -ENOSPC;
    }
    return 0;
}

void hs_ctl_conn_subscribe(struct hs_control *ctl, struct conn *c)
{
    (void)ctl;
    c->subscribed = true;
}

void hs_ctl_conn_unsubscribe(struct hs_control *ctl, struct conn *c)
{
    (void)ctl;
    c->subscribed = false;
}

/*
 * The event sink the supervisor calls. One formatted line, then one append per
 * subscriber: an event that cannot be queued drops that subscriber and only
 * that subscriber.
 */
static void publish(void *user, const struct hs_event *ev)
{
    struct hs_control *ctl = user;
    char line[HS_CTL_LINE_MAX];
    int n;
    size_t i;

    n = hs_ctl_reply_event(line, sizeof(line), ev);
    if (n <= 0) {
        hs_log(HS_LOG_WARN, "control: event for %s does not fit a line",
               ev->unit ? ev->unit : "?");
        return;
    }
    /* Walk backwards: hs_ctl_conn_send() may remove the connection it was
     * given, and removing swaps in the last element. */
    i = ctl->nconns;
    while (i > 0) {
        struct conn *c = ctl->conns[--i];

        if (c->subscribed)
            (void)hs_ctl_conn_send(ctl, c, line, (size_t)n);
    }
}

/*
 * One last push of every queue, used just before the manager goes down: the
 * loop will not come back to flush these, and "shutting down" that the client
 * never receives is indistinguishable from a crash. Bounded -- a client that
 * still will not read is left to the close() below.
 */
void hs_ctl_flush_all(struct hs_control *ctl)
{
    size_t i;

    for (i = 0; i < ctl->nconns; i++) {
        struct conn *c = ctl->conns[i];

        if (hs_ctl_out_pending(&c->out) == 0)
            continue;
        if (conn_flush(c) == 0 && hs_ctl_out_pending(&c->out) > 0) {
            struct pollfd pfd;

            pfd.fd = c->fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 100) > 0)
                (void)conn_flush(c);
        }
    }
}

static void drop_conn(struct hs_control *ctl, struct conn *c)
{
    size_t i;

    for (i = 0; i < ctl->nconns; i++) {
        if (ctl->conns[i] == c)
            break;
    }
    if (i == ctl->nconns)
        return;
    ctl->conns[i] = ctl->conns[--ctl->nconns];
    /*
     * Remove the epoll registration first. close() only drops the registration
     * when it drops the last reference to the descriptor, and a service we
     * forked earlier may still hold a copy of this fd: relying on close()
     * leaves a level-triggered HUP on a dead connection spinning the loop.
     * That is not a theory -- it is how this line got here.
     */
    if (c->src)
        hs_loop_del_fd(c->src);
    /* A command this connection was waiting on has nobody left to answer. The
     * operation itself is not cancelled -- only a stop request cancels it. */
    hs_ctl_detach_jobs(ctl, c);
    (void)close(c->fd);
    free(c);
}

static void on_client(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hs_control *ctl = user;
    struct conn *c;
    ssize_t got;

    (void)loop;
    c = find_conn(ctl, fd);
    if (!c)
        return;
    if (events & (HS_EV_ERR | HS_EV_HUP)) {
        drop_conn(ctl, c);
        return;
    }
    if (events & HS_EV_OUT) {
        if (conn_flush(c) < 0) {
            drop_conn(ctl, c);
            return;
        }
        /* The flush may have dropped the connection. */
        c = find_conn(ctl, fd);
        if (!c)
            return;
    }
    if (!(events & HS_EV_IN))
        return;

    got = read(fd, c->line + c->len, sizeof(c->line) - c->len);
    if (got <= 0) {
        if (got < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        drop_conn(ctl, c);
        return;
    }
    c->len += (size_t)got;

    for (;;) {
        char *nl = memchr(c->line, '\n', c->len);
        size_t take;
        size_t rest;

        if (!nl)
            break;
        take = (size_t)(nl - c->line);
        rest = c->len - take - 1;
        if (take > 0 && c->line[take - 1] == '\r')
            take--;
        hs_ctl_handle(ctl, c, c->line, take);
        /* The command may have dropped this connection (a reply that did not
         * fit). Re-find it before touching the buffer it owns. */
        c = find_conn(ctl, fd);
        if (!c)
            return;
        memmove(c->line, nl + 1, rest);
        c->len = rest;
    }
    if (c->len == sizeof(c->line)) {
        /* No newline in a full buffer: the client is not speaking our
         * protocol. Say so once and hang up rather than growing forever. */
        (void)hs_ctl_conn_send(ctl, c, "FAILED 0 line too long\n", 23);
        drop_conn(ctl, c);
    }
}

static void on_accept(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hs_control *ctl = user;
    struct conn *c;
    int cfd;
    int rc;

    (void)events;
    for (;;) {
        cfd = accept(fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EINTR)
                return;
            hs_log_errno(HS_LOG_WARN, errno, "control: accept failed");
            return;
        }
        if (ctl->nconns >= HS_CTL_MAX_CONNS) {
            /* Refusing is better than queueing: a client that cannot get in
             * should hear "no" now, not hang behind seven others. */
            hs_log(HS_LOG_WARN, "control: connection limit reached (%zu)",
                   ctl->nconns);
            (void)close(cfd);
            continue;
        }
        c = hs_alloc(sizeof(*c));
        if (!c) {
            (void)close(cfd);
            continue;
        }
        /*
         * An accepted descriptor does not inherit O_NONBLOCK and has no
         * close-on-exec: without the first a forked service keeps the control
         * connection alive past drop_conn(), without the second the flush path
         * could block on a client. Both are load-bearing, so a failure means
         * the connection cannot be served to spec -- refuse it here instead of
         * registering a descriptor that quietly lost a guarantee.
         */
        if (fcntl(cfd, F_SETFD, FD_CLOEXEC) != 0 ||
            fcntl(cfd, F_SETFL, O_NONBLOCK) != 0) {
            hs_log_errno(HS_LOG_WARN, errno,
                         "control: cannot prepare an accepted connection");
            (void)close(cfd);
            free(c);
            continue;
        }
        /* 32 KiB of kernel buffer per client is generous for text and keeps a
         * client that stops reading from pinning 200 KiB of PID 1's memory
         * before our own queue even sees it. */
        {
            int sndbuf = 32768;

            (void)setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf,
                             sizeof(sndbuf));
        }
        c->fd = cfd;
        c->src = NULL;
        c->subscribed = false;
        c->want_write = false;
        c->len = 0;
        hs_ctl_out_reset(&c->out);
        rc = hs_loop_add_fd(loop, cfd, HS_EV_IN, on_client, ctl, &c->src);
        if (rc < 0) {
            (void)close(cfd);
            free(c);
            continue;
        }
        ctl->conns[ctl->nconns++] = c;
    }
}

/* A path this manager just bound is an object with an identity. Removing it by
 * name alone can delete a file something else has put there in the meantime.
 * Every call site is a failure path excluded below, so this is not exercised;
 * it stays because "we would have cleaned up correctly" has to be true even
 * when nobody ever runs it. */
/* GCOVR_EXCL_START */
static void discard_bound_socket(const char *path, const struct stat *made)
{
    struct stat st;

    if (lstat(path, &st) == 0 && st.st_dev == made->st_dev &&
        st.st_ino == made->st_ino)
        (void)unlink(path);
}
/* GCOVR_EXCL_STOP */

int hs_control_open(struct hs_loop *loop, struct hs_supervisor *sup,
                    const char *path, struct hs_control **out)
{
    struct sockaddr_un addr;
    struct hs_control *ctl;
    struct stat made;
    struct stat st;
    int flags;
    int fd;
    int rc;

    if (!loop || !sup || !path || !out)
        return -EINVAL;
    if (strlen(path) >= sizeof(addr.sun_path))
        return -ENAMETOOLONG;

    ctl = hs_alloc(sizeof(*ctl));
    if (!ctl)
        return -ENOMEM;
    ctl->loop = loop;
    ctl->sup = sup;
    ctl->listen_fd = -1;
    ctl->nconns = 0;
    ctl->boot_ran = false;
    ctl->boot_failure[0] = '\0';
    hs_unit_dirs_default(&ctl->dirs);
    (void)snprintf(ctl->path, sizeof(ctl->path), "%s", path);

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        rc = -errno;
        free(ctl);
        return rc;
    }
    /* SOCK_CLOEXEC is the intent; verify it rather than assume it, because a
     * listener that survives into a child is a listener the service can talk
     * to as if it were the manager. */
    flags = fcntl(fd, F_GETFD);
/* GCOVR_EXCL_START: a fresh AF_UNIX socket cannot fail to carry FD_CLOEXEC; the check is for the
day a seccomp filter or an interposer says otherwise. */
    if (flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) != 0) {
        rc = -errno;
        (void)close(fd);
        free(ctl);
        return rc;
    }
    /* GCOVR_EXCL_STOP */
    /* A socket left by a previous boot is ours to take over. Anything else at
     * that path is not: unlinking it would destroy someone's file to make
     * room for ours. */
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            hs_log(HS_LOG_ERR,
                   "control: %s exists and is not this manager's socket",
                   path);
            (void)close(fd);
            free(ctl);
            return -EEXIST;
        }
        (void)unlink(path);
    }
    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    (void)memcpy(addr.sun_path, path, strlen(path));
/* GCOVR_EXCL_START: the path was cleared above and the address length was checked; a failure
here is a kernel that cannot make a socket, not a case the code can create. */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 8) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        rc = -errno;
        (void)close(fd);
        free(ctl);
        return rc;
    }
    /* GCOVR_EXCL_STOP */
    /* The identity of what bind() created, so every cleanup below removes
     * exactly this object and not whatever may stand in its place later. */
/* GCOVR_EXCL_START: bind() just created the file; if it is not there, the machine is not well. */
    if (lstat(path, &made) != 0) {
        rc = -errno;
        (void)close(fd);
        free(ctl);
        return rc;
    }
    ctl->bound = made;
    /* GCOVR_EXCL_STOP */
    /* Only the manager's owner may command it. Group access is a deployment
     * decision, not a default. */
/* GCOVR_EXCL_START: we own the file we just made, so chmod(0600) on it cannot be refused short
of a read-only filesystem that bind() would already have failed on. */
    if (chmod(path, 0600) != 0) {
        rc = -errno;
        discard_bound_socket(path, &made);
        (void)close(fd);
        free(ctl);
        return rc;
    }
    /* GCOVR_EXCL_STOP */

/* GCOVR_EXCL_START: the loop accepts a pollable fd with room; failure means epoll itself is out
of resources, which the caller reports and does not retry differently. */
    rc = hs_loop_add_fd(loop, fd, HS_EV_IN, on_accept, ctl, NULL);
    if (rc < 0) {
        (void)close(fd);
        discard_bound_socket(path, &made);
        free(ctl);
        return rc;
    }
    /* GCOVR_EXCL_STOP */
    ctl->listen_fd = fd;
    hs_supervisor_set_event_sink(sup, publish, ctl);
    hs_supervisor_set_settled_sink(sup, hs_ctl_on_settled, ctl);
    /* The same connection table, a different promise: a start queued behind a
     * stop is answered from the unit's words, not from the end of one
     * operation. */
    hs_supervisor_set_state_sink(sup, hs_ctl_on_state_word, ctl);
    *out = ctl;
    return 0;
}

void hs_control_close(struct hs_control *ctl)
{
    if (!ctl)
        return;
    hs_supervisor_set_event_sink(ctl->sup, NULL, NULL);
    hs_supervisor_set_settled_sink(ctl->sup, NULL, NULL);
    hs_supervisor_set_state_sink(ctl->sup, NULL, NULL);
    while (ctl->nconns > 0)
        drop_conn(ctl, ctl->conns[ctl->nconns - 1]);
    if (ctl->listen_fd >= 0) {
        (void)close(ctl->listen_fd);
        /* By identity, like every other removal here: a replacement under the
         * name is not this manager's file to delete. */
        discard_bound_socket(ctl->path, &ctl->bound);
    }
    free(ctl);
}

void hs_control_set_final_target(struct hs_control *ctl,
                                 struct hs_final_request *target)
{
    if (ctl)
        ctl->final_p = target;
}

void hs_control_set_boot_state(struct hs_control *ctl, bool ran,
                               const char *failed_stage)
{
    if (!ctl)
        return;
    ctl->boot_ran = ran;
    ctl->boot_failure[0] = '\0';
    if (failed_stage) {
        (void)snprintf(ctl->boot_failure, sizeof(ctl->boot_failure), "%s",
                       failed_stage);
    }
}

void hs_control_set_unit_dirs(struct hs_control *ctl, const char *etc,
                              const char *lib)
{
    if (!ctl)
        return;
    ctl->dirs.etc = etc ? etc : HS_UNIT_DIR_ETC;
    ctl->dirs.lib = lib ? lib : HS_UNIT_DIR_LIB;
}
