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
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define HS_SOCK_BACKLOG 64

/* "sshd.socket" starts "sshd.service". The suffix is the whole coupling: a
 * socket unit names its service by being named after it. */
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
static void socket_unit_name(const char *service_name, char *buf, size_t cap)
{
    size_t len = service_name ? strlen(service_name) : 0;
    size_t suffix = strlen(HS_UNIT_SUFFIX);

    if (len > suffix &&
        strcmp(service_name + len - suffix, HS_UNIT_SUFFIX) == 0)
        len -= suffix;
    if (cap == 0)
        return;
    if (len >= cap)
        len = cap - 1;
    memcpy(buf, service_name, len);
    buf[len] = '\0';
    (void)snprintf(buf + len, cap - len, "%s", HS_UNIT_SUFFIX_SOCKET);
}

static int bind_unix(const char *path, int type, bool world, int *out)
{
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
         * EADDRINUSE. The unit owns the path, so it is taken over. */
        (void)unlink(path);
        memcpy(sa.sun_path, path, len + 1);
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    /* The manager creates a listener root-only unless the unit asked
     * otherwise: an address nobody can reach is a safe default, a world
     * writable one is not. */
    if (!abstract && chmod(path, world ? 0666 : 0600) != 0) {
        int rc = -errno;

        (void)close(fd);
        (void)unlink(path);
        return rc;
    }
    *out = fd;
    return 0;
}

/* "[::1]:80", "1.2.3.4:80", ":80", "*:80". A bare "::1" is not split: an IPv6
 * address has colons of its own, so it has to be bracketed. */
static int bind_inet(const char *spec, int type, int *out)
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
    if (bind(fd, (struct sockaddr *)&ss, slen) != 0) {
        int rc = -errno;

        (void)close(fd);
        return rc;
    }
    *out = fd;
    return 0;
}

/* One ListenStream=/ListenDatagram= value. Returns 0 or a negative errno; the
 * descriptor comes back non-blocking and close-on-exec so it can be handed to
 * the loop and passed on deliberately. */
int hs_socket_bind(const char *spec, bool stream, bool world, int *out)
{
    int type = stream ? SOCK_STREAM : SOCK_DGRAM;
    int fd = -1;
    int rc;

    if (!spec || !spec[0])
        return -EINVAL;
    if (spec[0] == '/' || spec[0] == '@')
        rc = bind_unix(spec, type, world, &fd);
    else
        rc = bind_inet(spec, type, &fd);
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

static void arm_one(struct hs_service *svc, struct hs_listen *l)
{
    if (l->fd < 0)
        return;
    if (l->src) {
        /* Disarming only zeroes the events; the watch itself is still there. */
        (void)hs_loop_set_fd_events(l->src, HS_EV_IN);
        return;
    }
    if (hs_loop_add_fd(svc->sup->loop, l->fd, HS_EV_IN, on_listenable, svc,
                       &l->src) != 0)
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
    hs_socket_service_name(svc->name, name, sizeof(name));
    target = hs_supervisor_find(svc->sup, name);
    if (!target) {
        hs_log(HS_LOG_WARN, "socket %s: no %s to start", svc->name, name);
        hs_socket_disarm(svc);
        return;
    }
    hs_socket_disarm(svc);
    hs_log(HS_LOG_INFO, "socket %s: connection, starting %s", svc->name, name);
    if (hs_supervisor_start(svc->sup, target) != 0)
        hs_log(HS_LOG_WARN, "socket %s: %s did not start", svc->name, name);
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
    struct hs_service *sock;
    char name[HS_SERVICE_NAME_MAX + sizeof(HS_UNIT_SUFFIX_SOCKET)];
    size_t i;

    socket_unit_name(svc->name, name, sizeof(name));
    sock = hs_supervisor_find(svc->sup, name);
    if (!sock || sock->nlisten == 0)
        return;
    for (i = 0; i < sock->nlisten; i++)
        arm_one(sock, &sock->listen[i]);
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
            (void)unlink(svc->listen[i].spec);
    }
    svc->nlisten = 0;
}

/* Bind every address in the unit file. All or nothing: half a listener is a
 * service that answers on one port and hangs on the other. */
int hs_socket_open(struct hs_service *svc)
{
    const struct hs_strvec *vecs[2] = { &svc->cfg.listen_stream,
                                        &svc->cfg.listen_datagram };
    size_t i;
    int rc = 0;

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
            rc = hs_socket_bind(vec->items[k], i == 0,
                                svc->cfg.socket_world_usable, &l->fd);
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
    char name[HS_SERVICE_NAME_MAX + sizeof(HS_UNIT_SUFFIX_SOCKET)];
    struct hs_service *sock;
    size_t n = 0;
    size_t i;

    socket_unit_name(service_name, name, sizeof(name));
    sock = hs_supervisor_find(sup, name);
    if (!sock || sock->cfg.kind != HS_UNIT_SOCKET)
        return 0;
    if (sock->rt.state != HS_SVC_STARTED) {
        if (hs_supervisor_start(sup, sock) != 0) {
            hs_log(HS_LOG_WARN, "service %s: its socket %s did not start",
                   service_name, name);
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
