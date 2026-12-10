/*
 * The control socket: accept connections, read one command per line, answer
 * one line back.
 *
 * Every command here is synchronous: the reply is the outcome. The "<id>" in
 * the protocol exists so that a future asynchronous verb can be added without
 * changing the wire format, but nothing needs it yet, and inventing an
 * ACCEPTED/DONE dance with no asynchronous work behind it would be a promise
 * the implementation does not keep.
 *
 * State changes are executed through the same supervisor calls the manager
 * itself uses (start_with_deps, stop), so a client cannot reach a state the
 * manager would not reach on its own.
 */
#include "helmsman/compat.h"
#include "helmsman/control.h"
#include "helmsman/install.h"
#include "helmsman/log.h"
#include "helmsman/loop.h"
#include "helmsman/service.h"
#include "helmsman/strerror.h"
#include "helmsman/supervise.h"
#include "helmsman/version.h"

#include <fcntl.h>

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define HS_CTL_MAX_CONNS 8

struct conn {
    int fd;
    struct hs_loop_source *src;
    bool greeted;
    size_t len;
    char line[HS_CTL_LINE_MAX];
};

struct hs_control {
    struct hs_loop *loop;
    struct hs_supervisor *sup;
    int listen_fd;
    struct conn *conns[HS_CTL_MAX_CONNS];
    size_t nconns;
    char path[108];
    struct hs_unit_dirs dirs;
};

static void on_client(struct hs_loop *loop, int fd, uint32_t events, void *user);
static void on_accept(struct hs_loop *loop, int fd, uint32_t events, void *user);
static void drop_conn(struct hs_control *ctl, struct conn *c);

/* One decoded chunk per DATA line; 96 raw bytes is at most 384 escaped ones,
 * which leaves room for "DATA <id> " and the newline inside the line buffer. */
#define HS_CATLOG_CHUNK 96
/* What a client gets when it does not ask for a size: enough to see a crash,
 * not enough to fill a terminal. */
#define HS_CATLOG_DEFAULT 4096

static const char *state_word(const struct hs_service *svc)
{
    if (svc->rt.state == HS_SVC_STOPPED && hs_state_is_failed(&svc->rt))
        return "failed";
    return hs_state_name(svc->rt.state);
}

/*
 * Writes a whole reply. A short write or EAGAIN on a blocking socket is not
 * something we can act on -- the client is gone or the kernel buffer is full
 * -- but the return value must still be consumed: glibc marks write()
 * warn_unused_result, and (void) does not silence that under -Werror.
 */
static void send_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        off += (size_t)n;
    }
}

/* Appends without ever writing past the end; returns false when full. */
static bool append(char *buf, size_t cap, size_t *used, const char *text)
{
    size_t n = strlen(text);

    if (*used + n + 1 > cap)
        return false;
    memcpy(buf + *used, text, n);
    *used += n;
    buf[*used] = '\0';
    return true;
}

static void format_list(struct hs_control *ctl, char *out, size_t cap)
{
    size_t used = 0;
    size_t i;
    size_t written = 0;

    out[0] = '\0';
    for (i = 0; i < hs_supervisor_service_count(ctl->sup); i++) {
        const struct hs_service *svc = hs_supervisor_service_at(ctl->sup, i);
        char item[128];
        int n;

        if (!svc)
            continue;
        n = snprintf(item, sizeof(item), "%s%s=%s", written ? ";" : "",
                     svc->name, state_word(svc));
        if (n < 0)
            break;
        if (!append(out, cap, &used, item))
            break;
        written++;
    }
    if (written == 0)
        (void)snprintf(out, cap, "none");
}

static void format_env(struct hs_control *ctl, char *out, size_t cap)
{
    size_t used = 0;
    size_t i;
    size_t written = 0;

    out[0] = '\0';
    for (i = 0; i < hs_supervisor_env_count(ctl->sup); i++) {
        const char *entry = hs_supervisor_env_at(ctl->sup, i);
        char item[HS_ENV_NAME_MAX + HS_ENV_VALUE_MAX + 4];
        int n;

        if (!entry)
            continue;
        n = snprintf(item, sizeof(item), "%s%s", written ? ";" : "", entry);
        if (n < 0)
            break;
        if (!append(out, cap, &used, item))
            break;
        written++;
    }
    if (written == 0)
        (void)snprintf(out, cap, "none");
}

static bool do_start(struct hs_control *ctl, const char *name, char *why,
                     size_t whycap)
{
    struct hs_service *svc = hs_supervisor_find(ctl->sup, name);
    int rc;

    if (!svc) {
        (void)snprintf(why, whycap, "no such unit");
        return false;
    }
    rc = hs_supervisor_start_with_deps(ctl->sup, svc);
    if (rc == -EAGAIN) {
        (void)snprintf(why, whycap, "waiting for dependencies");
        return false;
    }
    if (hs_state_is_failed(&svc->rt)) {
        (void)snprintf(why, whycap, "dependency failed");
        return false;
    }
    if (rc < 0 && rc != -EBUSY) {
        (void)hs_strerror(-rc, why, whycap);
        return false;
    }
    return true;
}

static void handle(struct hs_control *ctl, struct conn *c, const char *line,
                   size_t len)
{
    struct hs_ctl_request req;
    char err[96];
    char reply[HS_CTL_LINE_MAX];
    char payload[HS_CTL_LINE_MAX];
    int n = 0;
    int rc;

    rc = hs_ctl_parse(line, len, &req, err, sizeof(err));
    if (rc < 0) {
        n = hs_ctl_reply_failed(reply, sizeof(reply), 0, err);
        if (n > 0)
            send_all(c->fd, reply, (size_t)n);
        return;
    }

    if (req.verb == HS_CTL_HELLO) {
        if (req.id != HS_CTL_PROTOCOL) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), 0,
                                    "unsupported protocol version");
        } else {
            c->greeted = true;
            n = hs_ctl_reply_hello(reply, sizeof(reply));
        }
        if (n > 0)
            send_all(c->fd, reply, (size_t)n);
        return;
    }

    switch (req.verb) {
    case HS_CTL_LIST:
        format_list(ctl, payload, sizeof(payload));
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_STATUS: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        char install[16];

        hs_unit_install_state(&ctl->dirs, svc->name, install, sizeof(install));
        (void)snprintf(payload, sizeof(payload),
                       "%s %s %s pid=%ld restarts=%u install=%s", svc->name,
                       state_word(svc), hs_stop_reason_name(svc->rt.reason),
                       (long)svc->pid, svc->rt.restarts, install);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_START:
        n = do_start(ctl, req.arg, payload, sizeof(payload))
                ? hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok")
                : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_STOP:
    case HS_CTL_RESTART: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        (void)hs_supervisor_stop(ctl->sup, svc);
        if (req.verb == HS_CTL_RESTART && !do_start(ctl, req.arg, payload,
                                                    sizeof(payload))) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_SIGNAL: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        int sig = hs_ctl_signal_number(req.rest);
        int src;

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        if (sig == 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "unknown signal");
            break;
        }
        src = hs_supervisor_signal(ctl->sup, svc, sig);
        if (src == -ESRCH) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "not running");
            break;
        }
        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        (void)snprintf(payload, sizeof(payload), "%s signal %d", svc->name, sig);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_SETENV: {
        int src = hs_supervisor_setenv(ctl->sup, req.rest);

        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_UNSETENV: {
        int src = hs_supervisor_unsetenv(ctl->sup, req.arg);

        if (src < 0) {
            (void)hs_strerror(-src, payload, sizeof(payload));
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_ENV:
        format_env(ctl, payload, sizeof(payload));
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_LOAD: {
        struct hs_diag_list diags;
        char name[HS_SERVICE_NAME_MAX];

        hs_diag_init(&diags);
        if (hs_supervisor_load_file(ctl->sup, req.arg, &diags, payload,
                                    sizeof(payload)) != 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        hs_unit_name_from_path(req.arg, name, sizeof(name));
        (void)snprintf(payload, sizeof(payload), "loaded %s", name);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_UNLOAD: {
        int src = hs_supervisor_unload(ctl->sup, req.arg, payload,
                                       sizeof(payload));

        if (src < 0) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
            break;
        }
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "ok");
        break;
    }
    case HS_CTL_ENABLE: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        int src;

        if (!svc) {
            /* Enable reads WantedBy= from the unit, so the unit has to be
             * loaded: a name we do not know is not an install request we can
             * fulfil half way. */
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                    "no such unit (load it first)");
            break;
        }
        src = hs_unit_enable(&ctl->dirs, svc->name, &svc->cfg.wanted_by, payload,
                             sizeof(payload));
        n = src == 0 ? hs_ctl_reply_done(reply, sizeof(reply), req.id, payload)
                     : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_DISABLE:
    case HS_CTL_MASK:
    case HS_CTL_UNMASK: {
        int src;

        if (req.verb == HS_CTL_DISABLE)
            src = hs_unit_disable(&ctl->dirs, req.arg, payload, sizeof(payload));
        else if (req.verb == HS_CTL_MASK)
            src = hs_unit_mask(&ctl->dirs, req.arg, payload, sizeof(payload));
        else
            src = hs_unit_unmask(&ctl->dirs, req.arg, payload, sizeof(payload));
        n = src == 0 ? hs_ctl_reply_done(reply, sizeof(reply), req.id, payload)
                     : hs_ctl_reply_failed(reply, sizeof(reply), req.id, payload);
        break;
    }
    case HS_CTL_RELOAD: {
        char summary[192] = "";

        (void)hs_supervisor_reload_dirs(ctl->sup, &ctl->dirs, summary,
                                        sizeof(summary));
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, summary);
        break;
    }
    case HS_CTL_CATLOG: {
        struct hs_service *svc = hs_supervisor_find(ctl->sup, req.arg);
        char raw[4096];
        char esc[HS_CTL_LINE_MAX];
        char dline[HS_CTL_LINE_MAX];
        char summary[128];
        uint64_t dropped = 0;
        size_t limit;
        unsigned long want = HS_CATLOG_DEFAULT;
        size_t got;
        size_t off;

        if (!svc) {
            n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "no such unit");
            break;
        }
        if (req.rest[0] != '\0') {
            char *endp = NULL;
            unsigned long asked = strtoul(req.rest, &endp, 10);

            if (!endp || *endp != '\0' || asked == 0) {
                n = hs_ctl_reply_failed(reply, sizeof(reply), req.id,
                                        "byte count must be a positive number");
                break;
            }
            if (asked < want)
                want = asked;
        }
        /* One spare byte: the tail is always terminated, so asking for N bytes
         * has to give the ring N + 1 to write one of them as the terminator. */
        limit = want + 1 <= sizeof(raw) ? want + 1 : sizeof(raw);
        got = hs_supervisor_catlog(ctl->sup, svc->name, raw, limit, &dropped);
        /* Always at least one DATA line, even an empty one: it is how the
         * client knows this answer is a stream and that its tail summary is
         * not the log itself. */
        if (got == 0) {
            int rc2 = hs_ctl_reply_data(dline, sizeof(dline), req.id, "");

            if (rc2 > 0)
                send_all(c->fd, dline, (size_t)rc2);
        }
        for (off = 0; off < got; off += HS_CATLOG_CHUNK) {
            size_t take = got - off < HS_CATLOG_CHUNK ? got - off : HS_CATLOG_CHUNK;
            int rc2;

            if (hs_ctl_escape(esc, sizeof(esc), raw + off, take) == 0)
                break;
            rc2 = hs_ctl_reply_data(dline, sizeof(dline), req.id, esc);
            if (rc2 <= 0)
                break;
            send_all(c->fd, dline, (size_t)rc2);
        }
        (void)snprintf(summary, sizeof(summary), "%zu bytes, %llu dropped", got,
                       (unsigned long long)dropped);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, summary);
        break;
    }
    case HS_CTL_VERSION:
        (void)snprintf(payload, sizeof(payload), "helmsman %s protocol %u",
                       HS_VERSION, HS_CTL_PROTOCOL);
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, payload);
        break;
    case HS_CTL_SHUTDOWN:
        n = hs_ctl_reply_done(reply, sizeof(reply), req.id, "shutting down");
        if (n > 0)
            send_all(c->fd, reply, (size_t)n);
        hs_supervisor_set_quit_when_idle(ctl->sup, true);
        hs_supervisor_shutdown(ctl->sup);
        return;
    case HS_CTL_HELLO:
    case HS_CTL_UNKNOWN:
        n = hs_ctl_reply_failed(reply, sizeof(reply), req.id, "unknown command");
        break;
    }
    if (n > 0)
        send_all(c->fd, reply, (size_t)n);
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
    (void)close(c->fd);
    free(c);
}

static void on_client(struct hs_loop *loop, int fd, uint32_t events, void *user)
{
    struct hs_control *ctl = user;
    struct conn *c = NULL;
    size_t i;
    ssize_t got;

    (void)loop;
    for (i = 0; i < ctl->nconns; i++) {
        if (ctl->conns[i]->fd == fd) {
            c = ctl->conns[i];
            break;
        }
    }
    if (!c)
        return;
    if (events & (HS_EV_ERR | HS_EV_HUP)) {
        drop_conn(ctl, c);
        return;
    }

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
        handle(ctl, c, c->line, take);
        memmove(c->line, nl + 1, rest);
        c->len = rest;
    }
    if (c->len == sizeof(c->line)) {
        /* No newline in a full buffer: the client is not speaking our
         * protocol. Say so once and hang up rather than growing forever. */
        send_all(fd, "FAILED 0 line too long\n", 23);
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
        /* An accepted descriptor does not inherit O_NONBLOCK and has no
         * close-on-exec: without this a forked service keeps the control
         * connection alive and see drop_conn(). */
        (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
        c->fd = cfd;
        c->src = NULL;
        c->len = 0;
        c->greeted = false;
        rc = hs_loop_add_fd(loop, cfd, HS_EV_IN, on_client, ctl, &c->src);
        if (rc < 0) {
            (void)close(cfd);
            free(c);
            continue;
        }
        ctl->conns[ctl->nconns++] = c;
    }
}

int hs_control_open(struct hs_loop *loop, struct hs_supervisor *sup,
                    const char *path, struct hs_control **out)
{
    struct sockaddr_un addr;
    struct hs_control *ctl;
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
    hs_unit_dirs_default(&ctl->dirs);
    (void)snprintf(ctl->path, sizeof(ctl->path), "%s", path);

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        rc = -errno;
        free(ctl);
        return rc;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)unlink(path); /* a stale socket from a previous boot */
    (void)memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    (void)memcpy(addr.sun_path, path, strlen(path));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 8) != 0 ||
        fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
        rc = -errno;
        (void)close(fd);
        free(ctl);
        return rc;
    }
    /* Only the manager's owner may command it. Group access is a deployment
     * decision, not a default. */
    (void)chmod(path, 0600);

    rc = hs_loop_add_fd(loop, fd, HS_EV_IN, on_accept, ctl, NULL);
    if (rc < 0) {
        (void)close(fd);
        (void)unlink(path);
        free(ctl);
        return rc;
    }
    ctl->listen_fd = fd;
    *out = ctl;
    return 0;
}

void hs_control_close(struct hs_control *ctl)
{
    if (!ctl)
        return;
    while (ctl->nconns > 0)
        drop_conn(ctl, ctl->conns[ctl->nconns - 1]);
    if (ctl->listen_fd >= 0) {
        (void)close(ctl->listen_fd);
        (void)unlink(ctl->path);
    }
    free(ctl);
}

void hs_control_set_unit_dirs(struct hs_control *ctl, const char *etc,
                              const char *lib)
{
    if (!ctl)
        return;
    ctl->dirs.etc = etc ? etc : HS_UNIT_DIR_ETC;
    ctl->dirs.lib = lib ? lib : HS_UNIT_DIR_LIB;
}
