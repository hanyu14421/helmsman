/*
 * Ready=notify: the readiness channel.
 *
 * A datagram socket whose path goes to the child in $NOTIFY_SOCKET. The
 * program writes "READY=1\n" when it is actually serving; until then the
 * service is STARTING and the start budget is running. This is the third of
 * the three readiness meanings in DESIGN 10.1 -- the fork returned (simple),
 * the program exited (oneshot), the program said so (here) -- and the only one
 * where "up" is the program's opinion.
 *
 * Credentials are checked, not trusted: SO_PASSCRED puts the sender's pid in
 * the control message, and a READY that does not come from the service's own
 * pid is logged and dropped. Otherwise anything on the machine that can guess
 * a path could declare a service up. The check is the cheap half of what
 * systemd does with cgroup membership, and it is enough for the failure that
 * actually happens: a stale or confused process, not an attacker.
 */
#include "helmsman/compat.h"
#include "helmsman/cred.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"
#include "helmsman/service.h"
#include "helmsman/supervise.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "supervisor-internal.h"

/* One datagram is a page of KEY=VALUE lines; anything longer is not our
 * protocol, and truncating it is friendlier than refusing to read. */
#define HS_NOTIFY_MAX 4096

/*
 * SO_PASSCRED and SCM_CREDENTIALS are Linux ABI, but glibc only exposes them
 * under _GNU_SOURCE and musl only under _GNU_SOURCE too -- and we do not take
 * it (see the pipe2 note in proc.c). The numbers are the same on every
 * architecture we support, and the struct is the kernel's, not the libc's.
 */
#ifndef SO_PASSCRED
#define SO_PASSCRED 16
#endif
#ifndef SCM_CREDENTIALS
#define SCM_CREDENTIALS 0x02
#endif
struct hs_ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};

/* The sender has to be the service, proven by the kernel rather than by the
 * message: no credentials, a non-positive pid, or another pid are all the same
 * answer. Kept as a function because "which sender counts" is the part worth
 * testing without a loop. */
bool hs_notify_peer_ok(bool have_cred, pid_t peer, pid_t want)
{
    return have_cred && peer > 0 && peer == want;
}

static void report_ready(struct hs_service *svc)
{
    int rc = hs_state_apply(&svc->rt, HS_EV_STARTED, NULL);

    /* Let the table decide, so "already ready" is not read here as "wrong":
     * a daemon that notifies twice is behaving normally, and a warning for it
     * is the log learning to lie about the state machine. */
    if (rc == -EALREADY)
        return;
    if (rc != 0) {
        hs_log(HS_LOG_WARN, "service %s: READY=1 while %s, ignored", svc->name,
               hs_state_name(svc->rt.state));
        return;
    }
    hs_log(HS_LOG_NOTICE, "service %s: ready", svc->name);
    /* Ready is the moment the start-up commands have something to talk to. */
    if (hs_start_post_begin(svc) < 0)
        hs_start_post_fail(svc, NULL);
    (void)hs_service_watchdog_arm(svc);
    hs_supervisor_report_state(svc);
    hs_deps_notify(svc->sup);
    hs_supervisor_maybe_quit(svc->sup);
}

static void handle_line(struct hs_service *svc, const char *line, size_t len)
{
    if (len == 7 && memcmp(line, "READY=1", 7) == 0) {
        report_ready(svc);
        return;
    }
    if (len == 10 && memcmp(line, "WATCHDOG=1", 10) == 0) {
        /* Silence is the signal, so a ping is worth remembering and nothing
         * else: no state change, no log line per interval. */
        hs_service_watchdog_ping(svc);
        return;
    }
    if (len > 7 && memcmp(line, "STATUS=", 7) == 0) {
        /* Truncated to what the log can show on one line: a status string is
         * for a human reading `status`, not for state. */
        char shown[128];

        (void)snprintf(shown, sizeof(shown), "%.*s", (int)(len - 7),
                       line + 7);
        hs_log(HS_LOG_NOTICE, "service %s: %s", svc->name, shown);
        return;
    }
    /* RELOADING=, STOPPING=, ERRNO=, MAINPID=: not in this protocol level.
     * Ignored rather than refused -- a client that speaks more of it than we
     * do is still a correct client. */
}

/* How many datagrams one readiness callback reads before going back to the
 * event loop. A service is free to write as fast as it likes; without a
 * budget, one that never stops writing keeps PID 1 in this loop and every
 * other unit waits. The descriptor is level-triggered, so stopping early
 * costs one more pass of epoll_wait and loses nothing. */
#define HS_NOTIFY_DRAIN_MAX 64

bool hs_notify_next_line(const char *buf, size_t len, size_t *off,
                         const char **line, size_t *line_len)
{
    size_t start = *off;
    size_t seg;
    const char *nl;

    if (start >= len)
        return false;
    nl = memchr(buf + start, '\n', len - start);
    /* Consumed: the segment and its newline, if it has one. */
    seg = nl ? (size_t)(nl - (buf + start)) + 1 : len - start;
    *line = buf + start;
    *line_len = nl ? seg - 1 : seg;
    /* A \r before the newline is part of the line ending, not of the line. */
    if (*line_len > 0 && (*line)[*line_len - 1] == '\r')
        (*line_len)--;
    /* The advance counts what was consumed, which includes the \r: the two
     * numbers are equal only when there was nothing to strip. */
    *off = start + seg;
    return true;
}

static void on_notify(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hs_service *svc = user;
    unsigned budget = HS_NOTIFY_DRAIN_MAX;

    (void)loop;
    (void)events;
    for (;;) {
        if (budget-- == 0)
            return;
        char buf[HS_NOTIFY_MAX + 1];
        char cbuf[CMSG_SPACE(sizeof(struct hs_ucred))];
        struct iovec iov;
        struct msghdr msg;
        struct cmsghdr *cm;
        struct hs_ucred cred;
        bool have_cred = false;
        ssize_t got;
        size_t off = 0;

        (void)memset(&msg, 0, sizeof(msg));
        iov.iov_base = buf;
        iov.iov_len = HS_NOTIFY_MAX;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        got = recvmsg(fd, &msg, MSG_DONTWAIT);
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            if (errno == EINTR)
                continue;
            hs_log_errno(HS_LOG_WARN, errno, "service %s: notify socket",
                         svc->name);
            return;
        }
        if (got == 0)
            return; /* an empty datagram is nothing to say */
        buf[got] = '\0';

        /* One control message is all the kernel sends back when SO_PASSCRED
         * is on, so walking the chain with CMSG_NXTHDR() buys nothing -- and
         * that macro compares a size_t against a ptrdiff_t under musl, which
         * is a -Wsign-compare error there and not on glibc. */
        cm = CMSG_FIRSTHDR(&msg);
        if (cm && cm->cmsg_level == SOL_SOCKET &&
            cm->cmsg_type == SCM_CREDENTIALS) {
            (void)memcpy(&cred, CMSG_DATA(cm), sizeof(cred));
            have_cred = true;
        }
        /* Fail closed. SO_PASSCRED is set on this socket, so the kernel
         * attaches credentials to every message; a message without them is
         * not a message from the service, whatever it says. */
        if (!hs_notify_peer_ok(have_cred, have_cred ? cred.pid : 0, svc->pid)) {
            if (!have_cred)
                hs_log(HS_LOG_WARN,
                       "service %s: readiness message without credentials, "
                       "ignored",
                       svc->name);
            else
                hs_log(HS_LOG_WARN,
                       "service %s: readiness from pid %ld, not the service, "
                       "ignored",
                       svc->name, (long)cred.pid);
            continue;
        }

        for (;;) {
            const char *start;
            size_t len;

            if (!hs_notify_next_line(buf, (size_t)got, &off, &start, &len))
                break;
            if (len > 0)
                handle_line(svc, start, len);
        }
    }
}

/*
 * Who may write to the channel. `Ready=notify` with `User=` used to be a
 * guaranteed start timeout: the socket was root-owned 0600, the service ran as
 * somebody else, and every READY=1 was refused with EACCES until the budget
 * ran out. The socket says "this pid is up", so it belongs to the pid's
 * identity, not to root's.
 *
 * Resolution happens here, in the parent, for the same reason cred.c resolves
 * there: a name that does not exist has to be a log line and a failed start,
 * not an errno nobody reads.
 */
static int notify_owner(struct hs_service *svc)
{
    struct hs_cred cred;
    char err[128];
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    int rc;

    if (svc->cfg.exec_user || svc->cfg.exec_group) {
        err[0] = '\0';
        rc = hs_cred_resolve(svc->cfg.exec_user, svc->cfg.exec_group, &cred,
                             err, sizeof(err));
        if (rc == 0) {
            if (cred.drop_user)
                uid = cred.uid;
            if (cred.drop_group)
                gid = cred.gid;
            if (geteuid() == 0 && (uid != (uid_t)-1 || gid != (gid_t)-1) &&
                chown(svc->notify_path, uid, gid) != 0)
                return -errno;
        }
        /* A name that does not resolve fails this start later, with the name
         * in the message. The channel staying root-owned is the honest state
         * until then. */
    }
    if (chmod(svc->notify_path, 0600) != 0)
        return -errno;
    return 0;
}

/* The stale file under this name may also be one this manager handed to the
 * unit's identity on a previous start; that one is still ours to replace. */
static int hs_notify_clear(struct hs_service *svc)
{
    struct hs_cred cred;
    char err[128];

    if ((svc->cfg.exec_user || svc->cfg.exec_group) &&
        hs_cred_resolve(svc->cfg.exec_user, svc->cfg.exec_group, &cred, err,
                        sizeof(err)) == 0 &&
        cred.drop_user)
        return hs_socket_file_clear_owned(svc->notify_path, cred.uid);
    return hs_socket_file_clear(svc->notify_path);
}

int hs_notify_open(struct hs_service *svc)
{
    struct sockaddr_un addr;
    size_t path_len;
    int one = 1;
    int fd;
    int rc;

    if (!svc)
        return -EINVAL;
    if (mkdir(svc->sup->notify_dir, 0755) != 0 && errno != EEXIST)
        return -errno;
    if (snprintf(svc->notify_path, sizeof(svc->notify_path), "%s/%s",
                 svc->sup->notify_dir, svc->name) >=
        (int)sizeof(svc->notify_path))
        return -ENAMETOOLONG;
    path_len = strlen(svc->notify_path);
    if (path_len >= sizeof(addr.sun_path))
        return -ENAMETOOLONG;
    /* A path left by a previous generation is ours to reuse: it cannot be
     * bound twice, and refusing to start over a stale socket would make the
     * first crash permanent. Ours means a socket owned by this manager -- the
     * same rule the listener files already follow, and for the same reason: a
     * regular file, a directory or someone else's socket under this name is a
     * collision to report, not a thing for PID 1 to delete. */
    rc = hs_notify_clear(svc);
    if (rc == -EEXIST) {
        hs_log(HS_LOG_ERR,
               "service %s: %s is not a socket this manager owns, refusing "
               "to replace it",
               svc->name, svc->notify_path);
        return rc;
    }
    if (rc < 0)
        return rc;

    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) != 0) {
        int err_save = errno;

        (void)close(fd);
        return -err_save;
    }
    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    (void)memcpy(addr.sun_path, svc->notify_path, path_len + 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err_save = errno;

        (void)close(fd);
        return -err_save;
    }
    /* Who may write here is decided by User=: the socket is created root-owned
     * and then handed to the unit's own identity, or the service could not
     * reach the door that tells the manager it is up. */
    rc = notify_owner(svc);
    if (rc != 0) {
        (void)close(fd);
        (void)hs_socket_file_clear(svc->notify_path);
        return rc;
    }
    /* What this run created, kept for the close: the name can be replaced
     * while the unit runs, and removing the replacement would delete a file
     * that was never ours. */
    rc = hs_socket_file_identify(svc->notify_path, &svc->notify_dev,
                                 &svc->notify_ino);
    if (rc != 0) {
        (void)close(fd);
        return rc;
    }
    svc->notify_fd = fd;
    return 0;
}

int hs_notify_watch(struct hs_service *svc)
{
    if (!svc || svc->notify_fd < 0)
        return -EINVAL;
    return hs_loop_add_fd(svc->sup->loop, svc->notify_fd, HS_EV_IN, on_notify,
                          svc, &svc->notify_src);
}

void hs_notify_close(struct hs_service *svc)
{
    if (!svc)
        return;
    if (svc->notify_src) {
        hs_loop_del_fd(svc->notify_src);
        svc->notify_src = NULL;
    }
    if (svc->notify_fd >= 0) {
        (void)close(svc->notify_fd);
        svc->notify_fd = -1;
    }
    if (svc->notify_path[0] != '\0') {
        /* Only while the name still means the socket this generation bound:
         * anything else under it belongs to somebody who put it there. */
        hs_socket_file_remove(svc->notify_path, svc->notify_dev,
                              svc->notify_ino);
        svc->notify_path[0] = '\0';
    }
}
