/*
 * .socket units: the manager owns the listening descriptor, and the first
 * connection starts the service of the same name.
 *
 * The descriptor is passed to that service, not accepted here: with
 * Accept=no the service itself accepts, and $LISTEN_FDS is the only way it
 * learns which descriptor it inherited. Accept=yes (one instance per
 * connection) is deliberately absent -- it is a different execution model,
 * not a flag.
 */
#include "supervisor-internal.h"

#include "helmsman/install.h"
#include "helmsman/loop.h"
#include "helmsman/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define HS_SOCK_BACKLOG 64

/*
 * Three socket options the kernel has always had and neither libc exposes
 * without _GNU_SOURCE, which this project does not take (see the SO_PASSCRED
 * note in notify.c). These are the asm-generic numbers, shared by every
 * architecture the project builds for -- x86_64, i386 and aarch64.
 */
#ifndef SO_REUSEPORT
#define SO_REUSEPORT 15
#endif
#ifndef SO_PASSCRED
#define SO_PASSCRED 16
#endif
#ifndef IP_FREEBIND
#define IP_FREEBIND 15
#endif
#ifndef IPV6_FREEBIND
#define IPV6_FREEBIND 78
#endif

/* "sshd.socket" starts "sshd.service". The suffix is the whole coupling: a
 * socket unit names its service by being named after it. */
/* A name or a number, the way systemd takes both. getpwnam is not reentrant,
 * but there is one thread here and nothing else reads the password database
 * while a socket is being bound. */
static int resolve_id(const char *text, bool group, unsigned *out)
{
    char *end = NULL;
    unsigned long v;

    if (!text || !text[0])
        return -EINVAL;
    if (text[0] >= '0' && text[0] <= '9') {
        errno = 0;
        v = strtoul(text, &end, 10);
        /* A number the field cannot hold is not an id: refusing it here is
         * better than handing chown a truncated uid. */
        if (errno != 0 || v > 0xfffffffeUL)
            return -ERANGE;
        if (end && *end == '\0') {
            *out = (unsigned)v;
            return 0;
        }
    }
    if (group) {
        struct group *g = getgrnam(text);

        if (!g)
            return -ENOENT;
        *out = (unsigned)g->gr_gid;
        return 0;
    }
    {
        struct passwd *p = getpwnam(text);

        if (!p)
            return -ENOENT;
        *out = (unsigned)p->pw_uid;
    }
    return 0;
}

void hs_socket_service_name(const char *sock_name, char *buf, size_t cap)
{
    size_t len = sock_name ? strlen(sock_name) : 0;
    size_t suffix = strlen(HS_UNIT_SUFFIX_SOCKET);

    if (len > suffix && strcmp(sock_name + len - suffix,
                               HS_UNIT_SUFFIX_SOCKET) == 0)
        len -= suffix;
    if (cap == 0)
        return;
    if (len >= cap)
        len = cap - 1;
    memcpy(buf, sock_name, len);
    buf[len] = '\0';
    (void)snprintf(buf + len, cap - len, "%s", HS_UNIT_SUFFIX);
}

/* The other direction: "sshd.service" is served by "sshd.socket". Unit names
 * keep their suffix, so both directions have to strip the one they know. */

/* What a connection starts: Service= if it was written, otherwise the
 * service of the same name. Exported for `list-sockets`, which needs the same
 * answer without starting anything. */
void hs_socket_target_name(const struct hs_service *svc, char *buf, size_t cap)
{
    if (svc->cfg.service && svc->cfg.service[0]) {
        /* A bare name means the service of that name, the same rule every
         * other place that takes a unit name follows. */
        if (!hs_unit_name_normalize(svc->cfg.service, buf, cap))
            (void)snprintf(buf, cap, "%s", svc->cfg.service);
        return;
    }
    hs_socket_service_name(svc->name, buf, cap);
    if (svc->cfg.accept_connections) {
        /* `foo.socket` with Accept=yes starts `foo@.service`: every connection
         * is its own generation, so the unit it starts is the template, not a
         * single instance of it. */
        size_t n = strlen(buf);
        size_t suffix = strlen(HS_UNIT_SUFFIX);

        if (n > suffix && strcmp(buf + n - suffix, HS_UNIT_SUFFIX) == 0) {
            (void)snprintf(buf + n - suffix, cap - (n - suffix), "@%s",
                           HS_UNIT_SUFFIX);
        }
    }
}

/* Does this socket unit start that service? Unit names stop being enough when
 * Service= is in play, so both directions ask this. */
static bool starts(const struct hs_service *sock, const char *name)
{
    char target[HS_SERVICE_NAME_MAX];

    if (sock->cfg.kind != HS_UNIT_SOCKET)
        return false;
    hs_socket_target_name(sock, target, sizeof(target));
    return strcmp(target, name) == 0;
}

/* Does this socket serve that unit -- including an instance of the template
 * it names? `foo@3.service` is served by the socket that names `foo@.service`. */
static bool serves(const struct hs_service *sock, const char *name)
{
    char tmpl[HS_SERVICE_NAME_MAX];

    if (starts(sock, name))
        return true;
    if (!hs_unit_template_of_instance(name, tmpl, sizeof(tmpl)))
        return false;
    return starts(sock, tmpl);
}

static int bind_unix(const char *path, int type,
                     const struct hs_socket_opts *opts, int *out,
                     dev_t *odev, ino_t *oino)
{
    dev_t dev = 0;
    ino_t ino = 0;
    struct sockaddr_un sa;
    bool abstract = path[0] == '@';
    size_t len = strlen(path);
    int fd;

    if (abstract)
        path++, len--;
    if (len + 1 > sizeof(sa.sun_path))
        return -ENAMETOOLONG;
    fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (abstract) {
        /* The abstract namespace has no file to unlink and no mode to set;
         * the leading NUL is the address, so it cannot collide with a path. */
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path, len);
    } else {
        /* A socket file left by a previous run makes bind fail with
         * EADDRINUSE, and taking it over is the intent. Only what this
         * manager could have made is a leftover: a regular file, a symlink or
         * another user's socket is a collision, and deleting it to get our
         * way would be destroying someone else's file. */
        int rc = hs_socket_file_clear(path);

        if (rc != 0) {
            if (rc == -EEXIST)
                hs_socket_file_warn_foreign(path);
            (void)close(fd);
            return rc;
        }
        memcpy(sa.sun_path, path, len + 1);
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    if (!abstract) {
        /* From here on the name is this run's file, and only this file may be
         * removed on the way out. */
        int id_rc = hs_socket_file_identify(path, &dev, &ino);

        if (id_rc != 0) {
            (void)close(fd);
            return id_rc;
        }
        /* Ownership first, then the mode: chown clears the set-id bits, so
         * doing it the other way round would silently lose them. */
        if ((opts && opts->user) || (opts && opts->group)) {
            unsigned uid = (unsigned)-1;
            unsigned gid = (unsigned)-1;
            int rc = 0;

            if (opts->user)
                rc = resolve_id(opts->user, false, &uid);
            if (rc == 0 && opts->group)
                rc = resolve_id(opts->group, true, &gid);
            /* By path, not through fd: an AF_UNIX descriptor carries a sockfs
             * inode of its own, and fchown/fchmod on it leaves the mode and
             * owner that path resolution sees untouched (checked on Linux:
             * fstat said 0600 while stat said 0755). The path is the object
             * a client opens, so the path is what has to change. */
            if (rc == 0 && chown(path, (uid_t)uid, (gid_t)gid) != 0)
                rc = -errno;
            if (rc != 0) {
                hs_log_errno(HS_LOG_ERR, -rc,
                             "socket: cannot give %s to %s:%s", path,
                             opts->user ? opts->user : "-",
                             opts->group ? opts->group : "-");
                (void)close(fd);
                hs_socket_file_remove(path, dev, ino);
                return rc;
            }
        }
        /* The manager creates a listener for its eyes only unless the unit
         * says otherwise: an address nobody can reach is a safe default. */
        if (chmod(path, opts ? (mode_t)opts->mode : 0600) != 0) {
            int rc = -errno;

            (void)close(fd);
            hs_socket_file_remove(path, dev, ino);
            return rc;
        }
    }
    if (opts && opts->pass_credentials) {
        /* SO_PASSCRED is a Unix-socket option: it makes the receiver able to
         * read the sender's uid, gid and pid from SCM_CREDENTIALS. */
        if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &(int){ 1 },
                       sizeof(int)) != 0) {
            int rc = -errno;

            (void)close(fd);
            if (!abstract)
                hs_socket_file_remove(path, dev, ino);
            return rc;
        }
    }
    *out = fd;
    /* The identity is optional: the parser tests bind without caring which
     * inode the name ended up as. */
    if (odev)
        *odev = dev;
    if (oino)
        *oino = ino;
    return 0;
}

/* "[::1]:80", "1.2.3.4:80", ":80", "*:80". A bare "::1" is not split: an IPv6
 * address has colons of its own, so it has to be bracketed. */
static int bind_inet(const char *spec, int type,
                     const struct hs_socket_opts *opts, int *out,
                     dev_t *odev, ino_t *oino)
{
    char host[64];
    const char *colon = strrchr(spec, ':');
    struct sockaddr_storage ss;
    socklen_t slen;
    long port;
    char *end = NULL;
    int fd;

    if (!colon || colon[1] == '\0')
        return -EINVAL;
    (void)snprintf(host, sizeof(host), "%.*s", (int)(colon - spec), spec);
    port = strtol(colon + 1, &end, 10);
    if (!end || *end != '\0' || port < 0 || port > 65535)
        return -EINVAL;
    memset(&ss, 0, sizeof(ss));
    if (host[0] == '\0' || strcmp(host, "*") == 0) {
        struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;

        v4->sin_family = AF_INET;
        v4->sin_addr.s_addr = htonl(INADDR_ANY);
        v4->sin_port = htons((uint16_t)port);
        slen = sizeof(*v4);
    } else if (host[0] == '[') {
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
        size_t hlen = strlen(host);

        if (hlen < 3 || host[hlen - 1] != ']')
            return -EINVAL;
        host[hlen - 1] = '\0';
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET6, host + 1, &v6->sin6_addr) != 1)
            return -EINVAL;
        slen = sizeof(*v6);
    } else {
        struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;

        v4->sin_family = AF_INET;
        v4->sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host, &v4->sin_addr) != 1)
            return -EINVAL;
        slen = sizeof(*v4);
    }
    fd = socket(ss.ss_family, type | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int));
    if (opts && opts->reuse_port &&
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &(int){ 1 }, sizeof(int)) !=
            0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    if (opts && opts->free_bind) {
        /* An address that is not up yet, or not on this machine at all: the
         * unit knows what it wants to serve before the interface exists. */
        int level = ss.ss_family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP;
        int name = ss.ss_family == AF_INET6 ? IPV6_FREEBIND : IP_FREEBIND;

        if (setsockopt(fd, level, name, &(int){ 1 }, sizeof(int)) != 0) {
            int rc = -errno;

            (void)close(fd);
            return rc;
        }
    }
    if (bind(fd, (struct sockaddr *)&ss, slen) != 0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    *out = fd;
    if (odev)
        *odev = 0;
    if (oino)
        *oino = 0;
    return 0;
}

/* One ListenStream=/ListenDatagram= value. Returns 0 or a negative errno; the
 * descriptor comes back non-blocking and close-on-exec so it can be handed to
 * the loop and passed on deliberately. */
int hs_socket_bind(const char *spec, bool stream,
                   const struct hs_socket_opts *opts, int *out, dev_t *dev,
                   ino_t *ino)
{
    int type = stream ? SOCK_STREAM : SOCK_DGRAM;
    int fd = -1;
    int rc;

    if (!spec || !spec[0])
        return -EINVAL;
    if (dev)
        *dev = 0;
    if (ino)
        *ino = 0;
    if (spec[0] == '/' || spec[0] == '@')
        rc = bind_unix(spec, type, opts, &fd, dev, ino);
    else
        rc = bind_inet(spec, type, opts, &fd, dev, ino);
    if (rc != 0)
        return rc;
    /* The two helpers only set *out on success; the check is for the
     * analyzer, which cannot see through the out-parameter. */
    if (fd < 0)
        return -EIO;
    if (stream && listen(fd, HS_SOCK_BACKLOG) != 0) {
        rc = -errno;
        (void)close(fd);
        return rc;
    }
    {
        int flags = fcntl(fd, F_GETFL);

        if (flags >= 0)
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    *out = fd;
    return 0;
}

static void on_listenable(struct hs_loop *loop, int fd, uint32_t events,
                          void *user);
static void on_acceptable(struct hs_loop *loop, int fd, uint32_t events,
                          void *user);

static void arm_one(struct hs_service *svc, struct hs_listen *l)
{
    if (l->fd < 0)
        return;
    if (l->src) {
        /* Disarming only zeroes the events; the watch itself is still there. */
        (void)hs_loop_set_fd_events(l->src, HS_EV_IN);
        return;
    }
    if (hs_loop_add_fd(svc->sup->loop, l->fd, HS_EV_IN,
                       svc->cfg.accept_connections ? on_acceptable
                                                   : on_listenable,
                       svc, &l->src) != 0)
        l->src = NULL;
}

/* What a connection means: start the service. The watch is disarmed until
 * that service stops -- a level-triggered descriptor with a connection nobody
 * accepted is readable forever, and starting an already started service once
 * per loop iteration is how a manager burns a core. */
static void on_listenable(struct hs_loop *loop, int fd, uint32_t events,
                          void *user)
{
    struct hs_service *svc = user;
    char name[HS_SERVICE_NAME_MAX];
    struct hs_service *target;

    (void)loop;
    (void)fd;
    (void)events;
    hs_socket_target_name(svc, name, sizeof(name));
    target = hs_supervisor_find(svc->sup, name);
    if (!target) {
        hs_log(HS_LOG_WARN, "socket %s: no %s to start", svc->name, name);
        hs_socket_disarm(svc);
        return;
    }
    hs_socket_disarm(svc);
    hs_log(HS_LOG_INFO, "socket %s: connection, starting %s", svc->name, name);
    /* The same door a manual `start` uses: a connection is a reason to want
     * the service running, not a reason to skip its requirements. */
    if (hs_supervisor_start_with_deps(svc->sup, target) != 0)
        hs_log(HS_LOG_WARN, "socket %s: %s did not start", svc->name, name);
}

/*
 * Accept=yes: the connection becomes a unit of its own, on the spot.
 *
 * At MaxConnections= the listener is disarmed rather than the connection
 * refused: a connection still in the kernel's queue costs nothing and is
 * served when a slot frees, while one accepted and then closed would tell the
 * client "started" and then hang up. The next instance that ends rearms the
 * socket (hs_socket_rearm()).
 */
static void on_acceptable(struct hs_loop *loop, int fd, uint32_t events,
                          void *user)
{
    struct hs_service *sock = user;
    struct hs_supervisor *sup = sock->sup;
    char tmpl[HS_SERVICE_NAME_MAX];
    long max = sock->cfg.max_connections;

    (void)loop;
    (void)events;
    hs_socket_target_name(sock, tmpl, sizeof(tmpl));
    for (;;) {
        int cfd;

        if (max > 0 &&
            hs_supervisor_active_instances(sup, tmpl) >= (size_t)max) {
            hs_socket_disarm(sock);
            return;
        }
        cfd = accept(fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return;
            if (errno == EMFILE || errno == ENFILE) {
                hs_log(HS_LOG_WARN,
                       "socket %s: out of descriptors, not accepting",
                       sock->name);
                hs_socket_disarm(sock);
            } else {
                hs_log_errno(HS_LOG_WARN, errno, "socket %s: accept failed",
                             sock->name);
            }
            return;
        }
        if (!hs_supervisor_instantiate(sup, tmpl, cfd)) {
            (void)close(cfd);
            /* No template or no room: accepting more would only drop more
             * connections in a tight loop. */
            hs_socket_disarm(sock);
            return;
        }
    }
}

void hs_socket_disarm(struct hs_service *svc)
{
    size_t i;

    for (i = 0; i < svc->nlisten; i++) {
        if (svc->listen[i].src) {
            (void)hs_loop_set_fd_events(svc->listen[i].src, 0);
        }
    }
}

void hs_socket_rearm(struct hs_service *svc)
{
    struct hs_supervisor *sup = svc->sup;
    size_t n;

    for (n = 0; n < sup->count; n++) {
        struct hs_service *sock = sup->services[n];
        size_t i;

        if (!serves(sock, svc->name) || sock->nlisten == 0)
            continue;
        for (i = 0; i < sock->nlisten; i++)
            arm_one(sock, &sock->listen[i]);
    }
}

static void close_all(struct hs_service *svc)
{
    size_t i;

    for (i = 0; i < svc->nlisten; i++) {
        if (svc->listen[i].src) {
            hs_loop_del_fd(svc->listen[i].src);
            svc->listen[i].src = NULL;
        }
        if (svc->listen[i].fd >= 0) {
            (void)close(svc->listen[i].fd);
            svc->listen[i].fd = -1;
        }
        if (svc->listen[i].spec[0] == '/')
            hs_socket_file_remove(svc->listen[i].spec, svc->listen[i].dev,
                                  svc->listen[i].ino);
    }
    svc->nlisten = 0;
}

/* Bind every address in the unit file. All or nothing: half a listener is a
 * service that answers on one port and hangs on the other. */
int hs_socket_open(struct hs_service *svc)
{
    const struct hs_strvec *vecs[2] = { &svc->cfg.listen_stream,
                                        &svc->cfg.listen_datagram };
    struct hs_socket_opts opts;
    size_t i;
    int rc = 0;

    opts.mode = svc->cfg.socket_mode;
    opts.user = svc->cfg.socket_user;
    opts.group = svc->cfg.socket_group;
    opts.reuse_port = svc->cfg.reuse_port;
    opts.free_bind = svc->cfg.free_bind;
    opts.pass_credentials = svc->cfg.pass_credentials;
    close_all(svc);
    for (i = 0; i < 2 && rc == 0; i++) {
        const struct hs_strvec *vec = vecs[i];
        size_t k;

        for (k = 0; k < vec->len && rc == 0; k++) {
            struct hs_listen *l;

            if (svc->nlisten >= HS_LISTEN_MAX) {
                hs_log(HS_LOG_ERR,
                       "socket %s: at most %d addresses per unit", svc->name,
                       HS_LISTEN_MAX);
                rc = -ENOSPC;
                break;
            }
            l = &svc->listen[svc->nlisten];
            rc = hs_socket_bind(vec->items[k], i == 0, &opts, &l->fd, &l->dev,
                                &l->ino);
            if (rc != 0) {
                hs_log_errno(HS_LOG_ERR, -rc, "socket %s: cannot listen on %s",
                             svc->name, vec->items[k]);
                break;
            }
            (void)snprintf(l->spec, sizeof(l->spec), "%s", vec->items[k]);
            svc->nlisten++;
        }
    }
    if (rc != 0) {
        close_all(svc);
        return rc;
    }
    for (i = 0; i < svc->nlisten; i++)
        arm_one(svc, &svc->listen[i]);
    return 0;
}

/*
 * What a service inherits from the socket unit named after it. The unit is
 * started if it never was: a service asked for by hand gets the same
 * descriptors a connection would have given it, and a socket that fails to
 * bind is a warning here rather than a silent "the service has no socket".
 */
size_t hs_socket_inherit(struct hs_supervisor *sup, const char *service_name,
                         int *fds, size_t max)
{
    struct hs_service *sock = NULL;
    size_t n = 0;
    size_t i;

    for (i = 0; i < sup->count; i++) {
        if (starts(sup->services[i], service_name)) {
            sock = sup->services[i];
            break;
        }
    }
    if (!sock)
        return 0;
    if (sock->rt.state != HS_SVC_STARTED) {
        if (hs_supervisor_start_with_deps(sup, sock) != 0) {
            hs_log(HS_LOG_WARN, "service %s: its socket %s did not start",
                   service_name, sock->name);
            return 0;
        }
    }
    for (i = 0; i < sock->nlisten && n < max; i++)
        fds[n++] = sock->listen[i].fd;
    return n;
}

/*
 * Closing the listener does not signal the service it started: a stop names
 * one unit, and that service has its own stop edge. Returns true when the
 * caller has nothing left to do.
 */
bool hs_socket_unit_stop(struct hs_service *svc)
{
    if (svc->cfg.kind != HS_UNIT_SOCKET)
        return false;
    hs_socket_close(svc);
    (void)hs_state_apply(&svc->rt, HS_EV_STOPPED, NULL);
    hs_supervisor_report_state(svc);
    hs_supervisor_maybe_quit(svc->sup);
    return true;
}

void hs_socket_close(struct hs_service *svc)
{
    close_all(svc);
}
