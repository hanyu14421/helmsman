/* .socket units: the name mapping, the kind rules, and the address parser.
 *
 * The end-to-end path (a connection starts the service, with the descriptor on
 * fd 3) is an integration test; what is here is everything that can be wrong
 * without a manager: a suffix that maps to the wrong unit, a key the kind does
 * not allow, an address spelled as a file when it means a port. */
#include "helmsman/install.h"
#include "helmsman/loop.h"
#include "helmsman/supervise.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

static void names(void)
{
    char buf[64];

    hs_socket_service_name("sshd.socket", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "sshd.service") == 0);
    /* A bare name is treated as a service name: the mapping is one function
     * and it does not need to guess. */
    hs_socket_service_name("sshd", buf, sizeof(buf));
    HS_REQUIRE(strcmp(buf, "sshd.service") == 0);

    HS_REQUIRE(hs_unit_kind_of_name("sshd.socket") == HS_UNIT_SOCKET);
    HS_REQUIRE(hs_unit_kind_of_name("sshd.service") == HS_UNIT_SERVICE);
    HS_REQUIRE(hs_unit_kind_of_name("sshd") == HS_UNIT_SERVICE);

    /* The scan uses normalize() on every candidate, so a socket unit has to
     * survive it unchanged -- otherwise it is looked up as foo.socket.service
     * and silently dropped. */
    HS_REQUIRE(hs_unit_name_normalize("foo.socket", buf, sizeof(buf)));
    HS_REQUIRE(strcmp(buf, "foo.socket") == 0);
    HS_REQUIRE(hs_unit_name_normalize("foo", buf, sizeof(buf)));
    HS_REQUIRE(strcmp(buf, "foo.service") == 0);
}

static void load_socket(const char *text, enum hs_unit_kind kind,
                        struct hs_service_config *cfg,
                        struct hs_diag_list *diags)
{
    int rc;

    hs_service_config_init(cfg);
    hs_diag_init(diags);
    rc = hs_unit_load_kind(text, strlen(text), cfg, kind, diags);
    HS_REQUIRE(rc == 0);
}

static bool has_error(const struct hs_diag_list *diags, const char *needle)
{
    size_t i;

    for (i = 0; i < diags->count; i++) {
        if (diags->items[i].severity == HS_DIAG_ERROR &&
            strstr(diags->items[i].message, needle))
            return true;
    }
    return false;
}

static void kind_rules(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    /* A socket unit without an address is a unit that does nothing. */
    load_socket("[Socket]\n", HS_UNIT_SOCKET, &cfg, &diags);
    hs_unit_check_kind(&cfg, &diags);
    HS_REQUIRE(has_error(&diags, "needs ListenStream="));
    hs_service_config_free(&cfg);

    /* Nor does it run a program. */
    load_socket("[Service]\nExecStart=/bin/true\n", HS_UNIT_SOCKET, &cfg,
                &diags);
    hs_unit_check_kind(&cfg, &diags);
    HS_REQUIRE(has_error(&diags, "runs nothing"));
    hs_service_config_free(&cfg);

    /* And the reverse: a service does not own a listening address. */
    load_socket("[Service]\nExecStart=/bin/true\n"
                "[Socket]\nListenStream=127.0.0.1:0\n",
                HS_UNIT_SERVICE, &cfg, &diags);
    hs_unit_check_kind(&cfg, &diags);
    HS_REQUIRE(has_error(&diags, "belongs in a .socket unit"));
    hs_service_config_free(&cfg);

    /* The honest file loads with its address kept verbatim. */
    load_socket("[Socket]\nListenStream=/run/x.sock\nListenDatagram=@x\n",
                HS_UNIT_SOCKET, &cfg, &diags);
    hs_unit_check_kind(&cfg, &diags);
    HS_REQUIRE(!has_error(&diags, ""));
    HS_REQUIRE(cfg.listen_stream.len == 1);
    HS_REQUIRE(strcmp(cfg.listen_stream.items[0], "/run/x.sock") == 0);
    HS_REQUIRE(cfg.listen_datagram.len == 1);
    hs_service_config_free(&cfg);
}

static void bind_errors(void)
{
    int fd = -1;

    /* No colon: not an address. */
    HS_REQUIRE(hs_socket_bind("nonsense", true, false, &fd) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("", true, false, &fd) == -EINVAL);
    /* A port that is not a port. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:", true, false, &fd) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("127.0.0.1:http", true, false, &fd) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("127.0.0.1:70000", true, false, &fd) == -EINVAL);
    /* A path that cannot fit into sun_path. */
    {
        char long_path[160];

        memset(long_path, 'a', sizeof(long_path) - 8);
        long_path[0] = '/';
        (void)strcpy(long_path + sizeof(long_path) - 8, ".sock");
        HS_REQUIRE(hs_socket_bind(long_path, true, false, &fd) ==
                   -ENAMETOOLONG);
    }
}

static void bind_works(void)
{
    char dir[] = "/tmp/hsbindsXXXXXX";
    char path[128];
    struct stat st;
    int fd = -1;

    HS_REQUIRE(mkdtemp(dir) != NULL);
    (void)snprintf(path, sizeof(path), "%s/s", dir);

    /* A Unix stream socket nobody can reach is the default: the manager owns
     * what it created. */
    HS_REQUIRE(hs_socket_bind(path, true, false, &fd) == 0);
    HS_REQUIRE(fd >= 3);
    HS_REQUIRE(fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode));
    HS_REQUIRE(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    HS_REQUIRE(getenv("LISTEN_FDS") == NULL);
    (void)close(fd);
    fd = -1;

    /* SocketMode: reachable by anyone who can reach the directory. */
    HS_REQUIRE(hs_socket_bind(path, false, true, &fd) == 0);
    HS_REQUIRE(stat(path, &st) == 0 && (st.st_mode & 0777) == 0666);
    (void)close(fd);
    fd = -1;

    /* A port on the loopback: 0 asks the kernel for a free one, which is the
     * only spelling a test can use twice. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:0", true, false, &fd) == 0);
    HS_REQUIRE(fcntl(fd, F_GETFL) >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    (void)close(fd);
    (void)unlink(path);
    (void)rmdir(dir);
}

/* The other half of the parser: the addresses that are legal but read
 * differently from a path, and the failures that only show up once a real
 * bind() is attempted. */
static void bind_more(void)
{
    char bound_port[64];
    struct sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    int fd = -1;
    int second = -1;

    /* The abstract namespace: no file, no mode, and the leading NUL is the
     * address itself. */
    HS_REQUIRE(hs_socket_bind("@hs-test-abstract", true, false, &fd) == 0);
    (void)close(fd);
    fd = -1;

    /* A bracket that does not close, and a host that is not an address. */
    HS_REQUIRE(hs_socket_bind("[::1:0", true, false, &fd) == -EINVAL);
    HS_REQUIRE(hs_socket_bind("not.an.address:80", true, false, &fd) ==
               -EINVAL);

    /* Two listeners on one port: the second bind is what proves the error
     * path keeps the first descriptor intact and closes nothing it does not
     * own. */
    HS_REQUIRE(hs_socket_bind("127.0.0.1:0", true, false, &fd) == 0);
    HS_REQUIRE(getsockname(fd, (struct sockaddr *)&sa, &slen) == 0);
    (void)snprintf(bound_port, sizeof(bound_port), "127.0.0.1:%u",
                   (unsigned)ntohs(sa.sin_port));
    HS_REQUIRE(hs_socket_bind(bound_port, true, false, &second) ==
               -EADDRINUSE);
    HS_REQUIRE(second == -1);
    (void)close(fd);
}

/* The two places the manager asks the socket layer a question it may answer
 * "there is nothing here": a service with no socket unit, and a stop of a
 * unit that is not a socket. Both have to be silent no-ops, not crashes. */
static void nothing_to_do(void)
{
    struct hs_loop *loop = hs_loop_new();
    struct hs_supervisor *sup = NULL;
    struct hs_service *svc;
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    int fds[HS_LISTEN_MAX];
    char buf[8];

    HS_REQUIRE(loop != NULL);
    HS_REQUIRE(hs_supervisor_new(loop, &sup) == 0);

    /* No "nosuch.socket": the caller inherits nothing and is not an error. */
    HS_REQUIRE(hs_socket_inherit(sup, "nosuch.service", fds, HS_LISTEN_MAX) ==
               0);

    svc = hs_service_create(sup, "plain.service");
    HS_REQUIRE(svc != NULL);
    load_socket("[Service]\nType=internal\n", HS_UNIT_SERVICE, &cfg, &diags);
    hs_service_config_free(&svc->cfg);
    svc->cfg = cfg;
    HS_REQUIRE(!hs_socket_unit_stop(svc));

    /* A buffer too small for the name: truncated, still terminated, never
     * written past. */
    hs_socket_service_name("a-long-socket-name.socket", buf, sizeof(buf));
    HS_REQUIRE(strlen(buf) == sizeof(buf) - 1);

    hs_supervisor_free(sup);
    hs_loop_destroy(loop);
}

int main(void)
{
    names();
    kind_rules();
    bind_errors();
    bind_works();
    bind_more();
    nothing_to_do();
    return 0;
}
